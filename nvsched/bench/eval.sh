#!/usr/bin/env bash
# Frozen evaluation matrix for the report. Run as root, with isolation on:
#
#   sudo scripts/isolate.sh on
#   sudo bench/eval.sh [quick]          (quick: 1 rep each, ~8 min, to smoke-test)
#   sudo PARTS="C_light D_overhead" bench/eval.sh    (only some parts)
#   sudo scripts/isolate.sh off
#
# Parts (each a bench.sh run into eval-<ts>/<part>/):
#   A_main      heavy load (vm0: wakelat + 3 batch, vm1: 2 batch)  fair nice nvsched   10 reps
#   B_medium    vm0: wakelat + 1 batch, vm1: 1 batch               fair nice nvsched    5 reps
#   C_light     vm0: wakelat only,      vm1: 1 batch               fair nice nvsched    5 reps
#   D_overhead  heavy load, agent poll 50/200/500/2000 us          nvsched-pN           3 reps
#   E1_pinned   heavy, wakelat pinned: fair nice0 nvsched nvsched-k0                     5 reps
#               (does a fixed per-vCPU priority match nvsched? does the wake window help?)
#   E2_moving   heavy, wakelat free on vm0's 4 workload vCPUs, batch on all 4 of
#               them, guest nice -10 for wakelat in every config:
#               fair nice nice0 nvsched                                                 5 reps
#               (value of guest information when the important vCPU changes)
# (A-D form the original frozen set; E is opt-in: PARTS="E1_pinned E2_moving")
#   S_E2_moving  E2 rerun after the sticky fix: fair nice nice0 nvsched nvsched-s, 5 reps
#                (old policy and sticky side by side; PARTS="S_E2_moving")
#   S_E2_slow    as S_E2_moving but wakelat moves every 1000 ms (WL_ROTATE_MS=1000):
#                fair nice nvsched nvsched-s, 5 reps (PARTS="S_E2_slow")
#   D_nopoll     D_overhead with KVM halt polling off (kvm.halt_poll_ns=0 for the
#                part, restored afterwards, also on exit): nvsched-pN, 3 reps.
#                Does halt polling explain the host-vs-guest agent cost gap?
#                (PARTS="D_nopoll")
#   S_A_sticky   Part A's heavy load with nvsched and nvsched-s side by side, 3 reps:
#                does the sticky class cost anything when wakelat is pinned?
#                (PARTS="S_A_sticky")
#   H_cyclictest Part A's heavy load with cyclictest (SCHED_OTHER, 2 ms, vCPU 0) as the
#                latency task (WL=cyclictest): fair nice nvsched, 5 reps; wake latency
#                only (no missed/response columns) (PARTS="H_cyclictest")
#   F_sysbench   Part A's heavy load with `sysbench cpu` as the batch workload
#                (BATCH=sysbench): fair nice nvsched, 3 reps; robustness check
#                (PARTS="F_sysbench"; batch columns are sysbench events/s)
# Writes eval-<ts>/SUMMARY.md with every part's median table.
#
# Guest background jobs (apt, fwupd, sysstat, man-db, ...) are stopped in both
# VMs for the duration (runtime only: systemctl stop, restarted at the end).
# They are unpinned and would land on workload and housekeeping vCPUs.
# The host is kept from suspending for the duration (systemd-inhibit): a 4 s
# suspend during eval-20261116-225019 was followed by a disturbance that hit
# every config. Any suspend that still happens is reported in SUMMARY.md.
# Policy is frozen for these runs: don't change code while this runs.
set -u
if [[ -z ${NVSCHED_INHIBITED:-} ]] && command -v systemd-inhibit >/dev/null; then
    export NVSCHED_INHIBITED=1
    exec systemd-inhibit --what=sleep:idle:handle-lid-switch --who=nvsched-eval \
        --why="nvsched benchmark running" --mode=block "$0" "$@"
fi
PARTS=${PARTS:-"A_main B_medium C_light D_overhead"}
HERE=$(cd "$(dirname "$0")/.." && pwd)
EVAL="$HERE/bench/results/eval-$(date +%Y%m%d-%H%M%S)"
QUICK=${1:-}
mkdir -p "$EVAL"
[[ $(id -u) == 0 ]] && chown "${SUDO_USER:-root}" "$HERE/bench/results" "$EVAL"
reps() { [[ $QUICK == quick ]] && echo 1 || echo "$1"; }

[[ -d /run/nvsched-isolate ]] || echo "WARNING: isolation is off (run scripts/isolate.sh on first)"

U=${SUDO_USER:-$(id -un)}
g() { local vm=$1; shift
      if [[ $(id -u) == 0 ]]; then sudo -u "$U" "$HERE/scripts/vssh.sh" "$vm" "$@"
      else "$HERE/scripts/vssh.sh" "$vm" "$@"; fi; }
QUIET="apt-daily.timer apt-daily-upgrade.timer fwupd-refresh.timer man-db.timer motd-news.timer
       sysstat-collect.timer sysstat-summary.timer sysstat-rotate.timer logrotate.timer
       dpkg-db-backup.timer update-notifier-download.timer update-notifier-motd.timer
       fstrim.timer e2scrub_all.timer apt-daily.service apt-daily-upgrade.service
       unattended-upgrades.service fwupd.service fwupd-refresh.service man-db.service
       packagekit.service snapd.service"
quiet_guests() {        # quiet_guests stop|start
    local vm units
    for vm in vm0 vm1; do
        if [[ $1 == stop ]]; then
            # remember which units were active, so only those are restarted
            units=$(g $vm "systemctl is-active $(echo $QUIET) 2>/dev/null | paste -d' ' <(printf '%s\n' $(echo $QUIET)) - | awk '\$2==\"active\" {print \$1}' | tr '\n' ' '")
            echo "$units" > "$EVAL/.quiet-$vm"
            g $vm "sudo systemctl stop $(echo $QUIET) 2>/dev/null; true"
            echo "$vm: stopped background units (were active: ${units:-none})"
        else
            units=$(cat "$EVAL/.quiet-$vm" 2>/dev/null)
            [[ -n $units ]] && g $vm "sudo systemctl start $units 2>/dev/null; true"
            echo "$vm: restarted ${units:-nothing}"
        fi
    done
}
quiet_guests stop
trap 'quiet_guests start' EXIT
sleep 5          # let anything just stopped wind down

part() {        # part NAME REPS CONFIGS [ENV...]
    local name=$1 n=$2 cfgs=$3; shift 3
    echo; echo "########## $name: $cfgs x $n reps ($*)"
    env "$@" RES_DIR="$EVAL/$name" "$HERE/bench/bench.sh" 20 "$n" 3,7 "$cfgs" 2 2>&1 | tail -n 12
}

START=$(date +%s); START_ISO=$(date "+%Y-%m-%d %H:%M:%S")
want() { [[ " $PARTS " == *" $1 "* ]]; }
want A_main     && part A_main     "$(reps 10)" "fair nice nvsched"
want B_medium   && part B_medium   "$(reps 5)"  "fair nice nvsched"  B0=1 B1=1
want C_light    && part C_light    "$(reps 5)"  "fair nice nvsched"  B0=0 B1=1
want D_overhead && part D_overhead "$(reps 3)"  "nvsched-p50 nvsched-p200 nvsched-p500 nvsched-p2000"
want E1_pinned  && part E1_pinned  "$(reps 5)"  "fair nice0 nvsched nvsched-k0"
want E2_moving  && part E2_moving  "$(reps 5)"  "fair nice nice0 nvsched"  WL_MODE=free B0=4
want S_E2_moving && part S_E2_moving "$(reps 5)" "fair nice nice0 nvsched nvsched-s"  WL_MODE=free B0=4
want S_E2_slow  && part S_E2_slow  "$(reps 5)"  "fair nice nvsched nvsched-s"  WL_MODE=free B0=4 WL_ROTATE_MS=1000
want H_cyclictest && part H_cyclictest "$(reps 5)" "fair nice nvsched"  WL=cyclictest
want S_A_sticky && part S_A_sticky "$(reps 3)"  "nvsched nvsched-s"
if want D_nopoll; then
    HPF=/sys/module/kvm/parameters/halt_poll_ns
    HP_OLD=$(cat $HPF)
    trap 'echo "$HP_OLD" > $HPF; quiet_guests start' EXIT     # restore even if interrupted
    echo 0 > $HPF && echo "kvm halt_poll_ns: $HP_OLD -> $(cat $HPF) for D_nopoll"
    part D_nopoll "$(reps 3)" "nvsched-p50 nvsched-p200 nvsched-p500 nvsched-p2000"
    echo "$HP_OLD" > $HPF && echo "kvm halt_poll_ns restored: $(cat $HPF)"
    trap 'quiet_guests start' EXIT
fi
want F_sysbench && part F_sysbench "$(reps 3)"  "fair nice nvsched"  BATCH=sysbench
SUSPENDS=$(journalctl -k --since "$START_ISO" --no-pager -q 2>/dev/null | grep -c "PM: suspend entry")

{
    echo "# nvsched evaluation $(basename "$EVAL")"
    echo
    echo "$(date)  host $(uname -r); isolation $([[ -d /run/nvsched-isolate ]] && echo on || echo OFF);" \
         "duration $(( ($(date +%s) - START) / 60 )) min; parts: $PARTS. Medians over reps; us, Mops/s, %."
    echo
    if [[ $SUSPENDS == 0 ]]; then echo "Host suspends during the run: 0."
    else echo "**WARNING: the host suspended $SUSPENDS time(s) during the run; results after that are suspect.**"; fi
    for d in A_main B_medium C_light D_overhead E1_pinned E2_moving S_E2_moving S_E2_slow D_nopoll S_A_sticky H_cyclictest F_sysbench; do
        [[ -f $EVAL/$d/summary.txt ]] || continue
        echo; echo "## $d"; echo
        echo '```'
        grep -m1 "load:" "$EVAL/$d/summary.txt"
        sed -n '/== median/,/== results/p' "$EVAL/$d/summary.txt" | sed '$d'
        echo '```'
    done
} > "$EVAL/SUMMARY.md"
[[ $(id -u) == 0 ]] && chown -R "${SUDO_USER:-root}" "$EVAL"
echo; echo "== done: $EVAL/SUMMARY.md"
