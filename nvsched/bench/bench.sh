#!/usr/bin/env bash
# Benchmark: does per-process guest priority beat per-VM static priority?
#
#   sudo bench/bench.sh [SECS] [REPS] [HOST_CPUS] [CONFIGS] [HK_CPU]
#        defaults: 20 5 3,7 "fair nice static nvsched" 2
#   Run "sudo scripts/isolate.sh on" first: cores 2-3 (CPUs 2,3,6,7) reserved for the VMs.
#   (the "fair" config alone runs without root)
#
# Each VM's last vCPU is a housekeeping vCPU for its guest_agent (idle in the
# other configs, so every config has the same VM shape); it is pinned to host
# HK_CPU. All other vCPUs of vm0 and vm1 are pinned to HOST_CPUS (oversubscribed).
#   vm0: wakelat (latency-sensitive, period 2 ms, ~200 us work) on guest CPU 0
#        batch (CPU-bound) on the other non-housekeeping guest CPUs
#   vm1: batch on every non-housekeeping guest CPU
# Configs:
#   fair    default schedulers everywhere (host EEVDF, guest EEVDF)
#   nice    host EEVDF with vm0's vCPU threads at nice -10 (the admin's usual knob)
#   nice0   host EEVDF with only vm0's vCPU 0 thread at nice -10 (fixed per-vCPU
#           priority: matches nvsched only if wakelat stays on vCPU 0)
#   static  host nvsched_host with a fixed class per VM (vm0 HIGH, vm1 NORMAL),
#           no guest information, guest EEVDF
#   nvsched[-wN][-pN][-kN][-s]  nvsched with options: -wN --max-wait-ms N (all
#              agents), -pN guest_agent --poll-us N, -kN guest_agent
#              --wake-window-ms N, -s policy_v2 sticky class (host --sticky, guest
#              --tick-refresh) (e.g. nvsched-w5, nvsched-p2000, nvsched-s)
# Load (env): B0 = batch processes in vm0 (default: all non-housekeeping CPUs but
#   CPU 0), B1 = batch processes in vm1 (default: all non-housekeeping CPUs).
# Output dir (env): RES_DIR (default bench/results/<timestamp>).
# Workload mode (env): WL_MODE=pinned (default: wakelat pinned to guest CPU 0) or
#   free (wakelat may run on any non-housekeeping vCPU; batch goes on vCPUs
#   0..B0-1, and B0 may be all of them, so wakelat always shares a vCPU with batch
#   and which vCPU matters changes from wake to wake. Every config then also runs
#   wakelat at guest nice -10, so all configs prioritize it inside the guest and
#   only the host side differs). wakelat also rotates to the next vCPU every
#   WL_ROTATE_MS (default 100), so the important vCPU keeps changing.
# WL=cyclictest (opt-in; default wakelat; WL_MODE=pinned only): the latency task
#   is rt-tests' cyclictest on vm0 vCPU 0 at SCHED_OTHER (-p 0 --policy=other; with
#   -p 0 alone it silently uses SCHED_FIFO 2, and an RT task would
#   bypass the guest scheduler), one thread, 2 ms interval, started after the
#   warm-up, classified HIGH (--high cyclictest). It measures wake-up latency only:
#   wake p50/p99/p99.9/max come from its histogram (1 us buckets to 20 ms, overflow
#   counted above); missed and response columns stay empty.
# BATCH=sysbench (opt-in; default burn): the batch load is one `sysbench cpu`
#   process per VM (--cpu-max-prime=20000, threads = the burn count, taskset to
#   the same CPUs), classified like burn (vm0 --low sysbench). Its events/s,
#   averaged over the per-second reports after the warm-up, go in the batch
#   columns (unit: events/s, not Mops/s).
# wakelat runs SECS + WARM seconds and records the last SECS (warm-up excluded in
# every config). host_agent and guest_agent run with --waits; their logs (wait
# histograms, long waits with what ran meanwhile) are kept in raw/.
#   nvsched  full system: guest_agent in both VMs (vm0: wakelat HIGH, batch LOW;
#           vm1: all NORMAL), host_agent copying the slots. guest_agent runs on
#           the housekeeping vCPU: sharing a vCPU with the workload either starves
#           it (LOW vCPU) or hides the HIGH state from it (HIGH vCPU).
# Results: bench/results/<timestamp>/{results.csv,summary.txt,raw/}
set -u
WARM=2      # wakelat warm-up (s), not recorded: agents classify processes on a 1 s rescan
SECS=${1:-20}; REPS=${2:-5}; HCPUS=${3:-3,7}; CONFIGS=${4:-fair nice static nvsched}; HK=${5:-2}
for c in $CONFIGS; do
    case $c in fair|nice|nice0|static|nvsched|nvsched-*) ;;
    *) echo "unknown config '$c' (fair nice nice0 static nvsched nvsched-<opts>)"; exit 1 ;; esac
done
HERE=$(cd "$(dirname "$0")/.." && pwd)
VMDIR="$HERE/../vm"
GB=/mnt/506/nvsched/build-guest
U=${SUDO_USER:-$(id -un)}
RES="${RES_DIR:-$HERE/bench/results/$(date +%Y%m%d-%H%M%S)}"
mkdir -p "$RES/raw"
[[ $(id -u) == 0 ]] && chown -R "$U" "$HERE/bench/results"

g() { local vm=$1; shift
      if [[ $(id -u) == 0 ]]; then sudo -u "$U" "$HERE/scripts/vssh.sh" "$vm" "$@"
      else "$HERE/scripts/vssh.sh" "$vm" "$@"; fi; }
bg() { local vm=$1; shift; g "$vm" "nohup $* >/dev/null 2>&1 </dev/null &"; }

exec > >(tee "$RES/summary.txt") 2>&1
P0=$(cat "$VMDIR/vm0.pid"); P1=$(cat "$VMDIR/vm1.pid")
NC0=$(g vm0 nproc); NC1=$(g vm1 nproc)
vcpu_tids() { for t in /proc/$1/task/*; do [[ $(cat $t/comm) == CPU*/KVM ]] && echo ${t##*/}; done; }
vcpu_tid() { for t in /proc/$1/task/*; do [[ $(cat $t/comm) == "CPU $2/KVM" ]] && echo ${t##*/}; done; }
TIDS=$(vcpu_tids $P0; vcpu_tids $P1)
HK0=$((NC0 - 1)); HK1=$((NC1 - 1))                 # housekeeping guest CPUs
B0=${B0:-$((HK0 - 1))}; B1=${B1:-$HK1}               # batch processes per VM (load level)
WL_MODE=${WL_MODE:-pinned}
WL=${WL:-wakelat}
case $WL in
wakelat) HCOMM=wakelat ;;
cyclictest) HCOMM=cyclictest
    [[ $WL_MODE == pinned ]] || { echo "WL=cyclictest needs WL_MODE=pinned"; exit 1; }
    g vm0 "command -v cyclictest" >/dev/null || { echo "WL=cyclictest: cyclictest missing in vm0 (apt install rt-tests)"; exit 1; } ;;
*) echo "WL must be wakelat or cyclictest"; exit 1 ;;
esac
BATCH=${BATCH:-burn}
case $BATCH in
burn) BCOMM=batch; BUNIT="Mops/s" ;;
sysbench) BCOMM=sysbench; BUNIT="sysbench events/s"
          g vm0 "command -v sysbench" >/dev/null && g vm1 "command -v sysbench" >/dev/null \
              || { echo "BATCH=sysbench: sysbench missing in a guest"; exit 1; } ;;
*) echo "BATCH must be burn or sysbench"; exit 1 ;;
esac
B0MAX=$((HK0 - 1)); [[ $WL_MODE == free ]] && B0MAX=$HK0
(( B0 <= B0MAX && B1 <= HK1 )) || { echo "B0 <= $B0MAX and B1 <= $HK1 required"; exit 1; }
case $WL_MODE in
pinned) WL_CMD="taskset -c 0 /tmp/wakelat" ;;
free)   WL_CMD="sudo nice -n -10 taskset -c 0-$((HK0 - 1)) /tmp/wakelat -R ${WL_ROTATE_MS:-100}" ;;
*) echo "WL_MODE must be pinned or free"; exit 1 ;;
esac
HKTIDS="$(vcpu_tid $P0 $HK0) $(vcpu_tid $P1 $HK1)"

echo "== $(date)  host $(uname -r)  guest $(g vm0 uname -r)"
echo "vm0: $NC0 vCPUs, vm1: $NC1 vCPUs; workload vCPUs on host CPUs $HCPUS, housekeeping vCPUs (vm0 CPU $HK0, vm1 CPU $HK1) on host CPU $HK"
echo "${SECS}s x $REPS reps; configs: $CONFIGS; load: vm0 $WL + $B0 batch, vm1 $B1 batch; wakelat $WL_MODE; batch $BATCH ($BUNIT)"
echo "isolation: $([[ -d /run/nvsched-isolate ]] && echo "on (CPUs $(cat /run/nvsched-isolate/iso))" || echo OFF)  turbo: $([[ $(cat /sys/devices/system/cpu/intel_pstate/no_turbo) == 1 ]] && echo off || echo on)  governor: $(cat /sys/devices/system/cpu/cpu3/cpufreq/scaling_governor)"
# Keep QEMU's non-vCPU threads (I/O, main loop) off the experiment CPUs.
declare -A OLDAFF_IO
if [[ -d /run/nvsched-isolate ]]; then
    HOUSE=$(systemctl show -p AllowedCPUs --value user.slice)
    for p in $P0 $P1; do for t in /proc/$p/task/*; do
        [[ $(cat $t/comm) == CPU*/KVM ]] && continue
        OLDAFF_IO[${t##*/}]=$(taskset -pc ${t##*/} 2>/dev/null | awk '{print $NF}')
        taskset -pc "$HOUSE" ${t##*/} >/dev/null 2>&1
    done; done
fi

# Prepare guests: tools, named copies, calibration.
for vm in vm0 vm1; do
    g $vm "sudo pkill -INT guest_agent; sudo pkill -x wakelat; sudo pkill -x cyclictest; pkill -x batch; pkill -x sysbench; cp -f $GB/burn /tmp/batch; cp -f $GB/wakelat /tmp/wakelat" 2>/dev/null
done
ITERS=$(g vm0 "/tmp/wakelat -c 200")
if ! [[ $ITERS =~ ^[0-9]+$ ]]; then
    echo "wakelat calibration failed (is $GB built? in the guest: cd /mnt/506/nvsched && make OUT=build-guest)"
    for t in "${!OLDAFF_IO[@]}"; do taskset -pc "${OLDAFF_IO[$t]}" $t >/dev/null 2>&1; done
    exit 1
fi
echo "wakelat work: $ITERS iterations (~200 us unloaded)"

declare -A OLDAFF
for t in $TIDS; do OLDAFF[$t]=$(taskset -pc $t | awk '{print $NF}'); taskset -pc "$HCPUS" $t >/dev/null; done
for t in $HKTIDS; do taskset -pc "$HK" $t >/dev/null; done
AG=
stop_cfg() {
    [[ -n $AG ]] && { kill -INT $AG 2>/dev/null; wait $AG 2>/dev/null; AG=; }
    for t in $(vcpu_tids $P0); do renice -n 0 -p $t >/dev/null 2>&1; done
    for vm in vm0 vm1; do g $vm "sudo pkill -INT guest_agent" 2>/dev/null; done
    sleep 0.5
}
cleanup() {
    stop_cfg
    for vm in vm0 vm1; do g $vm "sudo pkill -x wakelat; sudo pkill -x cyclictest; pkill -x batch; pkill -x sysbench" 2>/dev/null; done
    for t in $TIDS; do taskset -pc "${OLDAFF[$t]}" $t >/dev/null 2>&1; done
    for t in "${!OLDAFF_IO[@]}"; do taskset -pc "${OLDAFF_IO[$t]}" $t >/dev/null 2>&1; done
}
trap cleanup EXIT

start_cfg() {
    case $1 in
    fair) ;;
    nice)
        for t in $(vcpu_tids $P0); do renice -n -10 -p $t >/dev/null; done ;;
    nice0)
        renice -n -10 -p "$(vcpu_tid $P0 0)" >/dev/null ;;
    static)
        "$HERE/build/host_agent" -q --static --waits --vm vm0:$P0:high --vm vm1:$P1:normal \
            > "$RES/raw/$2-host_agent.log" 2>&1 < /dev/null & AG=$! ;;
    nvsched|nvsched-*)
        local mw="" gopt="" hopt="" o
        for o in $(tr '-' ' ' <<< "${1#nvsched}"); do
            case $o in
            w*) mw="--max-wait-ms ${o#w}" ;;
            p*) gopt+=" --poll-us ${o#p}" ;;
            k*) gopt+=" --wake-window-ms ${o#k}" ;;
            s)  hopt+=" --sticky"; gopt+=" --tick-refresh" ;;
            *) echo "!! unknown nvsched option '$o' in $1"; return 1 ;;
            esac
        done
        g vm0 "sudo sh -c 'taskset -c $HK0 $GB/guest_agent --waits $mw $gopt --high $HCOMM --low $BCOMM > /tmp/ga.log 2>&1' >/dev/null 2>&1 </dev/null &"
        g vm1 "sudo sh -c 'taskset -c $HK1 $GB/guest_agent --waits $mw $gopt > /tmp/ga.log 2>&1' >/dev/null 2>&1 </dev/null &"
        sleep 1
        "$HERE/build/host_agent" -q --waits $mw $hopt --vm vm0:$P0 --vm vm1:$P1 \
            > "$RES/raw/$2-host_agent.log" 2>&1 < /dev/null & AG=$! ;;
    esac
    sleep 1.5
    if [[ $1 == static || $1 == nvsched* ]] && [[ $(cat /sys/kernel/sched_ext/state) != enabled ]]; then
        echo "!! $1: host scheduler not enabled (need root?)"; return 1
    fi
}

# Run one measurement; writes raw outputs and appends to results.csv.
run_one() {
    local cfg=$1 rep=$2 tag="$1-r$2" b0="" b1=""
    local T=$((SECS + WARM))
    local c0=1; [[ $WL_MODE == free ]] && c0=0    # free: batch also on vCPU 0
    for ((c = c0; c < c0 + B0; c++)); do b0+="taskset -c $c /tmp/batch $T $WARM > /tmp/b$c.out & "; done
    for ((c = 0; c < B1; c++)); do b1+="taskset -c $c /tmp/batch $T $WARM > /tmp/b$c.out & "; done
    if [[ $BATCH == sysbench ]]; then       # one process per VM, same CPUs and count as burn
        sb() { (( $2 > 0 )) && echo "taskset -c $1-$(($1 + $2 - 1)) sysbench cpu --threads=$2 --time=$T --cpu-max-prime=20000 --report-interval=1 run > /tmp/bs.out 2>&1 & "; }
        b0=$(sb $c0 $B0); b1=$(sb 0 $B1)
    fi
    g vm1 "rm -f /tmp/b*.out; nohup sh -c '$b1 wait' >/dev/null 2>&1 </dev/null &"
    local wl_run="$WL_CMD -d $T -W $WARM -p 2000 -n $ITERS"
    [[ $WL == cyclictest ]] && wl_run="sleep $WARM; sudo cyclictest -q -t1 -a 0 -p 0 --policy=other -i 2000 -D $SECS -h 20000"
    g vm0 "rm -f /tmp/b*.out /tmp/wl.out; nohup sh -c '$b0 $wl_run > /tmp/wl.out; wait' >/dev/null 2>&1 </dev/null &"
    # Agent CPU use: guest_agent's CPU time in the guest, and the housekeeping
    # vCPU threads' CPU time on the host (KVM halt polling shows up only here).
    local ga0 ga1 h0a h1a h0b h1b
    h0a=$(awk '{print $1}' /proc/$P0/task/$(vcpu_tid $P0 $HK0)/schedstat)
    h1a=$(awk '{print $1}' /proc/$P1/task/$(vcpu_tid $P1 $HK1)/schedstat)
    local t0 t1 agent_ticks='for p in $(pgrep -x guest_agent); do cat /proc/$p/stat; done | awk "{s+=\$14+\$15} END {print s+0}"'
    t0=$(date +%s.%N)
    ga0=$(g vm0 "$agent_ticks" 2>/dev/null); ga1=$(g vm1 "$agent_ticks" 2>/dev/null)
    sleep $((SECS / 2))
    local mhz
    mhz=$(for c in ${HCPUS//,/ }; do echo $(( $(cat /sys/devices/system/cpu/cpu$c/cpufreq/scaling_cur_freq) / 1000 )); done | paste -sd/)
    sleep $((SECS - SECS / 2 + WARM + 2))
    h0b=$(awk '{print $1}' /proc/$P0/task/$(vcpu_tid $P0 $HK0)/schedstat)
    h1b=$(awk '{print $1}' /proc/$P1/task/$(vcpu_tid $P1 $HK1)/schedstat)
    local gb0 gb1
    gb0=$(g vm0 "$agent_ticks" 2>/dev/null); gb1=$(g vm1 "$agent_ticks" 2>/dev/null)
    t1=$(date +%s.%N)
    g vm0 "cat /tmp/wl.out; cat /tmp/b*.out" > "$RES/raw/$tag-vm0.txt"
    g vm1 "cat /tmp/b*.out" > "$RES/raw/$tag-vm1.txt"
    local wl r0 r1
    if [[ $WL == cyclictest ]]; then
        # histogram lines "BUCKET_US COUNT"; overflows (>= 20 ms) count as 20000
        wl=$(awk '/^[0-9]+[ \t]+[0-9]+$/ { h[$1 + 0] += $2; n += $2 }
                  /Histogram Overflows:/ { o += $NF + 0 }
                  /Max Latencies:/ { m = $NF + 0 }
                  function p(q,   a, i) { a = 0; for (i = 0; i < 20000; i++) { a += h[i]; if (a > q * (n + o)) return i } return 20000 }
                  END { if (n + o) printf "%d,,%d,%d,%d,%d,,,,", n + o, p(.5), p(.99), p(.999), m }' "$RES/raw/$tag-vm0.txt")
    else
    wl=$(grep -o 'RESULT n=.*' "$RES/raw/$tag-vm0.txt" | sed 's/RESULT //; s/[a-z_0-9]*=//g; s/ /,/g')
    fi
    if [[ $BATCH == sysbench ]]; then
        # mean of the per-second eps reports after the warm-up ("[ Ns ] thds: k eps: R ...")
        sbrate() { awk -v w=$WARM '/^\[ *[0-9]+s \]/ { t = $2 + 0; if (t > w) { for (i = 1; i < NF; i++) if ($i == "eps:") { s += $(i + 1); n++ } } }
                                    END { printf "%.1f", n ? s / n : 0 }' "$1"; }
        r0=$(sbrate "$RES/raw/$tag-vm0.txt"); r1=$(sbrate "$RES/raw/$tag-vm1.txt")
    else
    r0=$(grep -o 'ops=[0-9]* rate=[0-9.]*' "$RES/raw/$tag-vm0.txt" | awk -F'rate=' '{s+=$2} END {printf "%.1f", s}')
    r1=$(grep -o 'ops=[0-9]* rate=[0-9.]*' "$RES/raw/$tag-vm1.txt" | awk -F'rate=' '{s+=$2} END {printf "%.1f", s}')
    fi
    # agent% from guest CPU ticks (USER_HZ=100), hk% from host schedstat ns, both over
    # the measured wall time between the two samples.
    local cost
    cost=$(awk -v t=$(echo "$t1 - $t0" | bc) -v a0=$((gb0 - ga0)) -v a1=$((gb1 - ga1)) \
               -v h0=$((h0b - h0a)) -v h1=$((h1b - h1a)) \
               'BEGIN { printf "%.1f,%.1f,%.1f,%.1f", a0 / t, a1 / t, h0 / (t * 1e7), h1 / (t * 1e7) }')
    echo "$cfg,$rep,$wl,$r0,$r1,$cost" >> "$RES/results.csv"
    printf "  %-9s rep %d: wake p50/p99/p99.9 %s us  resp p99 %s us  missed %s  batch vm0 %s vm1 %s $BUNIT  MHz %s\n" \
        "$cfg" "$rep" "$(echo "$wl" | awk -F, '{print $3"/"$4"/"$5}')" "$(echo "$wl" | awk -F, '{print $8}')" \
        "$(echo "$wl" | awk -F, '{print $2}')" "$r0" "$r1" "$mhz"
}

echo "cfg,rep,n,missed,wake_p50,wake_p99,wake_p999,wake_max,resp_p50,resp_p99,resp_p999,resp_max,batch_vm0_Mops,batch_vm1_Mops,agent_vm0_pct,agent_vm1_pct,hk_host_vm0_pct,hk_host_vm1_pct" > "$RES/results.csv"
for ((rep = 1; rep <= REPS; rep++)); do
    echo; echo "== rep $rep"
    for cfg in $CONFIGS; do
        start_cfg $cfg "$cfg-r$rep" || { stop_cfg; continue; }
        run_one $cfg $rep
        [[ -n $AG ]] && grep -h "fallbacks" "$RES/raw/$cfg-r$rep-host_agent.log" | tail -2 | sed 's/^/           /'
        stop_cfg
        if [[ $cfg == nvsched* ]]; then
            g vm0 "cat /tmp/ga.log" > "$RES/raw/$cfg-r$rep-guest_agent-vm0.log" 2>/dev/null
            g vm1 "cat /tmp/ga.log" > "$RES/raw/$cfg-r$rep-guest_agent-vm1.log" 2>/dev/null
        fi
        [[ -f $RES/raw/$cfg-r$rep-host_agent.log ]] && grep -E "wakelat|vm0 cpu0 " "$RES/raw/$cfg-r$rep-host_agent.log" | grep -v LONGWAIT | sed 's/^/           host /'
        grep -h "worst wake-ups" "$RES/raw/$cfg-r$rep-vm0.txt" | sed 's/^ */           /'
    done
done

echo; echo "== median over reps (us; batch in $BUNIT; agent% = guest_agent CPU in the guest; hk% = housekeeping vCPU thread CPU on the host)"
python3 - "$RES/results.csv" <<'EOF'
import csv, statistics, sys
rows = list(csv.DictReader(open(sys.argv[1])))
cols = ["wake_p50", "wake_p99", "wake_p999", "resp_p50", "resp_p99", "resp_p999", "missed",
        "batch_vm0_Mops", "batch_vm1_Mops", "agent_vm0_pct", "agent_vm1_pct",
        "hk_host_vm0_pct", "hk_host_vm1_pct"]
print("%-9s " % "config" + " ".join("%10s" % c.replace("batch_", "").replace("_Mops", "").replace("_pct", "%").replace("hk_host_", "hk_") for c in cols))
for cfg in dict.fromkeys(r["cfg"] for r in rows):
    rs = [r for r in rows if r["cfg"] == cfg]
    vals = []
    for c in cols:
        try:
            vals.append(statistics.median(float(r[c]) for r in rs if r[c] != ""))
        except statistics.StatisticsError:
            vals.append(float("nan"))
    print("%-9s " % cfg + " ".join("%10.1f" % v for v in vals))
EOF
echo; echo "== results in $RES"
