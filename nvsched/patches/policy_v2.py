# policy_v2: fixes for the E2 failure (moving latency task) and the ~4 ms HIGH
# wait, each behind an option so the frozen policy stays the default:
#
#   sticky       host: vCPU class = max(current class, guest's recent 'last') while
#                the guest runs something; guest: re-publish at every tick so
#                'last' expires after the window.
#                host_agent --sticky, guest_agent --tick-refresh
#   migrate      guest: when a HIGH task is queued for another vCPU (e.g. after a
#                migration), mark that vCPU's 'last' HIGH at once (CAS on its
#                word). host: re-class vCPUs already waiting in a lower queue when
#                their class rises (scan at tick, move at dispatch).
#                guest_agent --migrate-boost, host_agent --requeue
#   local-yield  a tick also yields to a higher class waiting in this CPU's local
#                DSQ (direct inserts from select_cpu are invisible to the class
#                DSQs); long-wait events say whether the wait was a direct insert.
#                host_agent/guest_agent --local-yield
#
# bench.sh: nvsched-s (sticky), -m (migrate), -l (local-yield), e.g. nvsched-s-m-l.
# Usage: python3 patches/policy_v2.py <nvsched dir>   (only when nothing is running)
import sys
root = sys.argv[1]


def edit(path, pairs):
    s = open(path).read()
    for old, new in pairs:
        if old not in s:
            raise SystemExit(f"{path}: anchor not found:\n{old[:200]}")
        s = s.replace(old, new, 1)
    open(path, 'w').write(s)


# ------------------------------------------------------------------ stats header
edit(f'{root}/include/nvsched_stats.h', [
('''	unsigned int idx;		/* host: vCPU index (~0 if none); guest: ~0 */''',
'''	unsigned int idx;		/* host: vCPU index (~0 if none); guest: ~0 */
	unsigned int flags;		/* WAIT_EV_* */'''),
('''#define WAIT_SNAP_CPUS	8	/* CPUs whose per-class run time is snapshotted */''',
'''#define WAIT_SNAP_CPUS	8	/* CPUs whose per-class run time is snapshotted */
#define WAIT_EV_DIRECT	1	/* the wait was a direct insert into a local DSQ */'''),
])

# ------------------------------------------------------------------ shared core
edit(f'{root}/bpf/prio_core.bpf.h', [
('''const volatile u64 long_wait_ns = 3000000;	/* report waits at least this long */''',
'''const volatile u64 long_wait_ns = 3000000;	/* report waits at least this long */
const volatile bool local_yield = false;	/* policy_v2: tick sees local DSQ */'''),
('''u64 nr_wait_dispatch;''',
'''u64 nr_wait_dispatch;
u64 nr_local_yield;		/* policy_v2 local-yield */'''),
('''/* Class running on each CPU (IDLE if none of ours). Used to pick kick targets. */''',
'''/* Highest class directly inserted into each CPU's local DSQ, not yet run (local-yield). */
static u32 cpu_local_cls[MAX_CPUS];

/* Class running on each CPU (IDLE if none of ours). Used to pick kick targets. */'''),
('''struct pc_task {
	u32 cls;		/* class last queued with, PC_NO_CLASS if none */
	u32 pad;''',
'''struct pc_task {
	u32 cls;		/* class last queued with, PC_NO_CLASS if none */
	u32 direct;		/* last queued by a direct insert into a local DSQ */'''),
('''	e->idx = idx;''',
'''	e->idx = idx;
	e->flags = pt->direct ? WAIT_EV_DIRECT : 0;'''),
('''/* select_cpu found an idle CPU: run there directly. */
static __always_inline void pc_insert_local(struct task_struct *p, struct pc_task *pt)
{
	u32 c = pc_valid(pt->cls);

	__sync_fetch_and_add(&nr_enqueued[c], 1);
	__sync_fetch_and_add(&nr_direct, 1);
	pc_mark_queued(pt);''',
'''/* select_cpu found an idle CPU (cpu): run there directly. */
static __always_inline void pc_insert_local(struct task_struct *p, struct pc_task *pt, s32 cpu)
{
	u32 c = pc_valid(pt->cls);

	__sync_fetch_and_add(&nr_enqueued[c], 1);
	__sync_fetch_and_add(&nr_direct, 1);
	pc_mark_queued(pt);
	pt->direct = 1;
	if (local_yield && cpu >= 0 && cpu < MAX_CPUS) {
		u32 k = (u32)cpu & (MAX_CPUS - 1);

		if (c > cpu_local_cls[k])
			cpu_local_cls[k] = c;
	}'''),
('''	__sync_fetch_and_add(&nr_enqueued[c], 1);
	pc_mark_queued(pt);
	if (!wait_since[c])''',
'''	__sync_fetch_and_add(&nr_enqueued[c], 1);
	pc_mark_queued(pt);
	pt->direct = 0;
	if (!wait_since[c])'''),
('''/*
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
}''',
'''/*
 * Tick for running task p, whose class is now cur (VS_IDLE allowed: lowest).
 * Records cur for kick targeting; yields if something better is waiting:
 * in the class DSQs, as 'extra' (a class the caller found waiting elsewhere,
 * e.g. a re-classed vCPU), or (local-yield) in this CPU's local DSQ.
 */
static __always_inline void pc_tick(struct task_struct *p, u32 cur, u32 extra)
{
	u32 k = (u32)scx_bpf_task_cpu(p), best;

	if (cur >= VS_NR_CLASSES)
		cur = VS_NORMAL;
	cpu_class[k & (MAX_CPUS - 1)] = cur;
	if (k < WAIT_SNAP_CPUS && cpu_run_cls[k] != cur)
		pc_cpu_switch(k, cur, scx_bpf_now());

	best = pc_highest_waiting();
	if (extra > best && extra < VS_NR_CLASSES)
		best = extra;
	if (local_yield) {
		u32 kk = k & (MAX_CPUS - 1), lc = cpu_local_cls[kk];

		if (lc && scx_bpf_dsq_nr_queued(SCX_DSQ_LOCAL) == 0) {
			cpu_local_cls[kk] = 0;		/* already ran */
		} else if (lc > cur && lc > best && p->scx.slice) {
			scx_bpf_task_set_slice(p, 0);
			__sync_fetch_and_add(&nr_local_yield, 1);
			return;
		}
	}
	if (best > cur && p->scx.slice) {
		scx_bpf_task_set_slice(p, 0);
		__sync_fetch_and_add(&nr_tick_yield, 1);
	}
}'''),
])

# ------------------------------------------------------------------ host scheduler
edit(f'{root}/bpf/nvsched_host.bpf.c', [
('''const volatile bool trace_enabled = true;''',
'''const volatile bool trace_enabled = true;
const volatile bool sticky_enabled = false;	/* policy_v2 sticky */
const volatile bool requeue_enabled = false;	/* policy_v2 migrate (host half) */
u64 nr_requeue;'''),
('''/*
 * Class to queue a vCPU with. The guest reports IDLE while halted, which is
 * exactly when a vCPU wakes: use the last non-idle class the guest carried in
 * the word, then the last class we saw ourselves, then the VM's default.
 */
static u32 resolve_class(struct task_ctx *t)
{
	u32 idx = t->idx, c, l;
	u64 w;

	if (idx >= MAX_HOST_VCPUS)
		return VS_NORMAL;

	w = vcpu_word[idx];
	c = VS_WORD_CLASS(w);
	if (c == VS_IDLE || c >= VS_NR_CLASSES) {
		l = VS_WORD_LAST(w);
		if (l > VS_IDLE && l < VS_NR_CLASSES)
			return l;
		return t->last_active ? t->last_active : pc_valid(vcpu_default[idx]);
	}
	t->last_active = c;
	return c;
}''',
'''/*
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
 * (sticky: max(class, last) in all cases.)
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

/* The class a queued vCPU would get now, without side effects (requeue scan). */
static u32 peek_class(struct task_ctx *t)
{
	u64 w;
	u32 c;

	if (t->idx >= MAX_HOST_VCPUS)
		return pc_valid(t->pt.cls);
	w = vcpu_word[t->idx];
	c = sticky_enabled ? sticky_class(w) : VS_WORD_CLASS(w);
	if (c == VS_IDLE || c >= VS_NR_CLASSES) {
		c = VS_WORD_LAST(w);
		if (c == VS_IDLE || c >= VS_NR_CLASSES)
			c = t->last_active ? t->last_active : pc_valid(vcpu_default[t->idx]);
	}
	return c;
}'''),
('''/* The guest's class right now for a vCPU task; VS_IDLE (lowest) if halted. */
static u32 current_class(struct task_ctx *t)
{
	u32 c;

	if (t->idx >= MAX_HOST_VCPUS)
		return pc_valid(t->pt.cls);
	c = VS_WORD_CLASS(vcpu_word[t->idx]);
	if (c >= VS_NR_CLASSES)
		c = VS_NORMAL;
	if (c != VS_IDLE)
		t->last_active = c;
	return c;
}''',
'''/*
 * The guest's class right now for a vCPU task, for tick and dispatch; VS_IDLE
 * (lowest) if the guest is idle (halted or halt-polling: no useful work).
 * sticky: max(class, last) while the guest runs something.
 */
static u32 current_class(struct task_ctx *t)
{
	u64 w;
	u32 c;

	if (t->idx >= MAX_HOST_VCPUS)
		return pc_valid(t->pt.cls);
	w = vcpu_word[t->idx];
	c = VS_WORD_CLASS(w);
	if (c >= VS_NR_CLASSES)
		c = VS_NORMAL;
	if (c != VS_IDLE && sticky_enabled)
		c = sticky_class(w);
	if (c != VS_IDLE)
		t->last_active = c;
	return c;
}

/*
 * policy_v2 requeue: highest class a vCPU waiting in the LOW or NORMAL DSQ has
 * risen to since it was queued (VS_IDLE if none). Used by tick to yield.
 */
static u32 queued_risen(void)
{
	struct task_struct *p;
	u32 best = VS_IDLE;

	bpf_for_each(scx_dsq, p, DSQ_BASE + VS_NORMAL, 0) {
		struct task_ctx *t = lookup_tctx(p);
		u32 c;

		if (t && (c = peek_class(t)) > t->pt.cls && c > best && c < VS_NR_CLASSES)
			best = c;
	}
	bpf_for_each(scx_dsq, p, DSQ_BASE + VS_LOW, 0) {
		struct task_ctx *t = lookup_tctx(p);
		u32 c;

		if (t && (c = peek_class(t)) > t->pt.cls && c > best && c < VS_NR_CLASSES)
			best = c;
	}
	return best;
}

/*
 * policy_v2 requeue: move one vCPU that rose to at least 'floor' out of a lower
 * DSQ onto this CPU. Returns true if it moved one.
 */
static bool move_risen(s32 cpu, u32 floor)
{
	struct task_struct *p;

	bpf_for_each(scx_dsq, p, DSQ_BASE + VS_NORMAL, 0) {
		struct task_ctx *t = lookup_tctx(p);
		u32 c;

		if (!t || !bpf_cpumask_test_cpu(cpu, p->cpus_ptr))
			continue;
		c = peek_class(t);
		if (c <= t->pt.cls || c < floor || c >= VS_NR_CLASSES)
			continue;
		t->pt.cls = c;
		t->pt.slice = slice_ns[c & 3];
		scx_bpf_dsq_move_set_slice(BPF_FOR_EACH_ITER, t->pt.slice);
		if (scx_bpf_dsq_move(BPF_FOR_EACH_ITER, p, SCX_DSQ_LOCAL, 0)) {
			__sync_fetch_and_add(&nr_requeue, 1);
			return true;
		}
	}
	bpf_for_each(scx_dsq, p, DSQ_BASE + VS_LOW, 0) {
		struct task_ctx *t = lookup_tctx(p);
		u32 c;

		if (!t || !bpf_cpumask_test_cpu(cpu, p->cpus_ptr))
			continue;
		c = peek_class(t);
		if (c <= t->pt.cls || c < floor || c >= VS_NR_CLASSES)
			continue;
		t->pt.cls = c;
		t->pt.slice = slice_ns[c & 3];
		scx_bpf_dsq_move_set_slice(BPF_FOR_EACH_ITER, t->pt.slice);
		if (scx_bpf_dsq_move(BPF_FOR_EACH_ITER, p, SCX_DSQ_LOCAL, 0)) {
			__sync_fetch_and_add(&nr_requeue, 1);
			return true;
		}
	}
	return false;
}'''),
('''void BPF_STRUCT_OPS(nvsched_dispatch, s32 cpu, struct task_struct *prev)
{
	struct task_ctx *t = prev ? lookup_tctx(prev) : NULL;

	pc_dispatch(cpu, prev, t ? current_class(t) : VS_IDLE);
}''',
'''void BPF_STRUCT_OPS(nvsched_dispatch, s32 cpu, struct task_struct *prev)
{
	struct task_ctx *t = prev ? lookup_tctx(prev) : NULL;
	u32 prev_cls = t ? current_class(t) : VS_IDLE;

	/* A risen vCPU beats everything at or below its new class. */
	if (requeue_enabled) {
		u32 floor = pc_highest_waiting();

		if (prev && (prev->scx.flags & SCX_TASK_QUEUED) && prev_cls > floor)
			floor = prev_cls;
		if (floor < VS_LOW)
			floor = VS_LOW;
		if (move_risen(cpu, floor))
			return;
	}
	pc_dispatch(cpu, prev, prev_cls);
}'''),
('''	struct task_ctx *t = lookup_tctx(p);

	if (t)
		pc_tick(p, current_class(t));''',
'''	struct task_ctx *t = lookup_tctx(p);

	if (t)
		pc_tick(p, current_class(t), requeue_enabled ? queued_risen() : VS_IDLE);'''),
('''		pc_prepare(p, &t->pt, resolve_class(t));
		pc_insert_local(p, &t->pt);''',
'''		pc_prepare(p, &t->pt, resolve_class(t));
		pc_insert_local(p, &t->pt, cpu);'''),
])

# ------------------------------------------------------------------ guest scheduler
edit(f'{root}/bpf/nvsched_guest.bpf.c', [
('''const volatile u32 agent_tgid;''',
'''const volatile u32 agent_tgid;
const volatile bool tick_refresh = false;	/* policy_v2 sticky (guest half) */
const volatile bool migrate_boost = false;	/* policy_v2 migrate (guest half) */
u64 nr_remote_boost;'''),
('''	if (oc == cls && VS_WORD_LAST(old) == last)
		return;				/* no change, no write */
	cpu_word[k] = VS_WORD3(VS_WORD_SEQ(old) + 1, last, cls);
	__sync_fetch_and_add(&nr_publish, 1);
}''',
'''	if (oc == cls && VS_WORD_LAST(old) == last)
		return;				/* no change, no write */
	if (migrate_boost) {
		/* Other CPUs may raise 'last' concurrently (boost_remote): CAS. */
		u64 neww = VS_WORD3(VS_WORD_SEQ(old) + 1, last, cls);

		if (__sync_val_compare_and_swap(&cpu_word[k], old, neww) != old)
			return;		/* lost to a boost; the next publish redoes it */
	} else {
		cpu_word[k] = VS_WORD3(VS_WORD_SEQ(old) + 1, last, cls);
	}
	__sync_fetch_and_add(&nr_publish, 1);
}

/*
 * policy_v2 migrate: a HIGH task was just queued for another CPU (e.g. it
 * migrated). That CPU may be descheduled on the host as LOW and can't report
 * it, but this CPU is running: mark its 'last' HIGH now. class_seen keeps it
 * there for the window when that CPU next publishes.
 */
static void boost_remote(s32 cpu, u32 cls)
{
	u64 old, neww;
	u32 k;
	int i;

	if (cpu < 0 || cpu >= NVSCHED_MAX_VCPUS || cls <= VS_IDLE || cls >= VS_NR_CLASSES)
		return;
	k = opaque_mask((u32)cpu, NVSCHED_MAX_VCPUS - 1);
	class_seen[k][opaque_mask(cls, 3)] = scx_bpf_now();
	for (i = 0; i < 3; i++) {
		old = cpu_word[k];
		if (VS_WORD_LAST(old) >= cls)
			return;
		neww = VS_WORD3(VS_WORD_SEQ(old) + 1, cls, VS_WORD_CLASS(old));
		if (__sync_val_compare_and_swap(&cpu_word[k], old, neww) == old) {
			__sync_fetch_and_add(&nr_remote_boost, 1);
			return;
		}
	}
}

/* The CPU a just-queued task will run on, if it's another CPU; else -1. */
static s32 remote_target(struct task_struct *p, s32 cpu_hint)
{
	s32 here = bpf_get_smp_processor_id(), t = cpu_hint;

	if (p->nr_cpus_allowed == 1)
		t = bpf_cpumask_first(p->cpus_ptr);
	return t != here ? t : -1;
}'''),
('''		pc_prepare(p, &t->pt, task_class(p));
		pc_insert_local(p, &t->pt);''',
'''		pc_prepare(p, &t->pt, task_class(p));
		pc_insert_local(p, &t->pt, cpu);
		if (migrate_boost && t->pt.cls == VS_HIGH)
			boost_remote(remote_target(p, cpu), VS_HIGH);'''),
('''	pc_prepare(p, &t->pt, task_class(p));
	pc_enqueue(p, &t->pt, enq_flags);
}''',
'''	pc_prepare(p, &t->pt, task_class(p));
	pc_enqueue(p, &t->pt, enq_flags);
	if (migrate_boost && t->pt.cls == VS_HIGH)
		boost_remote(remote_target(p, scx_bpf_task_cpu(p)), VS_HIGH);
}'''),
('''void BPF_STRUCT_OPS(vsg_tick, struct task_struct *p)
{
	pc_tick(p, task_class(p));
}''',
'''void BPF_STRUCT_OPS(vsg_tick, struct task_struct *p)
{
	u32 c = task_class(p);

	pc_tick(p, c, VS_IDLE);
	/*
	 * policy_v2 sticky: re-evaluate 'last' every tick. publish() is otherwise
	 * only called on changes, so a CPU running one LOW task nonstop would keep a
	 * stale HIGH 'last' (which the host treats as sticky) long after the window.
	 */
	if (tick_refresh && p->tgid != agent_tgid)
		publish(scx_bpf_task_cpu(p), c);
}'''),
])

# ------------------------------------------------------------------ agents
edit(f'{root}/src/host_agent.c', [
('''		{ "waits", no_argument, NULL, 'w' },''',
'''		{ "waits", no_argument, NULL, 'w' },
		{ "sticky", no_argument, NULL, 'Y' },
		{ "requeue", no_argument, NULL, 'Q' },
		{ "local-yield", no_argument, NULL, 'O' },'''),
('''		case 'w': show_waits = true; break;''',
'''		case 'w': show_waits = true; break;
		case 'Y': opt_sticky = true; break;
		case 'Q': opt_requeue = true; break;
		case 'O': opt_local_yield = true; break;'''),
('''	long long_wait_us = 3000;
	struct ring_buffer *rb = NULL;''',
'''	long long_wait_us = 3000;
	struct ring_buffer *rb = NULL;
	bool opt_sticky = false, opt_requeue = false, opt_local_yield = false;'''),
('''	skel->rodata->long_wait_ns = long_wait_us * 1000ULL;''',
'''	skel->rodata->long_wait_ns = long_wait_us * 1000ULL;
	skel->rodata->sticky_enabled = opt_sticky;
	skel->rodata->requeue_enabled = opt_requeue;
	skel->rodata->local_yield = opt_local_yield;
	if (opt_sticky || opt_requeue || opt_local_yield)
		printf("policy_v2:%s%s%s\\n", opt_sticky ? " sticky" : "",
		       opt_requeue ? " requeue" : "", opt_local_yield ? " local-yield" : "");'''),
('''		"  --long-wait-us N  what counts as a long wait (3000)\\n", prog);''',
'''		"  --long-wait-us N  what counts as a long wait (3000)\\n"
		"  --sticky / --requeue / --local-yield   policy_v2 options (see patches/policy_v2.py)\\n", prog);'''),
('''	printf("enq L/N/H=%llu/%llu/%llu  disp L/N/H=%llu/%llu/%llu  direct=%llu  starve=%llu"
	       "  kick preempt/idle/wakeup=%llu/%llu/%llu  tick_yield=%llu  keep_prev=%llu  wait_guard=%llu\\n",''',
'''	printf("enq L/N/H=%llu/%llu/%llu  disp L/N/H=%llu/%llu/%llu  direct=%llu  starve=%llu"
	       "  kick preempt/idle/wakeup=%llu/%llu/%llu  tick_yield=%llu  keep_prev=%llu  wait_guard=%llu"
	       "  local_yield=%llu  requeue=%llu\\n",'''),
('''	       U(b->nr_kick_preempt), U(b->nr_kick_idle), U(b->nr_kick_wakeup), U(b->nr_tick_yield), U(b->nr_keep_prev), U(b->nr_wait_dispatch));''',
'''	       U(b->nr_kick_preempt), U(b->nr_kick_idle), U(b->nr_kick_wakeup), U(b->nr_tick_yield), U(b->nr_keep_prev), U(b->nr_wait_dispatch),
	       U(b->nr_local_yield), U(b->nr_requeue));'''),
])
edit(f'{root}/src/guest_agent.c', [
(''' *   --waits              print every long wait as it happens and wait histograms on exit''',
''' *   --waits              print every long wait as it happens and wait histograms on exit
 *   --tick-refresh / --migrate-boost / --local-yield   policy_v2 options'''),
('''		{ "waits", no_argument, NULL, 'w' },''',
'''		{ "waits", no_argument, NULL, 'w' },
		{ "tick-refresh", no_argument, NULL, 'X' },
		{ "migrate-boost", no_argument, NULL, 'M' },
		{ "local-yield", no_argument, NULL, 'O' },'''),
('''		case 'w': show_waits = true; break;''',
'''		case 'w': show_waits = true; break;
		case 'X': opt_tick_refresh = true; break;
		case 'M': opt_migrate_boost = true; break;
		case 'O': opt_local_yield = true; break;'''),
('''	bool show_waits = false;''',
'''	bool show_waits = false;
	bool opt_tick_refresh = false, opt_migrate_boost = false, opt_local_yield = false;'''),
('''	skel->rodata->long_wait_ns = long_wait_us * 1000ULL;''',
'''	skel->rodata->long_wait_ns = long_wait_us * 1000ULL;
	skel->rodata->tick_refresh = opt_tick_refresh;
	skel->rodata->migrate_boost = opt_migrate_boost;
	skel->rodata->local_yield = opt_local_yield;'''),
])
edit(f'{root}/src/waitstats.h', [
('''static inline void wait_event_tail(FILE *f, const struct nvsched_wait_event *e)
{
	unsigned long long ours = 0;
''',
'''static inline void wait_event_tail(FILE *f, const struct nvsched_wait_event *e)
{
	unsigned long long ours = 0;

	if (e->flags & WAIT_EV_DIRECT)
		fprintf(f, "(direct insert) ");'''),
])

# ------------------------------------------------------------------ bench driver
edit(f'{root}/bench/bench.sh', [
('''#   nvsched[-wN][-pN][-kN]  nvsched with options: -wN --max-wait-ms N (all agents),
#              -pN guest_agent --poll-us N, -kN guest_agent --wake-window-ms N
#              (e.g. nvsched-w5, nvsched-p2000, nvsched-w5-k10)''',
'''#   nvsched[-wN][-pN][-kN][-s][-m][-l]  nvsched with options: -wN --max-wait-ms N
#              (all agents), -pN guest_agent --poll-us N, -kN guest_agent
#              --wake-window-ms N; policy_v2 (patches/policy_v2.py): -s sticky,
#              -m migrate boost + requeue, -l local-yield
#              (e.g. nvsched-w5, nvsched-p2000, nvsched-s-m-l)'''),
('''        local mw="" gopt="" o
        for o in $(tr '-' ' ' <<< "${1#nvsched}"); do
            case $o in
            w*) mw="--max-wait-ms ${o#w}" ;;
            p*) gopt+=" --poll-us ${o#p}" ;;
            k*) gopt+=" --wake-window-ms ${o#k}" ;;''',
'''        local mw="" gopt="" hopt="" o
        for o in $(tr '-' ' ' <<< "${1#nvsched}"); do
            case $o in
            w*) mw="--max-wait-ms ${o#w}" ;;
            p*) gopt+=" --poll-us ${o#p}" ;;
            k*) gopt+=" --wake-window-ms ${o#k}" ;;
            s)  hopt+=" --sticky"; gopt+=" --tick-refresh" ;;
            m)  hopt+=" --requeue"; gopt+=" --migrate-boost" ;;
            l)  hopt+=" --local-yield"; gopt+=" --local-yield" ;;'''),
('''        "$HERE/build/host_agent" -q --waits $mw --vm vm0:$P0 --vm vm1:$P1 \\''',
'''        "$HERE/build/host_agent" -q --waits $mw $hopt --vm vm0:$P0 --vm vm1:$P1 \\'''),
])

# ------------------------------------------------------------------ evaluation parts
edit(f'{root}/bench/eval.sh', [
('''# (A-D form the original frozen set; E is opt-in: PARTS="E1_pinned E2_moving")''',
'''# (A-D form the original frozen set; E is opt-in: PARTS="E1_pinned E2_moving")
# policy_v2 round (opt-in, old policy "nvsched" and new "nvsched-s-m-l" in the same runs):
#   V_A_main    heavy, pinned:   fair nice nvsched nvsched-s-m-l                        10 reps
#   V_B_medium  medium, pinned:  fair nice nvsched nvsched-s-m-l                         5 reps
#   V_E1_pinned heavy, pinned:   nice0 nvsched nvsched-s-m-l                             5 reps
#   V_E2_moving heavy, moving every 100 ms: fair nice nice0 nvsched nvsched-s nvsched-s-m-l 5 reps
#   V_E3_moving heavy, moving every 1 s:    fair nice nice0 nvsched nvsched-s-m-l        5 reps
#   PARTS="V_A_main V_B_medium V_E1_pinned V_E2_moving V_E3_moving"'''),
('''want E2_moving  && part E2_moving  "$(reps 5)"  "fair nice nice0 nvsched"  WL_MODE=free B0=4''',
'''want E2_moving  && part E2_moving  "$(reps 5)"  "fair nice nice0 nvsched"  WL_MODE=free B0=4
want V_A_main    && part V_A_main    "$(reps 10)" "fair nice nvsched nvsched-s-m-l"
want V_B_medium  && part V_B_medium  "$(reps 5)"  "fair nice nvsched nvsched-s-m-l"  B0=1 B1=1
want V_E1_pinned && part V_E1_pinned "$(reps 5)"  "nice0 nvsched nvsched-s-m-l"
want V_E2_moving && part V_E2_moving "$(reps 5)"  "fair nice nice0 nvsched nvsched-s nvsched-s-m-l"  WL_MODE=free B0=4 WL_ROTATE_MS=100
want V_E3_moving && part V_E3_moving "$(reps 5)"  "fair nice nice0 nvsched nvsched-s-m-l"  WL_MODE=free B0=4 WL_ROTATE_MS=1000'''),
('''    for d in A_main B_medium C_light D_overhead E1_pinned E2_moving; do''',
'''    for d in A_main B_medium C_light D_overhead E1_pinned E2_moving V_A_main V_B_medium V_E1_pinned V_E2_moving V_E3_moving; do'''),
])
print("policy_v2 applied")
