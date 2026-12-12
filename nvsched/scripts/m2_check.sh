#!/usr/bin/env bash
# M2 functional check: shared-memory channel, driven by slotpoke. Run as root.
#
#   sudo scripts/m2_check.sh vm [VM]       real VM: slotpoke runs in the guest over ssh,
#                                          host_agent on the host (default VM vm0)
#   sudo scripts/m2_check.sh local [BUILD] rehearsal: fakevcpu + a region file, all local
#
# Phases (each marked in the trace):
#   1 header ok, no heartbeat   -> SILENT, both vCPUs on the default (NORMAL)
#   2 heartbeat running         -> LIVE (slots still IDLE -> host keeps last active class)
#   3 slot 0 = HIGH             -> host logs class=3 for vCPU 0's tid only
#   4 slot 1 = LOW              -> class=1 for vCPU 1's tid
#   5 heartbeat stopped         -> SILENT within ~100 ms, both back to NORMAL
#   6 heartbeat restarted       -> LIVE, HIGH/LOW restored from the slots
# Output also saved to ../vm/m2_check.log (vm) or ./m2_check.log (local).
set -u
MODE=${1:-vm}
HERE=$(cd "$(dirname "$0")/.." && pwd)
T=/sys/kernel/tracing
LOG=$(mktemp -d)

if [[ $MODE == vm ]]; then
    VM=${2:-vm0}
    PID=$(cat "$HERE/../vm/$VM.pid")
    OUT="$HERE/../vm/m2_check.log"
    GB=/mnt/506/nvsched/build-guest
    guest()   { sudo -u "${SUDO_USER:-root}" "$HERE/scripts/vssh.sh" "$VM" "$@"; }
    poke()    { guest "sudo $GB/slotpoke $*"; }
    hb_start(){ guest "sudo nohup $GB/slotpoke heartbeat 0 1000 >/dev/null 2>&1 </dev/null &"; }
    hb_stop() { guest "sudo pkill -f 'slotpoke heartbeat'"; }
    AGENT_VM="$VM:$PID"
    guest "cd /mnt/506/nvsched && make -s OUT=build-guest tools" >/dev/null
else
    B=${2:-build}
    OUT="$PWD/m2_check.log"
    SHM=/dev/shm/nvsched-m2test
    truncate -s 1M "$SHM"
    "$B/fakevcpu" -n 2 -d 20 > "$LOG/fake" < /dev/null & PID=$!
    sleep 0.3
    poke()    { "$B/slotpoke" -d "$SHM" "$@"; }
    hb_start(){ "$B/slotpoke" -d "$SHM" heartbeat 0 1000 >/dev/null 2>&1 < /dev/null & HB=$!; }
    hb_stop() { kill $HB; wait $HB 2>/dev/null; }
    AGENT_VM="fake:$PID::$SHM"
fi
AGENT=${AGENT:-$HERE/build/host_agent}
[[ $MODE == local && -x ${2:-build}/host_agent ]] && AGENT=${2:-build}/host_agent

exec > >(tee "$OUT") 2>&1
mark() { echo "M2PHASE $1" > $T/trace_marker; echo; echo "== phase $1: $2"; }

echo "== $(date)  kernel $(uname -r)  mode $MODE  target pid $PID"
OLDCLK=$(sed -n 's/.*\[\(.*\)\].*/\1/p' $T/trace_clock)
echo mono > $T/trace_clock; echo 1 > $T/tracing_on; echo > $T/trace
# Stream the trace to a file: the ring buffer wraps long before the run ends.
cat $T/trace_pipe > "$LOG/trace" & TP=$!

poke init 2 normal
"$AGENT" -v --vm "$AGENT_VM" > "$LOG/agent" 2>&1 < /dev/null & AG=$!
cleanup() { hb_stop 2>/dev/null; kill -INT $AG 2>/dev/null; wait $AG 2>/dev/null;
            [[ $MODE == local ]] && { kill $PID; rm -f "$SHM"; }
            kill $TP 2>/dev/null; echo "$OLDCLK" > $T/trace_clock; rm -rf "$LOG"; }
trap cleanup EXIT
sleep 1

mark 1 "header ok, no heartbeat";  sleep 1
mark 2 "heartbeat running";        hb_start; sleep 1
mark 3 "slot 0 -> HIGH";           poke set 0 high; sleep 1.5
mark 4 "slot 1 -> LOW";            poke set 1 low; sleep 1.5
mark 5 "heartbeat stopped";        hb_stop; sleep 1
mark 6 "heartbeat restarted";      hb_start; sleep 1.5
hb_stop; kill -INT $AG; wait $AG 2>/dev/null
sleep 0.3; kill $TP 2>/dev/null; wait $TP 2>/dev/null

echo; echo "== agent output"; cat "$LOG/agent"

echo; echo "== host scheduler's class per vCPU tid, per phase (from trace: enqueue/running lines)"
for t in $(ls /proc/$PID/task); do
    c=$(cat /proc/$PID/task/$t/comm 2>/dev/null)
    [[ $c == CPU*/KVM ]] && echo "$t $c"
done > "$LOG/tids"
awk -v tidfile="$LOG/tids" '
    BEGIN { while ((getline l < tidfile) > 0) { split(l, a, " "); name[a[1]] = a[2] " " a[3] } phase = 0 }
    /M2PHASE/ { phase = $NF; next }
    /nvsched (enqueue|running) tid=/ {
        match($0, /tid=[0-9]+/); tid = substr($0, RSTART + 4, RLENGTH - 4)
        match($0, /class=[0-9]+/); cls = substr($0, RSTART + 6, RLENGTH - 6)
        n[phase, tid, cls]++; seen[tid] = 1; if (!(tid in name)) name[tid] = "NOT-A-VCPU"
    }
    END {
        split("IDLE LOW NORMAL HIGH", cn, " ")
        for (p = 0; p <= 6; p++) {
            printf "  phase %d:", p
            for (tid in seen) {
                s = ""
                for (c = 0; c <= 3; c++) if (n[p, tid, c]) s = s sprintf(" %s x%d", cn[c + 1], n[p, tid, c])
                printf "   [%s tid %s]%s", name[tid], tid, (s == "" ? " (no events)" : s)
            }
            printf "\n"
        }
    }' "$LOG/trace"

echo; echo "== fallback latency (agent measured time since the last heartbeat change)"
grep -o "no heartbeat for [0-9.]* ms" "$LOG/agent" || echo "  (none recorded)"
echo; echo "== saved to $OUT"
