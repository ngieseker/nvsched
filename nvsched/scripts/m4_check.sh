#!/usr/bin/env bash
# M4 functional check: two VMs share one host CPU; the guest's priority decides
# who gets it. Run as root on the host.
#
#   sudo scripts/m4_check.sh [LONG_SECS] [HOST_CPU] [HK_CPU]   (defaults 600, 7, 2)
#
# Setup: vm0 and vm1 each run a CPU-bound "spin" pinned to guest CPU 0, with
# guest_agent on each VM's last (housekeeping) vCPU. vm0's agent registers spin
# as HIGH, vm1's as LOW. Both VMs' "CPU 0/KVM" threads are pinned to HOST_CPU,
# the housekeeping vCPUs to HK_CPU (so they can't take time on HOST_CPU).
# Expected B split with the current policy: vm0 most, vm1 a few percent (LOW is
# served whenever it has waited > max_wait, 10 ms), not the 99.7/0.3 of the
# first M4 version (count-based guard only).
#
# Phases (CPU share of the two vCPU-0 threads from /proc/.../schedstat):
#   A  baseline: no host_agent (both in the fair class)       -> ~50/50
#   B  host_agent running, vm0 HIGH vs vm1 LOW                 -> vm0 most, vm1 > 0
#   C  vm0's spin stopped (SIGSTOP): vm0's vCPU 0 goes IDLE    -> vm1 takes the CPU
#   D  long run (LONG_SECS) of B: watchdog must not eject us   -> sched_ext stays enabled
# Output also saved to ../vm/m4_check.log.
set -u
LONG=${1:-600}; HCPU=${2:-7}; HKCPU=${3:-2}
HERE=$(cd "$(dirname "$0")/.." && pwd)
VMDIR="$HERE/../vm"
OUT="$VMDIR/m4_check.log"
GB=/mnt/506/nvsched/build-guest
U=${SUDO_USER:-root}
g() { local vm=$1; shift; sudo -u "$U" "$HERE/scripts/vssh.sh" "$vm" "$@"; }
bg() { local vm=$1; shift; g "$vm" "nohup $* >/dev/null 2>&1 </dev/null &"; }

exec > >(tee "$OUT") 2>&1
P0=$(cat "$VMDIR/vm0.pid"); P1=$(cat "$VMDIR/vm1.pid")
vcpu_tid() { for t in /proc/$1/task/*; do [[ $(cat $t/comm) == "CPU $2/KVM" ]] && echo ${t##*/}; done; }
T0=$(vcpu_tid $P0 0); T1=$(vcpu_tid $P1 0)
NC0=$(g vm0 nproc); NC1=$(g vm1 nproc)
HK0=$((NC0 - 1)); HK1=$((NC1 - 1))
TH0=$(vcpu_tid $P0 $HK0); TH1=$(vcpu_tid $P1 $HK1)
runtime() { awk '{print $1}' /proc/$1/task/$2/schedstat; }
# share SECS LABEL: print the two vCPU-0 threads' share of HOST_CPU over SECS seconds
share() {
    local a0 a1 b0 b1 d0 d1
    a0=$(runtime $P0 $T0); a1=$(runtime $P1 $T1); sleep "$1"
    b0=$(runtime $P0 $T0); b1=$(runtime $P1 $T1)
    d0=$((b0 - a0)); d1=$((b1 - a1))
    awk -v d0=$d0 -v d1=$d1 -v s="$1" -v l="$2" 'BEGIN {
        printf "  %-28s vm0 vCPU0 %5.1f%% of the CPU   vm1 vCPU0 %5.1f%%   (vm0 share of the pair: %5.1f%%)\n",
               l, d0 / (s * 1e7), d1 / (s * 1e7), (d0 + d1) ? 100 * d0 / (d0 + d1) : 0 }'
}

echo "== $(date)  host $(uname -r)  host CPU $HCPU (housekeeping vCPUs on $HKCPU)  long run ${LONG}s"
echo "vm0 pid $P0 vCPU0 tid $T0 | vm1 pid $P1 vCPU0 tid $T1"

# Guests: agent on the housekeeping vCPU, spin on CPU 0.
for vm in vm0 vm1; do g $vm "sudo pkill -INT guest_agent; pkill -x spin; sleep 0.3" ; done
bg vm0 sudo taskset -c $HK0 $GB/guest_agent --high spin
bg vm1 sudo taskset -c $HK1 $GB/guest_agent --low spin
sleep 1.5
bg vm0 taskset -c 0 $GB/spin
bg vm1 taskset -c 0 $GB/spin
sleep 2.5            # guest_agent rescans /proc every second: let it classify spin
for vm in vm0 vm1; do echo "$vm: sched_ext $(g $vm cat /sys/kernel/sched_ext/state), $(g $vm 'ps -o psr=,comm= -C spin')"; done
echo "slots:"; for vm in vm0 vm1; do "$HERE/build/slotdump" -d /dev/shm/nvsched-$vm -s 0.5 | sed -n '3,4p' | sed "s/^/  $vm/"; done

# Pin both vCPU-0 threads to one host CPU, housekeeping vCPUs to another (restored on exit).
OLD0=$(taskset -pc $T0 | awk '{print $NF}'); OLD1=$(taskset -pc $T1 | awk '{print $NF}')
OLDH0=$(taskset -pc $TH0 | awk '{print $NF}'); OLDH1=$(taskset -pc $TH1 | awk '{print $NF}')
taskset -pc $HCPU $T0 >/dev/null; taskset -pc $HCPU $T1 >/dev/null
taskset -pc $HKCPU $TH0 >/dev/null; taskset -pc $HKCPU $TH1 >/dev/null
AG=
cleanup() {
    [[ -n $AG ]] && { kill -INT $AG 2>/dev/null; wait $AG 2>/dev/null; }
    taskset -pc $OLD0 $T0 >/dev/null 2>&1; taskset -pc $OLD1 $T1 >/dev/null 2>&1
    taskset -pc $OLDH0 $TH0 >/dev/null 2>&1; taskset -pc $OLDH1 $TH1 >/dev/null 2>&1
    g vm0 "pkill -CONT -x spin; pkill -x spin; sudo pkill -INT guest_agent"
    g vm1 "pkill -x spin; sudo pkill -INT guest_agent"
}
trap cleanup EXIT

echo; echo "== A: baseline, no host_agent"
share 10 "A baseline (fair class)"

echo; echo "== B: host_agent, vm0 HIGH vs vm1 LOW"
"$HERE/build/host_agent" -q --vm vm0:$P0 --vm vm1:$P1 > "$VMDIR/m4_agent.log" 2>&1 < /dev/null & AG=$!
sleep 2
echo "host sched_ext: $(cat /sys/kernel/sched_ext/state) ($(cat /sys/kernel/sched_ext/root/ops 2>/dev/null))"
share 10 "B nvsched HIGH vs LOW"
tail -3 "$VMDIR/m4_agent.log" | sed 's/^/  agent: /'

echo; echo "== C: vm0's spin stopped (its vCPU 0 goes idle)"
g vm0 "pkill -STOP -x spin"; sleep 1
share 5 "C vm0 idle"
g vm0 "pkill -CONT -x spin"; sleep 1
share 5 "C' vm0 resumed"

echo; echo "== D: long run, ${LONG}s"
end=$((SECONDS + LONG)); ok=1
a0=$(runtime $P0 $T0); a1=$(runtime $P1 $T1)
while (( SECONDS < end )); do
    sleep 10
    st=$(cat /sys/kernel/sched_ext/state)
    if [[ $st != enabled ]] || ! kill -0 $AG 2>/dev/null; then ok=0; echo "  scheduler $st at t=$((LONG - end + SECONDS))s"; break; fi
done
b0=$(runtime $P0 $T0); b1=$(runtime $P1 $T1)
awk -v d0=$((b0 - a0)) -v d1=$((b1 - a1)) -v s=$LONG 'BEGIN {
    printf "  D over %ds: vm0 vCPU0 %.1f%%  vm1 vCPU0 %.2f%%  (vm0 share %.1f%%)\n", s, d0 / (s * 1e7), d1 / (s * 1e7), 100 * d0 / (d0 + d1) }'
echo "  sched_ext still $(cat /sys/kernel/sched_ext/state); watchdog: $([[ $ok == 1 ]] && echo 'no ejection' || echo EJECTED)"
grep -E "EXIT|error" "$VMDIR/m4_agent.log" | sed 's/^/  agent: /'
tail -3 "$VMDIR/m4_agent.log" | sed 's/^/  agent: /'
echo; echo "== saved to $OUT (agent log: $VMDIR/m4_agent.log)"
