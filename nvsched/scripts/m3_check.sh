#!/usr/bin/env bash
# M3 functional check: guest scheduler + guest agent publish real per-CPU classes.
# Runs as a normal user on the host (root is only needed inside the guest, via sudo).
#
#   scripts/m3_check.sh [VM] [CPU]     (default vm0, guest CPU 2; VM needs > CPU vCPUs)
#
# Phases, each followed by a 1 ms-resolution sample of the slots from the host:
#   0 agent running, guest idle               -> all slots ~IDLE
#   1 HIGH process ("spin") pinned to CPU     -> that slot HIGH, others unaffected
#   2 process stopped (SIGSTOP)               -> that slot back to IDLE
#   3 process continued (SIGCONT)             -> HIGH again
#   4 + LOW ("spinlow") and unlisted ("spin2") processes on two other CPUs
#                                             -> those slots LOW and NORMAL
#   5 agent stopped                           -> all slots IDLE, heartbeat stops,
#                                                guest sched_ext disabled
# Output also saved to ../vm/m3_check.log.
set -u
VM=${1:-vm0}; CPU=${2:-2}
HERE=$(cd "$(dirname "$0")/.." && pwd)
SHM=/dev/shm/nvsched-$VM
OUT="$HERE/../vm/m3_check.log"
GB=/mnt/506/nvsched/build-guest
g() { "$HERE/scripts/vssh.sh" "$VM" "$@"; }
bg() { g "nohup $* >/dev/null 2>&1 </dev/null &"; }
sample() { "$HERE/build/slotdump" -d "$SHM" -s "$1"; }

exec > >(tee "$OUT") 2>&1
NCPU=$(g nproc)
(( NCPU > CPU )) || { echo "$VM has $NCPU vCPUs; need more than $CPU"; exit 1; }
OTHERS=($(seq 0 $((NCPU - 1)) | grep -vx "$CPU"))
LOWCPU=${OTHERS[-1]}; NORMCPU=${OTHERS[-2]:-${OTHERS[0]}}

echo "== $(date)  host $(uname -r)  guest $(g uname -r)  $VM: $NCPU vCPUs, test CPU $CPU"
g "cd /mnt/506/nvsched && make -s OUT=build-guest 2>&1 | grep -E 'error|warning'; cp -f $GB/spin /tmp/spinlow; cp -f $GB/spin /tmp/spin2"
g "sudo pkill -INT guest_agent; sudo pkill spin; sleep 0.5"
bg sudo $GB/guest_agent -v --high spin --low spinlow
sleep 1.5
echo "guest sched_ext: $(g 'cat /sys/kernel/sched_ext/state /sys/kernel/sched_ext/root/ops | paste -sd" "')"

echo; echo "== phase 0: agent running, guest idle"; sample 1
echo; echo "== phase 1: 'spin' (HIGH) pinned to CPU $CPU"
bg taskset -c $CPU $GB/spin; sleep 0.5
g "ps -o pid,psr,comm -C spin | tail -n +2"; sample 2
echo; echo "== phase 2: spin stopped (SIGSTOP)"
g "pkill -STOP -x spin"; sleep 0.2; sample 1
echo; echo "== phase 3: spin continued (SIGCONT)"
g "pkill -CONT -x spin"; sleep 0.2; sample 1
echo; echo "== phase 4: + 'spinlow' (LOW) on CPU $LOWCPU, 'spin2' (unlisted -> NORMAL) on CPU $NORMCPU"
bg taskset -c $LOWCPU /tmp/spinlow; bg taskset -c $NORMCPU /tmp/spin2; sleep 1.5   # agent rescans every 1 s
sample 2
echo; echo "== phase 5: agent stopped"
g "pkill -x spin; pkill -x spinlow; pkill -x spin2; sudo pkill -INT guest_agent"; sleep 1
echo "guest sched_ext: $(g cat /sys/kernel/sched_ext/state)"
sample 0.5
echo; echo "== saved to $OUT"
