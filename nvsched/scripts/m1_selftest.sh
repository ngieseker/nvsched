#!/usr/bin/env bash
# M1 rehearsal without a VM: fake "CPU n/KVM" processes driven by host_agent.
# Runs anywhere host_agent runs (we use it inside the guest). Needs root.
#   scripts/m1_selftest.sh [BUILD_DIR] [CPU]
set -u
B=${1:-build}; CPU=${2:-1}; LOG=$(mktemp -d)
cleanup() { kill $HI $LO 2>/dev/null; kill -INT $AG 2>/dev/null; wait 2>/dev/null; }
trap cleanup EXIT

# Two fake VMs, both 100% busy, both pinned to one CPU so they contend.
taskset -c "$CPU" "$B/fakevcpu" -n 2 -d 100 >"$LOG/hi" </dev/null & HI=$!
taskset -c "$CPU" "$B/fakevcpu" -n 2 -d 100 >"$LOG/lo" </dev/null & LO=$!
sleep 0.5

echo 1 > /sys/kernel/tracing/tracing_on; echo > /sys/kernel/tracing/trace
"$B/host_agent" --static --vm hi:$HI:high --vm lo:$LO:low >"$LOG/agent" 2>&1 </dev/null & AG=$!
sleep 1
echo "== agent"; head -6 "$LOG/agent"
echo "== scheduler: $(cat /sys/kernel/sched_ext/state) / $(cat /sys/kernel/sched_ext/root/ops 2>/dev/null)"
echo "== ps (EXT class expected)"; ps -eLo tid,cls,comm | grep -E "KVM|CLS"

sleep 4
echo "== trace_pipe sample"; head -c 100000 /sys/kernel/tracing/trace | grep "nvsched " | awk '{$1=$1};1' | head -8
echo "== tids seen in trace"; grep -oE "nvsched (enqueue|running) tid=[0-9]+" /sys/kernel/tracing/trace | awk '{print $3}' | sort | uniq -c
echo "== CPU time per fake VM over 5 s (high should dominate; low > 0 via starvation guard)"
for p in $HI $LO; do ps -o pid=,time=,pcpu= -p $p; done
tail -1 "$LOG/agent"

echo "== SIGKILL agent"; kill -9 $AG; wait $AG 2>/dev/null; sleep 0.5
echo "scheduler: $(cat /sys/kernel/sched_ext/state)"
ps -eLo tid,cls,comm | grep KVM
for p in $HI $LO; do kill -0 $p && echo "pid $p still alive"; done
rm -rf "$LOG"
