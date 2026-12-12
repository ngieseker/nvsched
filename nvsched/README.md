# nvsched

The design and results are in `../README.md` and `../RESULTS.md`. Status: M0–M4.

## Prerequisites

Host (Fedora 43, kernel 7.3.3): `sudo dnf install -y clang bpftool libbpf-devel`
Kernel 7.1.5-101.fc43 does NOT work: its BTF lacks the `_impl` prototypes for 14
implicit-argument sched_ext kfuncs (e.g. `scx_bpf_create_dsq`), so no sched_ext
scheduler loads on it.

sched_ext headers live in `../third_party/linux-<major.minor>/tools/sched_ext`
(7.0 for the guest, 7.3 for the host). Fetch them with `scripts/fetch_scx_headers.sh`
(sparse clones of the tagged kernel releases). The Makefile picks the one matching
`uname -r`; override with `SCX_INC=`.

Guest: Ubuntu 26.04 cloud image (kernel 7.0, sched_ext enabled). cloud-init installs
clang/bpftool/libbpf-dev. The project root is mounted in the guest at `/mnt/506` (9p).

## Build

```
make                          # host: build/{host_agent,guest_agent,slotdump,slotpoke,fakevcpu,spin,wakelat,burn}
make build/slotchurn          # host-side scaling tool (scripts/scale_check.sh)
# in the guest:
cd /mnt/506/nvsched && make OUT=build-guest
```

## VM

```
scripts/launch_vm.sh vm0      # 2 vCPUs, region /dev/shm/nvsched-vm0, pid in ../vm/vm0.pid
scripts/vssh.sh vm0 [cmd]     # ssh (port 2222 + N)
scripts/stop_vm.sh vm0
```

## M0 check: guest → host through ivshmem

```
scripts/vssh.sh vm0 'cd /mnt/506/nvsched && sudo build-guest/slotpoke init 2 && sudo build-guest/slotpoke set 0 high'
build/slotdump -d /dev/shm/nvsched-vm0          # slot 0 shows HIGH; add -w 100 to watch
```

## M1 check: host scheduler, static classes

```
sudo scripts/m1_host_check.sh vm0 high     # all of the below in one go, log in ../vm/m1_check.log
sudo build/host_agent --vm vm0:$(cat ../vm/vm0.pid):high      # Ctrl-C restores SCHED_OTHER
sudo cat /sys/kernel/tracing/trace_pipe | grep nvsched           # enqueue/running for vCPU tids only
ps -eLo tid,cls,comm | grep KVM                                 # cls "#7" = SCHED_EXT
sudo kill -9 $(pgrep host_agent); cat /sys/kernel/sched_ext/state   # disabled; VM still runs
```

## M2 check: shared-memory channel

```
sudo scripts/m2_check.sh vm vm0        # real VM; log in ../vm/m2_check.log
sudo scripts/m2_check.sh local build   # rehearsal: fake vCPUs + local region file
```

`host_agent --vm NAME:PID[:CLASS[:SHM_PATH]]` maps `/dev/shm/nvsched-NAME` by default,
copies each slot into `vcpu_word[]` when its seq advances (backwards seqs are ignored),
and falls back to the default class when the heartbeat stops for `--stale-ms` (100).
`-v` logs state and class changes with CLOCK_MONOTONIC timestamps; `--static` gives
M1 behaviour. Drive it from the guest with `slotpoke init/set/heartbeat`.

## M3 check: guest scheduler + guest agent

```
VCPUS=4 scripts/launch_vm.sh vm0       # the check pins to guest CPU 2
scripts/m3_check.sh vm0 2              # no host root needed; log in ../vm/m3_check.log
```

In the guest: `sudo build-guest/guest_agent -v --high spin --low spinlow` loads
`nvsched_guest` (full mode), classifies processes by pid or comm (rescanned every
second; anything unlisted is NORMAL), and copies each CPU's published class into the
ivshmem region with a heartbeat. On the host, `build/slotdump -s SECS` samples the
slots every 1 ms and prints per-slot class occupancy.

Both schedulers share `bpf/prio_core.bpf.h` (class DSQs, vtime, dispatch order,
starvation guard, slices); they differ only in where a task's class comes from.

## M4 check: end-to-end policy

```
VCPUS=2 scripts/launch_vm.sh vm1
sudo scripts/m4_check.sh 600 7         # two VMs' vCPU 0 on host CPU 7; log in ../vm/m4_check.log
```

Result (2026-11-11): baseline 50/50; nvsched HIGH vs LOW 99.7/0.3; LOW takes the CPU
when HIGH idles; 600 s with no watchdog ejection. LOW runs only through the starvation
guard (one dispatch per 16 HIGH slices).

Without a VM: `sudo scripts/m1_selftest.sh build 1` runs two fake QEMU processes
(`fakevcpu`, threads named `CPU n/KVM`) as HIGH and LOW on one CPU and reports the
trace, the CPU split and the kill -9 fallback.

Note: after a `kill -9`, the threads keep policy 7 but run in the fair class (the kernel
falls back when the scheduler unloads). A clean exit sets them back to `SCHED_OTHER`.
