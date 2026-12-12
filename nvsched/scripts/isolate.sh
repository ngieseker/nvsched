#!/usr/bin/env bash
# Reserve host CPUs for the VMs' vCPUs, and pin the CPU frequency. Run as root.
#
#   sudo scripts/isolate.sh on  [ISO_CPUS] [FREQ_KHZ]   (defaults 2,3,6,7 = cores 2 and 3; 800000)
#   sudo scripts/isolate.sh off
#   scripts/isolate.sh status
#
# Why: in partial mode every ordinary (EEVDF) task outranks sched_ext tasks, so
# any desktop or system thread landing on a vCPU CPU delays our vCPUs (gotcha 1).
#
# "on":
#   - moves every running QEMU (vm/*.pid) into cgroup /sys/fs/cgroup/nvsched-iso,
#     which may use all CPUs
#   - restricts user.slice, system.slice and init.scope to the other CPUs
#   - moves the unbound-workqueue cpumask and IRQ affinities to the other CPUs
#   - turbo off, governor "performance", and every CPU pinned to FREQ_KHZ
#     (min = max). With turbo off this laptop's firmware still flips between
#     800 and 1600 MHz; pinning to the lower value keeps runs comparable.
# "off" undoes all of it from the saved state in /run/nvsched-isolate.
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
VMDIR="$HERE/../vm"
STATE=/run/nvsched-isolate
CG=/sys/fs/cgroup/nvsched-iso
NCPU=$(nproc --all)
ALL="0-$((NCPU - 1))"

expand() { python3 -c '
import sys
out = []
for part in sys.argv[1].split(","):
    a, _, b = part.partition("-")
    out += range(int(a), int(b or a) + 1)
print(" ".join(map(str, sorted(set(out)))))' "$1"; }
join() { tr ' ' ',' <<< "$*"; }

status() {
    echo "turbo: $([[ $(cat /sys/devices/system/cpu/intel_pstate/no_turbo 2>/dev/null) == 1 ]] && echo off || echo on)" \
         " governor: $(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor)" \
         " cpu3 min/max/cur MHz: $(( $(cat /sys/devices/system/cpu/cpu3/cpufreq/scaling_min_freq) / 1000 ))/$(( $(cat /sys/devices/system/cpu/cpu3/cpufreq/scaling_max_freq) / 1000 ))/$(( $(cat /sys/devices/system/cpu/cpu3/cpufreq/scaling_cur_freq) / 1000 ))"
    for u in user.slice system.slice init.scope; do echo "$u: $(systemctl show -p AllowedCPUs --value $u)"; done
    echo "workqueue cpumask: $(cat /sys/devices/virtual/workqueue/cpumask)"
    [[ -d $CG ]] && echo "nvsched-iso: cpus $(cat $CG/cpuset.cpus.effective), procs $(tr '\n' ' ' < $CG/cgroup.procs)"
    echo "non-kernel threads that last ran on the isolated CPUs (may predate isolation):"
    if [[ -f $STATE/iso ]]; then
        local iso; iso=$(cat $STATE/iso)
        ps -eLo psr=,comm= | awk -v l=",$(join $(expand $iso))," 'index(l, "," $1 ",")' |
            grep -vE "ksoftirqd|migration|cpuhp|kworker|rcu|idle_inject|watchdog|KVM|kvm" | sort | uniq -c | head
    fi
}

case ${1:-status} in
on)
    [[ $(id -u) == 0 ]] || { echo "run as root"; exit 1; }
    [[ -d $STATE ]] && { echo "already on (state in $STATE); run 'off' first"; exit 1; }
    ISO=${2:-2,3,6,7}
    FREQ=${3:-800000}
    ISO_L=$(expand "$ISO")
    HOUSE_L=$(for c in $(seq 0 $((NCPU - 1))); do grep -qw $c <<< "$ISO_L" || echo $c; done | tr '\n' ' ')
    HOUSE=$(join $HOUSE_L)
    HMASK=$(python3 -c "print('%x' % sum(1 << int(c) for c in '$HOUSE_L'.split()))")
    mkdir -p $STATE
    echo "$ISO" > $STATE/iso

    # 1. QEMU into its own cgroup (before restricting the slices it lives in now).
    mkdir -p $CG
    { echo "$ALL" > $CG/cpuset.cpus; } 2>/dev/null ||      # fails until cpuset is enabled
        { echo "+cpuset" > /sys/fs/cgroup/cgroup.subtree_control; echo "$ALL" > $CG/cpuset.cpus; }
    for f in "$VMDIR"/*.pid; do
        pid=$(cat "$f"); kill -0 $pid 2>/dev/null || continue
        echo "$pid $(sed -n 's/^0:://p' /proc/$pid/cgroup)" >> $STATE/qemu
        echo $pid > $CG/cgroup.procs
    done

    # 2. Everything else to the housekeeping CPUs.
    for u in user.slice system.slice init.scope; do
        echo "$u $(systemctl show -p AllowedCPUs --value $u)" >> $STATE/slices
        systemctl set-property --runtime $u AllowedCPUs=$HOUSE
    done
    cat /sys/devices/virtual/workqueue/cpumask > $STATE/wq
    echo $HMASK > /sys/devices/virtual/workqueue/cpumask
    for d in /proc/irq/[0-9]*; do
        [[ -w $d/smp_affinity_list ]] || continue
        echo "${d##*/} $(cat $d/smp_affinity_list)" >> $STATE/irqs
        echo $HOUSE > $d/smp_affinity_list 2>/dev/null
    done

    # 3. Fixed frequency. Save the min/max limits BEFORE turning turbo off:
    #    intel_pstate lowers scaling_max_freq when no_turbo=1, and restoring that
    #    lowered value would leave the CPU capped after "off".
    cat /sys/devices/system/cpu/intel_pstate/no_turbo > $STATE/turbo 2>/dev/null
    cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor > $STATE/gov
    for d in /sys/devices/system/cpu/cpu[0-9]*/cpufreq; do
        echo "$d $(cat $d/scaling_min_freq) $(cat $d/scaling_max_freq)" >> $STATE/freq
    done
    echo 1 > /sys/devices/system/cpu/intel_pstate/no_turbo 2>/dev/null
    for g in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do echo performance > $g; done
    for d in /sys/devices/system/cpu/cpu[0-9]*/cpufreq; do
        echo $FREQ > $d/scaling_min_freq 2>/dev/null     # lower min first if needed
        echo $FREQ > $d/scaling_max_freq
        echo $FREQ > $d/scaling_min_freq
    done

    echo "isolated CPUs $ISO for QEMU; everything else on $HOUSE; turbo off, governor performance, $((FREQ / 1000)) MHz fixed"
    status
    ;;
off)
    [[ $(id -u) == 0 ]] || { echo "run as root"; exit 1; }
    [[ -d $STATE ]] || { echo "not on"; exit 0; }
    while read -r u v; do systemctl set-property --runtime $u AllowedCPUs=$v; done < $STATE/slices
    cat $STATE/wq > /sys/devices/virtual/workqueue/cpumask
    while read -r irq v; do echo $v > /proc/irq/$irq/smp_affinity_list 2>/dev/null; done < $STATE/irqs
    while read -r pid path; do
        kill -0 $pid 2>/dev/null && echo $pid > /sys/fs/cgroup$path/cgroup.procs 2>/dev/null
    done < $STATE/qemu
    rmdir $CG 2>/dev/null
    # Turbo back on first, so the original (turbo) max frequency can be restored.
    [[ -f $STATE/turbo ]] && cat $STATE/turbo > /sys/devices/system/cpu/intel_pstate/no_turbo
    if [[ -f $STATE/freq ]]; then
        while read -r d mn mx; do
            echo $mx > $d/scaling_max_freq 2>/dev/null; echo $mn > $d/scaling_min_freq 2>/dev/null
        done < $STATE/freq
    fi
    for g in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do cat $STATE/gov > $g; done
    rm -rf $STATE
    echo "isolation off"
    status
    ;;
status) status ;;
*) echo "usage: $0 on [ISO_CPUS] | off | status"; exit 2 ;;
esac
