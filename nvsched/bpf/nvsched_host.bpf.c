/* SPDX-License-Identifier: GPL-2.0 */
/*
 * nvsched_host - host-side sched_ext scheduler for vCPU threads.
 *
 * Runs in partial mode (SCX_OPS_SWITCH_PARTIAL): only threads that host_agent
 * switched to SCHED_EXT are managed here. Each such thread is mapped to a
 * global vCPU index (tid_idx map); its priority class comes from
 * vcpu_word[idx], which host_agent writes through the mmapped .bss.
 *
 * The policy itself (class DSQs, vtime, dispatch order, starvation guard,
 * slices) is in prio_core.bpf.h, shared with nvsched_guest.
 *
 * tick re-reads the vCPU's slot: a vCPU whose guest dropped to a lower class
 * (or went IDLE, e.g. halt-polling) yields if a higher class is waiting.
 */
#include "prio_core.bpf.h"

char _license[] SEC("license") = "GPL";

#define MAX_HOST_VCPUS	256
#define NO_SLOT		0xffffffffu

const volatile bool trace_enabled = true;
const volatile bool sticky_enabled = false;	/* policy_v2 sticky (host_agent --sticky) */

#define TRACK_VCPUS	32
/* Per-vCPU wait histogram (first TRACK_VCPUS indices), read by host_agent. */
u64 vcpu_wait_hist[TRACK_VCPUS][WAIT_BUCKETS];

/* Written by host_agent through the skeleton's mmapped .bss. */
u64 vcpu_word[MAX_HOST_VCPUS];		/* (seq << 32) | class */
u32 vcpu_default[MAX_HOST_VCPUS];	/* fallback class for the vCPU's VM */

UEI_DEFINE(uei);

/* tid -> global vCPU index, filled by host_agent before the policy switch. */
struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, MAX_HOST_VCPUS);
	__type(key, u32);
	__type(value, u32);
} tid_idx SEC(".maps");

struct task_ctx {
	struct pc_task pt;
	u32 idx;		/* vCPU index or NO_SLOT */
	u32 last_active;	/* last non-IDLE class seen, 0 if none yet */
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

/*
 * policy_v2 sticky: the higher of what the vCPU runs now and the highest class
 * it ran in the guest's recent window ('last'). A vCPU hosting a periodic HIGH
 * task between bursts of LOW work stays HIGH, so the HIGH task's next wake-up
 * isn't stuck behind the vCPU's LOW class (the guest can't report "HIGH is
 * waiting" while the host keeps the vCPU descheduled). Price: other work on
 * that vCPU is boosted too, for up to the window.
 */
static u32 sticky_class(u64 w)
{
	u32 c = VS_WORD_CLASS(w), l = VS_WORD_LAST(w);

	if (c >= VS_NR_CLASSES)
		c = VS_IDLE;
	if (l >= VS_NR_CLASSES)
		l = VS_IDLE;
	return c > l ? c : l;
}

/*
 * Class to queue a vCPU with. The guest reports IDLE while halted, which is
 * exactly when a vCPU wakes: use the last non-idle class the guest carried in
 * the word, then the last class we saw ourselves, then the VM's default.
 * (sticky: max(class, last) whether or not the guest is idle.)
 */
static u32 resolve_class(struct task_ctx *t)
{
	u32 idx = t->idx, c, l;
	u64 w;

	if (idx >= MAX_HOST_VCPUS)
		return VS_NORMAL;

	w = vcpu_word[idx];
	if (sticky_enabled) {
		c = sticky_class(w);
		if (c == VS_IDLE)
			return t->last_active ? t->last_active : pc_valid(vcpu_default[idx]);
		t->last_active = c;
		return c;
	}
	c = VS_WORD_CLASS(w);
	if (c == VS_IDLE || c >= VS_NR_CLASSES) {
		l = VS_WORD_LAST(w);
		if (l > VS_IDLE && l < VS_NR_CLASSES)
			return l;
		return t->last_active ? t->last_active : pc_valid(vcpu_default[idx]);
	}
	t->last_active = c;
	return c;
}

s32 BPF_STRUCT_OPS(nvsched_select_cpu, struct task_struct *p, s32 prev_cpu, u64 wake_flags)
{
	struct task_ctx *t;
	bool is_idle = false;
	s32 cpu;

	cpu = scx_bpf_select_cpu_dfl(p, prev_cpu, wake_flags, &is_idle);
	if (is_idle && (t = lookup_tctx(p))) {
		pc_prepare(p, &t->pt, resolve_class(t));
		pc_insert_local(p, &t->pt);
	}
	return cpu;
}

void BPF_STRUCT_OPS(nvsched_enqueue, struct task_struct *p, u64 enq_flags)
{
	struct task_ctx *t = lookup_tctx(p);

	if (!t) {
		scx_bpf_dsq_insert(p, SCX_DSQ_GLOBAL, SCX_SLICE_DFL, enq_flags);
		return;
	}

	pc_prepare(p, &t->pt, resolve_class(t));
	if (trace_enabled)
		bpf_printk("nvsched enqueue tid=%d idx=%d class=%u", p->pid, (s32)t->idx, t->pt.cls);
	pc_enqueue(p, &t->pt, enq_flags);
}

/* The guest's class right now for a vCPU task; VS_IDLE (lowest) if halted. */
static u32 current_class(struct task_ctx *t)
{
	u32 c;

	if (t->idx >= MAX_HOST_VCPUS)
		return pc_valid(t->pt.cls);
	c = VS_WORD_CLASS(vcpu_word[t->idx]);
	if (c >= VS_NR_CLASSES)
		c = VS_NORMAL;
	/* sticky: while the guest runs something, include its recent class. */
	if (c != VS_IDLE && sticky_enabled)
		c = sticky_class(vcpu_word[t->idx]);
	if (c != VS_IDLE)
		t->last_active = c;
	return c;
}

void BPF_STRUCT_OPS(nvsched_dispatch, s32 cpu, struct task_struct *prev)
{
	struct task_ctx *t = prev ? lookup_tctx(prev) : NULL;

	pc_dispatch(cpu, prev, t ? current_class(t) : VS_IDLE);
}

void BPF_STRUCT_OPS(nvsched_running, struct task_struct *p)
{
	struct task_ctx *t = lookup_tctx(p);

	u64 wait;

	if (!t)
		return;

	/* Switched to SCHED_EXT while running: never queued, so no class yet. */
	if (t->pt.cls == PC_NO_CLASS)
		pc_prepare(p, &t->pt, resolve_class(t));
	wait = pc_running(p, &t->pt, t->idx);
	if (wait && t->idx < TRACK_VCPUS)
		__sync_fetch_and_add(&vcpu_wait_hist[t->idx & (TRACK_VCPUS - 1)]
				     [wait_bucket_us(wait / 1000) & (WAIT_BUCKETS - 1)], 1);

	if (trace_enabled)
		bpf_printk("nvsched running tid=%d idx=%d class=%u", p->pid, (s32)t->idx, t->pt.cls);
}

void BPF_STRUCT_OPS(nvsched_stopping, struct task_struct *p, bool runnable)
{
	struct task_ctx *t = lookup_tctx(p);

	if (t)
		pc_stopping(p, &t->pt, runnable);
}

/* The guest's class right now; IDLE counts as the lowest (halt-polling vCPU). */
void BPF_STRUCT_OPS(nvsched_tick, struct task_struct *p)
{
	struct task_ctx *t = lookup_tctx(p);

	if (t)
		pc_tick(p, current_class(t));
}

s32 BPF_STRUCT_OPS(nvsched_init_task, struct task_struct *p, struct scx_init_task_args *args)
{
	struct task_ctx *t;

	t = bpf_task_storage_get(&task_ctx_stor, p, 0, BPF_LOCAL_STORAGE_GET_F_CREATE);
	if (!t)
		return -ENOMEM;
	pc_task_init(&t->pt);
	t->idx = NO_SLOT;
	t->last_active = 0;
	return 0;
}

/* Called when p switches into SCHED_EXT: tid_idx must already be filled. */
void BPF_STRUCT_OPS(nvsched_enable, struct task_struct *p)
{
	struct task_ctx *t = lookup_tctx(p);
	u32 tid = p->pid, *idx;

	if (!t)
		return;

	idx = bpf_map_lookup_elem(&tid_idx, &tid);
	t->idx = idx && *idx < MAX_HOST_VCPUS ? *idx : NO_SLOT;
	t->last_active = 0;
	pc_enable(p, &t->pt);

	if (trace_enabled)
		bpf_printk("nvsched enable tid=%d idx=%d", p->pid, (s32)t->idx);
}

s32 BPF_STRUCT_OPS_SLEEPABLE(nvsched_init)
{
	return pc_init();
}

void BPF_STRUCT_OPS(nvsched_exit, struct scx_exit_info *ei)
{
	UEI_RECORD(uei, ei);
}

SCX_OPS_DEFINE(nvsched_host_ops,
	       .select_cpu		= (void *)nvsched_select_cpu,
	       .enqueue			= (void *)nvsched_enqueue,
	       .dispatch		= (void *)nvsched_dispatch,
	       .running			= (void *)nvsched_running,
	       .stopping		= (void *)nvsched_stopping,
	       .tick			= (void *)nvsched_tick,
	       .init_task		= (void *)nvsched_init_task,
	       .enable			= (void *)nvsched_enable,
	       .init			= (void *)nvsched_init,
	       .exit			= (void *)nvsched_exit,
	       .flags			= SCX_OPS_SWITCH_PARTIAL,
	       .name			= "nvsched_host");
