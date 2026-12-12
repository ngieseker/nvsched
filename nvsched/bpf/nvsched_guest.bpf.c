/* SPDX-License-Identifier: GPL-2.0 */
/*
 * nvsched_guest - guest-side sched_ext scheduler.
 *
 * Runs in full mode: every normal task in the guest is scheduled here, so the
 * running/update_idle callbacks see every context switch. A task's class comes
 * from tgid_class (filled by guest_agent); anything not listed is NORMAL.
 *
 * Each CPU publishes the class it is running in cpu_word[cpu] (see VS_WORD3:
 * current class plus the last non-idle class), bumping seq on every change. guest_agent copies cpu_word into the
 * ivshmem region for the host. Only a CPU writes its own entry, from callbacks
 * that hold its runqueue lock, so plain stores are enough.
 *
 * The scheduling policy itself is prio_core.bpf.h, shared with nvsched_host.
 */
#include "prio_core.bpf.h"

char _license[] SEC("license") = "GPL";

#define MAX_TGIDS	4096

/* guest_agent's own tgid: runs HIGH in the guest, but is never published. */
const volatile u32 agent_tgid;
const volatile bool tick_refresh = false;	/* policy_v2 sticky (guest_agent --tick-refresh) */

/* Read by guest_agent through the mmapped .bss. */
u64 cpu_word[NVSCHED_MAX_VCPUS];
u64 nr_publish;

UEI_DEFINE(uei);

/* tgid -> class, filled by guest_agent. */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, MAX_TGIDS);
	__type(key, u32);
	__type(value, u32);
} tgid_class SEC(".maps");

struct task_ctx {
	struct pc_task pt;
};

struct {
	__uint(type, BPF_MAP_TYPE_TASK_STORAGE);
	__uint(map_flags, BPF_F_NO_PREALLOC);
	__type(key, int);
	__type(value, struct task_ctx);
} task_ctx_stor SEC(".maps");

static struct task_ctx *lookup_tctx(struct task_struct *p)
{
	return bpf_task_storage_get(&task_ctx_stor, p, 0, 0);
}

/* Looked up on every enqueue so the agent can reclassify running processes. */
static u32 task_class(struct task_struct *p)
{
	u32 tgid = p->tgid, *c;

	c = bpf_map_lookup_elem(&tgid_class, &tgid);
	return c ? pc_valid(*c) : VS_NORMAL;
}

/*
 * v & mask, kept even after a range check. The compiler drops a mask it can
 * prove redundant and may index with an unmasked copy, but the verifier can't
 * always follow the range check. The empty asm makes v opaque, so the mask
 * survives. Use for array indices.
 */
#define opaque_mask(v, mask) ({ u32 __v = (v); asm volatile("" : "+r"(__v)); __v & (mask); })

/* How far back a CPU's "last" class looks (set by guest_agent --wake-window-ms). */
const volatile u64 wake_window_ns = 20000000;

/* When each class last ran on each CPU (updated when it starts and when it stops). */
static u64 class_seen[NVSCHED_MAX_VCPUS][VS_NR_CLASSES];

/*
 * Publish what CPU 'cpu' runs now. 'last' in the word is the highest class that
 * ran on this CPU within the last wake_window_ns: the host queues the vCPU with
 * it when the vCPU wakes from idle. A window (rather than "since the last idle")
 * keeps a periodic HIGH task's vCPU HIGH even when a short NORMAL kernel thread
 * runs on its own between two periods.
 */
static void publish(s32 cpu, u32 cls)
{
	u64 old, now;
	u32 oc, last = VS_IDLE, k;
	s32 c;

	if (cpu < 0 || cpu >= NVSCHED_MAX_VCPUS)
		return;
	k = opaque_mask((u32)cpu, NVSCHED_MAX_VCPUS - 1);
	now = scx_bpf_now();
	old = cpu_word[k];
	oc = VS_WORD_CLASS(old);

	/* The class that ran until now, and the one starting now, were both seen now. */
	if (oc > VS_IDLE && oc < VS_NR_CLASSES)
		class_seen[k][opaque_mask(oc, 3)] = now;
	if (cls > VS_IDLE && cls < VS_NR_CLASSES)
		class_seen[k][opaque_mask(cls, 3)] = now;
	for (c = VS_HIGH; c >= VS_LOW; c--) {
		u64 seen = class_seen[k][c];

		if (seen && now - seen <= wake_window_ns) {
			last = c;
			break;
		}
	}
	if (last == VS_IDLE)
		last = VS_WORD_LAST(old);	/* nothing recent: keep the previous hint */

	if (oc == cls && VS_WORD_LAST(old) == last)
		return;				/* no change, no write */
	cpu_word[k] = VS_WORD3(VS_WORD_SEQ(old) + 1, last, cls);
	__sync_fetch_and_add(&nr_publish, 1);
}

s32 BPF_STRUCT_OPS(vsg_select_cpu, struct task_struct *p, s32 prev_cpu, u64 wake_flags)
{
	struct task_ctx *t;
	bool is_idle = false;
	s32 cpu;

	cpu = scx_bpf_select_cpu_dfl(p, prev_cpu, wake_flags, &is_idle);
	if (is_idle && (t = lookup_tctx(p))) {
		pc_prepare(p, &t->pt, task_class(p));
		pc_insert_local(p, &t->pt);
	}
	return cpu;
}

void BPF_STRUCT_OPS(vsg_enqueue, struct task_struct *p, u64 enq_flags)
{
	struct task_ctx *t = lookup_tctx(p);

	if (!t) {
		scx_bpf_dsq_insert(p, SCX_DSQ_GLOBAL, SCX_SLICE_DFL, enq_flags);
		return;
	}
	pc_prepare(p, &t->pt, task_class(p));
	pc_enqueue(p, &t->pt, enq_flags);
}

void BPF_STRUCT_OPS(vsg_dispatch, s32 cpu, struct task_struct *prev)
{
	pc_dispatch(cpu, prev, prev ? task_class(prev) : VS_IDLE);
}

void BPF_STRUCT_OPS(vsg_running, struct task_struct *p)
{
	struct task_ctx *t = lookup_tctx(p);

	if (!t)
		return;
	if (t->pt.cls == PC_NO_CLASS)		/* running when the scheduler loaded */
		pc_prepare(p, &t->pt, task_class(p));
	pc_running(p, &t->pt, ~0u);
	if (p->tgid != agent_tgid)
		publish(scx_bpf_task_cpu(p), pc_valid(t->pt.cls));
}

void BPF_STRUCT_OPS(vsg_stopping, struct task_struct *p, bool runnable)
{
	struct task_ctx *t = lookup_tctx(p);

	if (t)
		pc_stopping(p, &t->pt, runnable);
}

/* The agent may have reclassified p's process since it was queued. */
void BPF_STRUCT_OPS(vsg_tick, struct task_struct *p)
{
	u32 c = task_class(p);

	pc_tick(p, c);
	/*
	 * policy_v2 sticky: re-evaluate 'last' every tick. publish() is otherwise
	 * only called on changes, so a CPU running one LOW task nonstop would keep a
	 * stale HIGH 'last' (which the host treats as sticky) long after the window.
	 */
	if (tick_refresh && p->tgid != agent_tgid)
		publish(scx_bpf_task_cpu(p), c);
}

/* Needs SCX_OPS_KEEP_BUILTIN_IDLE so select_cpu_dfl's idle tracking still works. */
void BPF_STRUCT_OPS(vsg_update_idle, s32 cpu, bool idle)
{
	if (idle)
		publish(cpu, VS_IDLE);
}

s32 BPF_STRUCT_OPS(vsg_init_task, struct task_struct *p, struct scx_init_task_args *args)
{
	struct task_ctx *t;

	t = bpf_task_storage_get(&task_ctx_stor, p, 0, BPF_LOCAL_STORAGE_GET_F_CREATE);
	if (!t)
		return -ENOMEM;
	pc_task_init(&t->pt);
	return 0;
}

void BPF_STRUCT_OPS(vsg_enable, struct task_struct *p)
{
	struct task_ctx *t = lookup_tctx(p);

	if (t)
		pc_enable(p, &t->pt);
}

s32 BPF_STRUCT_OPS_SLEEPABLE(vsg_init)
{
	return pc_init();
}

void BPF_STRUCT_OPS(vsg_exit, struct scx_exit_info *ei)
{
	UEI_RECORD(uei, ei);
}

SCX_OPS_DEFINE(nvsched_guest_ops,
	       .select_cpu		= (void *)vsg_select_cpu,
	       .enqueue			= (void *)vsg_enqueue,
	       .dispatch		= (void *)vsg_dispatch,
	       .running			= (void *)vsg_running,
	       .stopping		= (void *)vsg_stopping,
	       .tick			= (void *)vsg_tick,
	       .update_idle		= (void *)vsg_update_idle,
	       .init_task		= (void *)vsg_init_task,
	       .enable			= (void *)vsg_enable,
	       .init			= (void *)vsg_init,
	       .exit			= (void *)vsg_exit,
	       .flags			= SCX_OPS_KEEP_BUILTIN_IDLE,
	       .name			= "nvsched_guest");
