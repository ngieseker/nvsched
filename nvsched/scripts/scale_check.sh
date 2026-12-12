#!/usr/bin/env bash
# Scaling check for the host side of the slot channel, without VMs. Run as root:
#
#   sudo scripts/scale_check.sh [SECS]          (default 10 s per point, ~6 min total)
#
# For each point (fake VMs x vCPUs, per-slot change rate, host_agent poll interval):
#   - N fakevcpu processes ("CPU n/KVM" threads, 1% duty) on host CPUs 3,7, so
#     host_agent finds and switches V "vCPUs" per fake VM to nvsched_host;
#   - one region file per fake VM in /dev/shm;
#   - host_agent -q, pinned to CPU 1, copying every slot every POLL us;
#   - slotchurn playing all guest agents (heartbeats every 500 us, RATE class
#     changes/s per slot) on CPU 2, and its monitor on CPU 6, measuring
#     write -> copy lag from host_agent's vcpu_word[] and host_agent's CPU use.
# CPUs 1, 2/6 and 3/7 are different physical cores on this laptop (n and n+4 are
# SMT siblings). Isolation must be OFF (isolate.sh confines other processes).
# Output: bench/results/scale-<ts>/{results.csv,summary.txt,raw/}. Policy and
# agents are unchanged; this only exercises them.
set -u
SECS=${1:-10}
HERE=$(cd "$(dirname "$0")/.." && pwd)
B=$HERE/build
POINTS=${POINTS:-"1x4 2x8 4x16 8x16 16x16"}     # fake VMs x vCPUs (max 16 VMs, 256 vCPUs)
RATES=${RATES:-"100 1000"}                      # class changes/s per slot
POLLS=${POLLS:-"50 500"}                        # host_agent --poll-us
RES=$HERE/bench/results/scale-$(date +%Y%m%d-%H%M%S)

[[ $(id -u) == 0 ]] || { echo "run as root"; exit 1; }
[[ -d /run/nvsched-isolate ]] && { echo "isolation is on: run scripts/isolate.sh off first"; exit 1; }
[[ $(cat /sys/kernel/sched_ext/state) == disabled ]] || { echo "a sched_ext scheduler is already loaded"; exit 1; }
for x in host_agent slotchurn fakevcpu; do [[ -x $B/$x ]] || { echo "missing $B/$x (make)"; exit 1; }; done
mkdir -p "$RES/raw"
exec > >(tee "$RES/summary.txt") 2>&1
echo "== $(date)  host $(uname -r)  ${SECS}s per point; points: $POINTS; rates: $RATES; polls: $POLLS"
echo "governor $(cat /sys/devices/system/cpu/cpu1/cpufreq/scaling_governor), turbo $([[ $(cat /sys/devices/system/cpu/intel_pstate/no_turbo) == 1 ]] && echo off || echo on)"
echo "vms,vcpus,slots,rate,poll_us,writes,seen,late_writes,lag_p50_us,lag_p99_us,lag_p999_us,lag_max_us,agent_cpu_pct,fallbacks_max" > "$RES/results.csv"

FAKES=(); AG=
cleanup_point() {
    [[ -n $AG ]] && { kill -INT $AG 2>/dev/null; wait $AG 2>/dev/null; AG=; }
    for p in "${FAKES[@]}"; do kill $p 2>/dev/null; wait $p 2>/dev/null; done
    FAKES=()
    rm -f /dev/shm/nvsched-scale*
}
trap cleanup_point EXIT

for poll in $POLLS; do for rate in $RATES; do for pt in $POINTS; do
    N=${pt%x*}; V=${pt#*x}; tag="${pt}-r${rate}-p${poll}"
    VMARGS=(); REGS=()
    for ((i = 0; i < N; i++)); do
        f=/dev/shm/nvsched-scale$i
        rm -f $f; truncate -s 1M $f
        taskset -c 3,7 "$B/fakevcpu" -n $V -d 1 > /dev/null < /dev/null & FAKES+=($!)
        REGS+=("$f:$V")
    done
    sleep 0.3
    for ((i = 0; i < N; i++)); do VMARGS+=(--vm "s$i:${FAKES[$i]}::/dev/shm/nvsched-scale$i"); done
    "$B/host_agent" -q --cpu 1 --poll-us $poll "${VMARGS[@]}" > "$RES/raw/$tag-host_agent.log" 2>&1 < /dev/null & AG=$!
    sleep 1
    if [[ $(cat /sys/kernel/sched_ext/state) != enabled ]]; then
        echo "!! $tag: host scheduler not enabled"; cleanup_point; continue
    fi
    out=$("$B/slotchurn" -r $rate -t $SECS -a $AG -c 2 -m 6 "${REGS[@]}" 2>&1)
    echo "$out" > "$RES/raw/$tag-slotchurn.txt"
    # read fallbacks now: heartbeats just stopped, and the agent marks a VM stale
    # only after 100 ms, so the stats so far are from the measured run
    fb=$(grep -o 'fallbacks=[0-9]*' "$RES/raw/$tag-host_agent.log" | tail -n $N | cut -d= -f2 | sort -n | tail -1)
    switched=$(grep -c "guest cpu" "$RES/raw/$tag-host_agent.log")
    cleanup_point
    line=$(grep -o 'SCALE .*' <<< "$out")
    if [[ -z $line ]]; then echo "!! $tag: $out"; continue; fi
    v() { grep -o " $1=[0-9.]*" <<< " $line" | cut -d= -f2; }
    echo "$N,$V,$((N * V)),$rate,$poll,$(v writes),$(v seen),$(v late_writes),$(v lag_p50),$(v lag_p99),$(v lag_p999),$(v lag_max),$(v agent_cpu),${fb:-?}" >> "$RES/results.csv"
    printf "%-6s slots %3d  rate %4d/s  poll %3d us: lag p50/p99/p99.9/max %s/%s/%s/%s us  host_agent %s%% CPU  seen %s/%s  vCPUs switched %s  fallbacks<=%s\n" \
        "$pt" $((N * V)) $rate $poll "$(v lag_p50)" "$(v lag_p99)" "$(v lag_p999)" "$(v lag_max)" "$(v agent_cpu)" "$(v seen)" "$(v writes)" "$switched" "${fb:-?}"
done; done; done
[[ -n ${SUDO_USER:-} ]] && chown -R "$SUDO_USER" "$RES"
echo "== results in $RES"
