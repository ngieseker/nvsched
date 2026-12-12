/* SPDX-License-Identifier: GPL-2.0 */
/*
 * prio_core.bpf.h - the priority scheduler shared by nvsched_host and nvsched_guest.
 *
 * The two schedulers differ only in where a task's class comes from (a vCPU slot
 * on the host, a tgid map in the guest). Everything else lives here:
 *   - one DSQ per class (DSQ_BASE + class), ordered by per-class virtual time
 *   - dispatch: highest non-empty class first
 *   - starvation guard: serve a lower class next if it has waited longer than
 *     max_wait_ns, or after starve_limit consecutive dispatches on a CPU that
 *     skipped it. (A vCPU starved for long stalls its own VM's higher-class
 *     vCPUs whenever they wait on it: IPIs, TLB shootdowns, RCU.)
 *   - per-class slice length
 *   - preemption: on enqueue, kick the allowed CPU running the lowest class if it
 *     is below the new task's class (SCX_KICK_PREEMPT; SCX_KICK_IDLE if idle).
 *     On wakeup, if no CPU runs a lower class, preempt a same-class task that has
 *     run at least wakeup_gran_ns and whose current vtime (at start + run time)
 *     is ahead of the waker's
 *   - vtime is charged by elapsed run time (running -> stopping), scaled by weight
 *   - tick: if the running task's current class is below the highest class
 *     waiting, end its slice so it yields at this tick
 *
 * Each scheduler keeps, per task, the class and slice it was last queued with
 * (struct pc_task, embedded in its own task storage).
 */
#ifndef __PRIO_CORE_BPF_H
#define __PRIO_CORE_BPF_H

#include <scx/common.bpf.h>
#include "nvsched_shm.h"
#include "nvsched_stats.h"

#define MAX_CPUS	1024		/* power of two, used as a mask */
#define DSQ_BASE	0x100		/* DSQ id for class c is DSQ_BASE + c */
#define PC_NO_CLASS	VS_NR_CLASSES	/* "not queued yet" */

/* Set by the Makefile from the compat header in use (v7.1 added enq_flags). */
#if SCX_MTL_FLAGS
#define move_to_local(dsq)	scx_bpf_dsq_move_to_local((dsq), 0)
#else
#define move_to_local(dsq)	scx_bpf_dsq_move_to_local(dsq)
#endif

const volatile u32 starve_limit = 16;
const volatile u64 wakeup_gran_ns = 500000;	/* min run before same-class preemption */
const volatile u64 max_wait_ns = 10000000;	/* longest a lower class may wait */
const volatile u64 long_wait_ns = 3000000;	/* report waits at least this long */

/* Tunable from userspace before load (lives in .data). */
u64 slice_ns[VS_NR_CLASSES] = {
	[VS_IDLE]	= 1000000ULL,
	[VS_LOW]	= 1000000ULL,	/*  1 ms */
	[VS_NORMAL]	= 5000000ULL,	/*  5 ms */
	[VS_HIGH]	= 20000000ULL,	/* 20 ms */
};

/* Stats, read by the agents through the mmapped .bss. */
u64 nr_enqueued[VS_NR_CLASSES];
u64 nr_dispatched[VS_NR_CLASSES];
u64 nr_starve_dispatch;
u64 nr_direct;
u64 nr_kick_preempt;
u64 nr_kick_idle;
u64 nr_tick_yield;
u64 nr_keep_prev;
u64 nr_kick_wakeup;
u64 nr_wait_dispatch;

/* Class running on each CPU (IDLE if none of ours). Used to pick kick targets. */
u32 cpu_class[MAX_CPUS];
/* vtime of the task running on each CPU and when it started (wakeup preemption). */
static u64 cpu_vtime[MAX_CPUS];
static u64 cpu_started[MAX_CPUS];

/*
 * Wait instrumentation (see nvsched_stats.h): per-class histogram of
 * queued -> running time, and per-CPU run time of our tasks by class, which a
 * long wait diffs to show what its allowed CPUs were doing meanwhile.
 */
u64 wait_hist[VS_NR_CLASSES][WAIT_BUCKETS];
u64 nr_long_waits, nr_long_wait_drops;
/*
 * Per CPU: run time of our tasks by the class they were running at, split at
 * every class change (a host vCPU whose guest goes IDLE mid-slice is charged
 * to VS_IDLE = "running, guest idle"). cpu_run_cls is CPU_NONE when nothing
 * of ours runs; cpu_acct_at is when the current class's time started.
 */
#define CPU_NONE	VS_NR_CLASSES
static u64 cpu_class_ns[WAIT_SNAP_CPUS][VS_NR_CLASSES];
static u32 cpu_run_cls[WAIT_SNAP_CPUS];
static u64 cpu_acct_at[WAIT_SNAP_CPUS];

struct {
	__uint(type, BPF_MAP_TYPE_RINGBUF);
	__uint(max_entries, 256 * 1024);
} wait_events SEC(".maps");

static u64 vtime_now[VS_NR_CLASSES];
static u32 starve_cnt[MAX_CPUS];
/* Approximate start of the current wait in each class DSQ (0 = nothing waiting). */
static u64 wait_since[VS_NR_CLASSES];

struct pc_task {
	u32 cls;		/* class last queued with, PC_NO_CLASS if none */
	u32 pad;
	u64 slice;		/* slice last queued with */
	u64 started;		/* when it last started running (0 if not running) */
	u64 enq_at;		/* when it was last queued (0 if not waiting) */
	u64 snap[WAIT_SNAP_CPUS * VS_NR_CLASSES];	/* cpu_class_ns at enq_at */
};

/* Our tasks' run time on CPU k in class c up to now (including a current run). */
static __always_inline u64 pc_cpu_ns(u32 k, u32 c, u64 now)
{
	u64 v;

	if (k >= WAIT_SNAP_CPUS || c >= VS_NR_CLASSES)
		return 0;
	v = cpu_class_ns[k][c];
	if (cpu_run_cls[k] == c && now > cpu_acct_at[k])
		v += now - cpu_acct_at[k];
	return v;
}

/* CPU k switches to running class c (CPU_NONE: nothing of ours) at now. */
static __always_inline void pc_cpu_switch(u32 k, u32 c, u64 now)
{
	u32 rc;

	if (k >= WAIT_SNAP_CPUS)
		return;
	rc = cpu_run_cls[k];
	if (rc < VS_NR_CLASSES && now > cpu_acct_at[k])
		cpu_class_ns[k][rc] += now - cpu_acct_at[k];
	cpu_acct_at[k] = now;
	cpu_run_cls[k] = c;
}

/*
 * p starts waiting: remember when, and what every CPU had run so far. If it is
 * already waiting (preempted, or re-queued while queued), keep the original
 * start so the whole wait is measured.
 */
static __always_inline void pc_mark_queued(struct pc_task *pt)
{
	u64 now = scx_bpf_now();
	u32 k, c;

	if (pt->enq_at)
		return;
	pt->enq_at = now;
	for (k = 0; k < WAIT_SNAP_CPUS; k++)
		for (c = 0; c < VS_NR_CLASSES; c++)
			pt->snap[k * VS_NR_CLASSES + c] = pc_cpu_ns(k, c, now);
}

/* p runs after waiting since pt->enq_at: histogram it; report a long wait. */
static __always_inline u64 pc_account_wait(struct task_struct *p, struct pc_task *pt,
					   u32 c, u64 now, u32 idx)
{
	struct nvsched_wait_event *e;
	u64 wait;
	u32 k, cc;

	if (!pt->enq_at || now <= pt->enq_at) {
		pt->enq_at = 0;
		return 0;
	}
	wait = now - pt->enq_at;
	pt->enq_at = 0;
	if (c < VS_NR_CLASSES)
		__sync_fetch_and_add(&wait_hist[c][wait_bucket_us(wait / 1000) & (WAIT_BUCKETS - 1)], 1);
	if (wait < long_wait_ns)
		return wait;

	__sync_fetch_and_add(&nr_long_waits, 1);
	e = bpf_ringbuf_reserve(&wait_events, sizeof(*e), 0);
	if (!e) {
		__sync_fetch_and_add(&nr_long_wait_drops, 1);
		return wait;
	}
	e->ts = bpf_ktime_get_ns();		/* CLOCK_MONOTONIC, for correlation */
	e->wait_ns = wait;
	e->pid = p->pid;
	e->tgid = p->tgid;
	e->cls = c;
	e->cpu = scx_bpf_task_cpu(p);
	e->idx = idx;
	e->nr_cpus = 0;
	for (cc = 0; cc < VS_NR_CLASSES; cc++)
		e->ns_by_class[cc] = 0;
	for (k = 0; k < WAIT_SNAP_CPUS; k++) {
		if (!bpf_cpumask_test_cpu(k, p->cpus_ptr))
			continue;
		e->nr_cpus++;
		for (cc = 0; cc < VS_NR_CLASSES; cc++) {
			u64 cur = pc_cpu_ns(k, cc, now), was = pt->snap[k * VS_NR_CLASSES + cc];

			/* A racy read of another CPU's counters can make cur < was: clamp. */
			if (cur > was)
				e->ns_by_class[cc] += cur - was;
		}
	}
	e->avail_ns = wait * e->nr_cpus;
	bpf_ringbuf_submit(e, 0);
	return wait;
}

static __always_inline u32 pc_valid(u32 c)
{
	return (c > VS_IDLE && c < VS_NR_CLASSES) ? c : VS_NORMAL;
}

/* Record that p is about to be queued as class c. Returns the slice to use. */
static __always_inline u64 pc_prepare(struct task_struct *p, struct pc_task *pt, u32 c)
{
	c = pc_valid(c);
	if (c != pt->cls) {
		/* Changed class: start at the new class's clock, not the old one's. */
		scx_bpf_task_set_dsq_vtime(p, vtime_now[c]);
	}
	pt->cls = c;
	pt->slice = slice_ns[c];
	return pt->slice;
}

/* select_cpu found an idle CPU: run there directly. */
static __always_inline void pc_insert_local(struct task_struct *p, struct pc_task *pt)
{
	u32 c = pc_valid(pt->cls);

	__sync_fetch_and_add(&nr_enqueued[c], 1);
	__sync_fetch_and_add(&nr_direct, 1);
	pc_mark_queued(pt);
	scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, pt->slice, 0);
}

/*
 * p was just queued as class c. If an allowed CPU is running something of a
 * lower class, make it reschedule so dispatch can pick p.
 *   - p's previous CPU idle: wake just that one (keeps p where its cache is)
 *   - else: the CPU running the lowest class below c; PREEMPT it, or wake it if idle
 */
static __always_inline void pc_kick_lower(struct task_struct *p, u32 c, u64 vtime, u64 enq_flags)
{
	u32 nr = scx_bpf_nr_cpu_ids(), best_cls = c;
	s32 prev = scx_bpf_task_cpu(p), best = -1, i;
	u64 now, best_vt;

	if (nr > MAX_CPUS)
		nr = MAX_CPUS;

	if (prev >= 0 && prev < MAX_CPUS && cpu_class[prev] == VS_IDLE &&
	    bpf_cpumask_test_cpu(prev, p->cpus_ptr)) {
		scx_bpf_kick_cpu(prev, SCX_KICK_IDLE);
		__sync_fetch_and_add(&nr_kick_idle, 1);
		return;
	}

	bpf_for(i, 0, nr) {
		u32 cc;

		if (!bpf_cpumask_test_cpu(i, p->cpus_ptr))
			continue;
		cc = cpu_class[i & (MAX_CPUS - 1)];
		if (cc < best_cls) {
			best_cls = cc;
			best = i;
			if (cc == VS_IDLE)
				break;
		}
	}
	if (best < 0) {
		if (!(enq_flags & SCX_ENQ_WAKEUP))
			return;
		/* Same class: preempt the task furthest ahead in vtime, if it has had its turn. */
		now = scx_bpf_now();
		best_vt = vtime;
		bpf_for(i, 0, nr) {
			u32 k = i & (MAX_CPUS - 1);

			if (cpu_class[k] != c || !bpf_cpumask_test_cpu(i, p->cpus_ptr))
				continue;
			if (now - cpu_started[k] < wakeup_gran_ns)
				continue;
			/* Its vtime now, not at start: start + run time (default weight). */
			if (time_before(best_vt, cpu_vtime[k] + (now - cpu_started[k]))) {
				best_vt = cpu_vtime[k] + (now - cpu_started[k]);
				best = i;
			}
		}
		if (best >= 0) {
			scx_bpf_kick_cpu(best, SCX_KICK_PREEMPT);
			__sync_fetch_and_add(&nr_kick_wakeup, 1);
		}
		return;
	}
	if (best_cls == VS_IDLE) {
		scx_bpf_kick_cpu(best, SCX_KICK_IDLE);
		__sync_fetch_and_add(&nr_kick_idle, 1);
	} else {
		scx_bpf_kick_cpu(best, SCX_KICK_PREEMPT);
		__sync_fetch_and_add(&nr_kick_preempt, 1);
	}
}

/* Queue p on its class DSQ, by vtime. pc_prepare() must have run. */
static __always_inline void pc_enqueue(struct task_struct *p, struct pc_task *pt, u64 enq_flags)
{
	u32 c = pc_valid(pt->cls);
	u64 slice = pt->slice, vtime = p->scx.dsq_vtime;

	/* Don't let a sleeper bank more than one slice of credit. */
	if (time_before(vtime, vtime_now[c] - slice))
		vtime = vtime_now[c] - slice;

	__sync_fetch_and_add(&nr_enqueued[c], 1);
	pc_mark_queued(pt);
	if (!wait_since[c])
		wait_since[c] = scx_bpf_now();
	scx_bpf_dsq_insert_vtime(p, DSQ_BASE + c, slice, vtime, enq_flags);
	pc_kick_lower(p, c, vtime, enq_flags);
}

/*
 * prev_cls: prev's class right now (VS_IDLE counts as lowest), ignored if prev
 * is not still runnable.
 *
 * sched_ext calls dispatch while an expiring prev is not yet back on a DSQ, so
 * the queues alone would make a waiting lower class look like the best choice.
 * Treat a runnable prev as a candidate at its class: if nothing waiting beats
 * it (strictly: a waiting task of the same class gets its turn), refill its
 * slice and keep it on the CPU. That still counts as skipping a lower class for
 * the starvation guard.
 */
/* Move the head of class c to this CPU; restart c's wait clock. */
static __always_inline bool pc_take(s32 c)
{
	if (c < VS_LOW || c >= VS_NR_CLASSES)
		return false;
	if (!move_to_local(DSQ_BASE + c))
		return false;
	__sync_fetch_and_add(&nr_dispatched[c], 1);
	wait_since[c] = scx_bpf_dsq_nr_queued(DSQ_BASE + c) > 0 ? scx_bpf_now() : 0;
	return true;
}

static __always_inline void pc_dispatch(s32 cpu, struct task_struct *prev, u32 prev_cls)
{
	u32 slot = (u32)cpu & (MAX_CPUS - 1);
	s32 highest = -1, lowest = -1, starved = -1;
	bool keep_prev = false;
	u64 now = scx_bpf_now();
	s32 c;

	bpf_for(c, VS_LOW, VS_NR_CLASSES) {
		if (scx_bpf_dsq_nr_queued(DSQ_BASE + c) > 0) {
			if (lowest < 0)
				lowest = c;
			highest = c;
			/* Lowest class that has waited too long. */
			if (starved < 0 && wait_since[c] && now - wait_since[c] > max_wait_ns)
				starved = c;
		} else {
			wait_since[c] = 0;
		}
	}

	/* Strictly higher only: equal classes must take turns by vtime. */
	if (prev && (prev->scx.flags & SCX_TASK_QUEUED) && prev_cls > VS_IDLE &&
	    prev_cls < VS_NR_CLASSES && (s32)prev_cls > highest)
		keep_prev = true;

	if (highest < 0 && !keep_prev)
		return;

	/* Time-based guard: a lower class waited longer than max_wait_ns. */
	if (starved >= 0 && starved < (keep_prev ? (s32)prev_cls : highest)) {
		if (pc_take(starved)) {
			__sync_fetch_and_add(&nr_wait_dispatch, 1);
			starve_cnt[slot] = 0;
			return;
		}
	}

	/* Count-based guard (backstop). */
	if (lowest >= 0 && (keep_prev ? lowest < (s32)prev_cls : lowest < highest)) {
		if (++starve_cnt[slot] >= starve_limit) {
			starve_cnt[slot] = 0;
			if (pc_take(lowest)) {
				__sync_fetch_and_add(&nr_starve_dispatch, 1);
				return;
			}
		}
	} else {
		starve_cnt[slot] = 0;
	}

	if (keep_prev) {
		scx_bpf_task_set_slice(prev, slice_ns[prev_cls]);
		__sync_fetch_and_add(&nr_keep_prev, 1);
		return;
	}

	for (c = VS_HIGH; c >= VS_LOW; c--)
		if (pc_take(c))
			return;
}

/* p starts running: advance its class clock, account its wait. Returns the wait (ns). */
static __always_inline u64 pc_running(struct task_struct *p, struct pc_task *pt, u32 idx)
{
	u32 c = pc_valid(pt->cls), k = (u32)scx_bpf_task_cpu(p) & (MAX_CPUS - 1);
	u64 now = scx_bpf_now();

	pt->started = now;
	cpu_class[k] = c;
	cpu_vtime[k] = p->scx.dsq_vtime;
	cpu_started[k] = now;
	pc_cpu_switch(k, c, now);
	if (time_before(vtime_now[c], p->scx.dsq_vtime))
		vtime_now[c] = p->scx.dsq_vtime;
	return pc_account_wait(p, pt, c, now, idx);
}

/*
 * p stops running: charge the time it actually ran since running(). (Charging
 * slice - remaining would overcharge a slice cut short at a tick, and miss
 * slices refilled while it kept the CPU.)
 */
static __always_inline void pc_stopping(struct task_struct *p, struct pc_task *pt, bool runnable)
{
	u64 now = scx_bpf_now(), used = pt->started && now > pt->started ? now - pt->started : 0;

	pc_cpu_switch((u32)scx_bpf_task_cpu(p), CPU_NONE, now);
	/*
	 * Still runnable: it starts waiting now. This also covers preemption by a
	 * higher sched class (any EEVDF task in partial mode), after which the
	 * task goes back to its local DSQ without ops.enqueue.
	 */
	if (runnable)
		pc_mark_queued(pt);
	pt->started = 0;
	cpu_class[(u32)scx_bpf_task_cpu(p) & (MAX_CPUS - 1)] = VS_IDLE;
	scx_bpf_task_set_dsq_vtime(p, p->scx.dsq_vtime + scale_by_task_weight_inverse(p, used));
}

/* Highest class with queued tasks, VS_IDLE if none. */
static __always_inline u32 pc_highest_waiting(void)
{
	s32 c;

	for (c = VS_HIGH; c >= VS_LOW; c--)
		if (scx_bpf_dsq_nr_queued(DSQ_BASE + c) > 0)
			return c;
	return VS_IDLE;
}

/*
 * Tick for running task p, whose class is now cur (VS_IDLE allowed: lowest).
 * Records cur for kick targeting; yields if something better is waiting.
 */
static __always_inline void pc_tick(struct task_struct *p, u32 cur)
{
	u32 k = (u32)scx_bpf_task_cpu(p);

	if (cur >= VS_NR_CLASSES)
		cur = VS_NORMAL;
	cpu_class[k & (MAX_CPUS - 1)] = cur;
	if (k < WAIT_SNAP_CPUS && cpu_run_cls[k] != cur)
		pc_cpu_switch(k, cur, scx_bpf_now());
	if (pc_highest_waiting() > cur && p->scx.slice) {
		scx_bpf_task_set_slice(p, 0);
		__sync_fetch_and_add(&nr_tick_yield, 1);
	}
}

static __always_inline void pc_task_init(struct pc_task *pt)
{
	pt->cls = PC_NO_CLASS;
	pt->slice = SCX_SLICE_DFL;
	pt->started = 0;
	pt->enq_at = 0;
}

/* p enters the scheduler: start at the NORMAL clock. */
static __always_inline void pc_enable(struct task_struct *p, struct pc_task *pt)
{
	pt->cls = PC_NO_CLASS;
	pt->enq_at = 0;
	scx_bpf_task_set_dsq_vtime(p, vtime_now[VS_NORMAL]);
}

static __always_inline s32 pc_init(void)
{
	s32 c, ret;
	u32 k;

	for (k = 0; k < WAIT_SNAP_CPUS; k++)
		cpu_run_cls[k] = CPU_NONE;

	bpf_for(c, VS_LOW, VS_NR_CLASSES) {
		ret = scx_bpf_create_dsq(DSQ_BASE + c, -1);
		if (ret) {
			scx_bpf_error("failed to create DSQ %d (%d)", DSQ_BASE + c, ret);
			return ret;
		}
	}
	return 0;
}

#endif /* __PRIO_CORE_BPF_H */
