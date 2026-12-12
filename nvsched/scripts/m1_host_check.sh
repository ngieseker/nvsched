#!/usr/bin/env bash
# M1 functional check on the host against a running VM. Run as root.
#   sudo scripts/m1_host_check.sh [VM] [CLASS]
# Prints everything and also saves it to ../vm/m1_check.log.
set -u
VM=${1:-vm0}; CLASS=${2:-high}
HERE=$(cd "$(dirname "$0")/.." && pwd)
PID=$(cat "$HERE/../vm/$VM.pid")
OUT="$HERE/../vm/m1_check.log"
T=/sys/kernel/tracing
exec > >(tee "$OUT") 2>&1

echo "== $(date)  kernel $(uname -r)  $VM qemu pid $PID"
echo "== before: sched_ext $(cat /sys/kernel/sched_ext/state)"; ps -eLo tid,cls,comm | grep -E "CLS|KVM"

echo 1 > $T/tracing_on; echo > $T/trace
"$HERE/build/host_agent" --static --vm "$VM:$PID:$CLASS" > /tmp/m1_agent.out 2>&1 < /dev/null & AG=$!
sleep 1
echo "== agent"; head -5 /tmp/m1_agent.out
echo "== during: sched_ext $(cat /sys/kernel/sched_ext/state) ($(cat /sys/kernel/sched_ext/root/ops 2>/dev/null))"
ps -eLo tid,cls,comm | grep -E "CLS|KVM"

# Make the guest do some work so the vCPUs are busy.
sudo -u "${SUDO_USER:-root}" "$HERE/scripts/vssh.sh" "$VM" 'timeout 3 sh -c "yes >/dev/null & yes >/dev/null & wait"' 2>/dev/null
sleep 1
echo "== trace (first 15 nvsched lines)"; grep "nvsched " $T/trace | head -15
echo "== comm of every task seen in nvsched trace lines (expect only KVM vCPU tids)"
grep -oE "nvsched (enqueue|running|enable) tid=[0-9]+" $T/trace | awk -F= '{print $2}' | sort -u | while read t; do
    printf "  tid %s: %s\n" "$t" "$(cat /proc/$PID/task/$t/comm 2>/dev/null || echo NOT-A-VCPU)"; done
echo "== stats"; tail -1 /tmp/m1_agent.out

echo "== kill -9 agent"; kill -9 $AG; wait $AG 2>/dev/null; sleep 0.5
echo "after: sched_ext $(cat /sys/kernel/sched_ext/state)"; ps -eLo tid,cls,comm | grep KVM
echo "VM alive: $(kill -0 $PID && echo yes || echo NO)"
echo "guest responds: $(sudo -u "${SUDO_USER:-root}" "$HERE/scripts/vssh.sh" "$VM" 'uptime' 2>&1)"

# Restore SCHED_OTHER (a kill -9 leaves policy 7, run by the fair class).
for t in $(ls /proc/$PID/task); do chrt -o -p 0 $t 2>/dev/null; done
echo "restored:"; ps -eLo tid,cls,comm | grep KVM
echo "== saved to $OUT"
