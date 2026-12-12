# policy_v2 step 1: sticky class only (the E2 fix), behind an option.
#
#   host_agent --sticky       vCPU class = max(current class, guest's 'last')
#                             while the guest runs something (not idle). For words
#                             the guest publishes, 'last' (highest class in the
#                             window) already includes the current class, so this is
#                             "use last when not idle"; max() also handles words with
#                             no 'last' (host defaults, slotpoke).
#   guest_agent --tick-refresh  re-publish every tick so 'last' expires after the
#                             window (otherwise a CPU running one LOW task nonstop
#                             keeps a stale HIGH 'last').
#   bench.sh: nvsched-s        both of the above.
#   wakelat: also counts late wake-ups by time since the last move (-R).
#
# Not included (staged in patches/policy_v2.py, apply only if the E2 rerun shows
# that waits right after a move dominate): migrate boost + requeue, local-yield.
# Usage: python3 patches/policy_v2_sticky.py <nvsched dir>  (only when nothing runs)
import sys
root = sys.argv[1]


def edit(path, pairs):
    s = open(path).read()
    for old, new in pairs:
        if old not in s:
            raise SystemExit(f"{path}: anchor not found:\n{old[:200]}")
        s = s.replace(old, new, 1)
    open(path, 'w').write(s)


edit(f'{root}/bpf/nvsched_host.bpf.c', [
('''const volatile bool trace_enabled = true;''',
'''const volatile bool trace_enabled = true;
const volatile bool sticky_enabled = false;	/* policy_v2 sticky (host_agent --sticky) */'''),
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
	c = VS_WORD_CLASS(w);''',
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
	c = VS_WORD_CLASS(w);'''),
('''	c = VS_WORD_CLASS(vcpu_word[t->idx]);
	if (c >= VS_NR_CLASSES)
		c = VS_NORMAL;
	if (c != VS_IDLE)
		t->last_active = c;
	return c;
}''',
'''	c = VS_WORD_CLASS(vcpu_word[t->idx]);
	if (c >= VS_NR_CLASSES)
		c = VS_NORMAL;
	/* sticky: while the guest runs something, include its recent class. */
	if (c != VS_IDLE && sticky_enabled)
		c = sticky_class(vcpu_word[t->idx]);
	if (c != VS_IDLE)
		t->last_active = c;
	return c;
}'''),
])

edit(f'{root}/bpf/nvsched_guest.bpf.c', [
('''const volatile u32 agent_tgid;''',
'''const volatile u32 agent_tgid;
const volatile bool tick_refresh = false;	/* policy_v2 sticky (guest_agent --tick-refresh) */'''),
('''void BPF_STRUCT_OPS(vsg_tick, struct task_struct *p)
{
	pc_tick(p, task_class(p));
}''',
'''void BPF_STRUCT_OPS(vsg_tick, struct task_struct *p)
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
}'''),
])

edit(f'{root}/src/host_agent.c', [
('''		{ "waits", no_argument, NULL, 'w' },''',
'''		{ "waits", no_argument, NULL, 'w' },
		{ "sticky", no_argument, NULL, 'Y' },'''),
('''		case 'w': show_waits = true; break;''',
'''		case 'w': show_waits = true; break;
		case 'Y': opt_sticky = true; break;'''),
('''	long long_wait_us = 3000;
	struct ring_buffer *rb = NULL;''',
'''	long long_wait_us = 3000;
	struct ring_buffer *rb = NULL;
	bool opt_sticky = false;'''),
('''	skel->rodata->long_wait_ns = long_wait_us * 1000ULL;''',
'''	skel->rodata->long_wait_ns = long_wait_us * 1000ULL;
	skel->rodata->sticky_enabled = opt_sticky;
	if (opt_sticky)
		printf("policy_v2: sticky\\n");'''),
('''		"  --long-wait-us N  what counts as a long wait (3000)\\n", prog);''',
'''		"  --long-wait-us N  what counts as a long wait (3000)\\n"
		"  --sticky     policy_v2: vCPU class = max(current, guest's recent class)\\n", prog);'''),
])
edit(f'{root}/src/guest_agent.c', [
(''' *   --waits              print every long wait as it happens and wait histograms on exit''',
''' *   --waits              print every long wait as it happens and wait histograms on exit
 *   --tick-refresh       policy_v2 sticky: re-publish every tick so 'last' expires'''),
('''		{ "waits", no_argument, NULL, 'w' },''',
'''		{ "waits", no_argument, NULL, 'w' },
		{ "tick-refresh", no_argument, NULL, 'X' },'''),
('''		case 'w': show_waits = true; break;''',
'''		case 'w': show_waits = true; break;
		case 'X': opt_tick_refresh = true; break;'''),
('''	bool show_waits = false;''',
'''	bool show_waits = false;
	bool opt_tick_refresh = false;'''),
('''	skel->rodata->long_wait_ns = long_wait_us * 1000ULL;''',
'''	skel->rodata->long_wait_ns = long_wait_us * 1000ULL;
	skel->rodata->tick_refresh = opt_tick_refresh;'''),
])

edit(f'{root}/bench/bench.sh', [
('''#   nvsched[-wN][-pN][-kN]  nvsched with options: -wN --max-wait-ms N (all agents),
#              -pN guest_agent --poll-us N, -kN guest_agent --wake-window-ms N
#              (e.g. nvsched-w5, nvsched-p2000, nvsched-w5-k10)''',
'''#   nvsched[-wN][-pN][-kN][-s]  nvsched with options: -wN --max-wait-ms N (all
#              agents), -pN guest_agent --poll-us N, -kN guest_agent
#              --wake-window-ms N, -s policy_v2 sticky class (host --sticky, guest
#              --tick-refresh) (e.g. nvsched-w5, nvsched-p2000, nvsched-s)'''),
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
            s)  hopt+=" --sticky"; gopt+=" --tick-refresh" ;;'''),
('''        "$HERE/build/host_agent" -q --waits $mw --vm vm0:$P0 --vm vm1:$P1 \\''',
'''        "$HERE/build/host_agent" -q --waits $mw $hopt --vm vm0:$P0 --vm vm1:$P1 \\'''),
])

edit(f'{root}/bench/eval.sh', [
('''# (A-D form the original frozen set; E is opt-in: PARTS="E1_pinned E2_moving")''',
'''# (A-D form the original frozen set; E is opt-in: PARTS="E1_pinned E2_moving")
#   S_E2_moving  E2 rerun after the sticky fix: fair nice nice0 nvsched nvsched-s, 5 reps
#                (old policy and sticky side by side; PARTS="S_E2_moving")'''),
('''want E2_moving  && part E2_moving  "$(reps 5)"  "fair nice nice0 nvsched"  WL_MODE=free B0=4''',
'''want E2_moving  && part E2_moving  "$(reps 5)"  "fair nice nice0 nvsched"  WL_MODE=free B0=4
want S_E2_moving && part S_E2_moving "$(reps 5)" "fair nice nice0 nvsched nvsched-s"  WL_MODE=free B0=4'''),
('''    for d in A_main B_medium C_light D_overhead E1_pinned E2_moving; do''',
'''    for d in A_main B_medium C_light D_overhead E1_pinned E2_moving S_E2_moving; do'''),
])

# wakelat: late wake-ups by time since the last move
edit(f'{root}/bench/wakelat.c', [
('''	int cpus[CPU_SETSIZE], nr_cpus = 0, cur_cpu = 0;
	unsigned long rotations = 0;
	long long next_rotate = 0;''',
'''	int cpus[CPU_SETSIZE], nr_cpus = 0, cur_cpu = 0;
	unsigned long rotations = 0;
	long long next_rotate = 0, last_move = start;
	/* late (>1 ms) wake-ups by time since the last move: <10 ms, 10-50 ms, later */
	unsigned long late_after_move[3] = { 0, 0, 0 }, wake_after_move[3] = { 0, 0, 0 };'''),
('''			sched_setaffinity(0, sizeof(one), &one);
			rotations++;''',
'''			sched_setaffinity(0, sizeof(one), &one);
			rotations++;
			last_move = now_ns();'''),
('''		record(hist_wake, woke - deadline);''',
'''		record(hist_wake, woke - deadline);
		if (nr_cpus > 1) {
			long long since = deadline - last_move;
			int b = since < 10000000LL ? 0 : since < 50000000LL ? 1 : 2;

			wake_after_move[b]++;
			if (woke - deadline > 1000000LL)
				late_after_move[b]++;
		}'''),
('''	printf("  worst wake-ups (us @ s since start):");''',
'''	if (rotate_ms > 0)
		printf("  late (>1 ms) wake-ups by time since last move: <10 ms %lu/%lu, 10-50 ms %lu/%lu, >50 ms %lu/%lu\\n",
		       late_after_move[0], wake_after_move[0], late_after_move[1], wake_after_move[1],
		       late_after_move[2], wake_after_move[2]);
	printf("  worst wake-ups (us @ s since start):");'''),
])
print("policy_v2 sticky applied")
