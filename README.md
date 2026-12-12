# nvsched: priority-aware vCPU scheduling with sched_ext, without kernel changes

Under CPU overcommit, the host sees a VM only as vCPU threads. It can preempt a vCPU in the middle of a latency-critical task to run another vCPU's batch work.

nvsched passes each vCPU's current priority class from the guest to the host. It uses stock components:
- **Guest:** a `sched_ext` eBPF scheduler records the class (LOW / NORMAL / HIGH) of whatever each CPU is running. A guest agent copies the classes into a shared-memory region (`ivshmem`) every 500 µs.
- **Host:** a host agent copies the region into a host `sched_ext` scheduler every 50 µs. The scheduler runs in partial mode and orders only the vCPU threads, by their guest-reported class.

There are no kernel or QEMU changes. The guest runs stock Ubuntu 26.04 (kernel 7.0), and the host runs Fedora 43 (kernel 7.3).

The project was called `vsched` until 2026-12-11. The consolidated benchmark data in `nvsched/bench/results/` uses the new name, and keeps the recorded name in a `cfg_recorded` column.

## Results in brief
Full tables are in [RESULTS.md](RESULTS.md).
- **Heavy overcommit, latency task pinned:** 15–25× fewer missed deadlines and about 5× better p99 wake latency than default scheduling or nice −10 for the whole VM.
  - Reproduced with sysbench as the batch load, and with cyclictest as the latency task.
  - p99.9 is about tied with nice.
- **Costs:**
  - a higher median wake latency (~200 vs ~150 µs);
  - the low-priority batch inside the latency VM is squeezed;
  - one housekeeping vCPU per VM, which costs ~25% of a host CPU at the 500 µs poll.
- **Latency task that moves between vCPUs:**
  - every 100 ms, nvsched does worse than the baselines;
  - every 1 s, the optional sticky class beats per-VM nice by 4× on missed deadlines.
- **Host side scales:** host-side lag stays flat from 4 to 256 vCPU slots.

## Repository layout
| Path | Contents |
|---|---|
| `nvsched/bpf/` | The schedulers: `nvsched_guest.bpf.c` (guest, full mode), `nvsched_host.bpf.c` (host, partial mode), and their shared policy `prio_core.bpf.h` (class queues, vtime, 10 ms starvation guard) |
| `nvsched/src/` | `guest_agent` (classifies processes, copies classes into the region) and `host_agent` (copies the region into the host scheduler; heartbeat fallback) |
| `nvsched/include/` | The shared-memory region layout (`nvsched_shm.h`) and stats |
| `nvsched/tools/` | `slotdump`, `slotpoke` (inspect or drive the region), `fakevcpu`, `spin`, and `slotchurn` (host-side scaling test) |
| `nvsched/bench/` | Workloads (`wakelat.c`, `burn.c`), `bench.sh` (one benchmark run), `eval.sh` (the evaluation matrix), and `results/` (summaries of every run; raw logs omitted) |
| `nvsched/scripts/` | VM launch and stop, CPU isolation, milestone checks (`m1`–`m4`), the scaling check, and the header fetch |
| `nvsched/patches/` | Policy variants that were drafted but not applied (the migrate boost in `policy_v2.py`) |
| `RESULTS.md` | The notable results, with the run ID for each |
| `nvsched/bench/results/` | All benchmark data: `INDEX.md` (every run and its status), `all_reps.csv`, `medians.csv` and `scale.csv` |

## Building and running
Build, VM setup and milestone checks are covered in [nvsched/README.md](nvsched/README.md).

1. **Host packages:** `sudo dnf install clang bpftool libbpf-devel qemu-system-x86`.
2. **Host kernel:** it needs `CONFIG_SCHED_CLASS_EXT`. Avoid Fedora's 7.1.5: no sched_ext scheduler loads on it.
3. **Kernel headers:** `nvsched/scripts/fetch_scx_headers.sh` fetches the kernel's sched_ext headers into `third_party/`.
4. **Guest image:** download the Ubuntu 26.04 cloud image to `vm/ubuntu-26.04-base.img`.
5. **Start the VMs** with the evaluation's vCPU counts:
   ```
   VCPUS=5 nvsched/scripts/launch_vm.sh vm0
   VCPUS=3 nvsched/scripts/launch_vm.sh vm1
   ```
   cloud-init installs the guest build tools. The repo is mounted in each guest at `/mnt/506`.
6. **Build:**
   - on the host: `cd nvsched && make`;
   - in each guest: `cd /mnt/506/nvsched && make OUT=build-guest`.
7. **Evaluate** as root, with CPU isolation:
   ```
   sudo nvsched/scripts/isolate.sh on
   sudo PARTS="A_main" nvsched/bench/eval.sh     # or no PARTS for A–D; see the header of eval.sh
   sudo nvsched/scripts/isolate.sh off
   ```

The evaluation assumes a 4-core / 8-thread host. It uses host CPUs 3 and 7 for the workload vCPUs and CPU 2 for the housekeeping vCPUs. Adjust the arguments of `bench.sh` and `isolate.sh` for other machines.

**The guest VMs are for local testing only:** user `vs`, password `vsched`, passwordless sudo, with your SSH key installed.

## Related work
- **Google:** vcpu_boost (LPC 2023) and pvsched (LPC 2024; [github.com/pvsched](https://github.com/pvsched)).
- **IBM:** steal-time–driven guest backoff.
- **vSched** (EuroSys '25).

All three need kernel or hypervisor changes.

## Credits
The schedulers build on the kernel's `tools/sched_ext` helper headers (GPL-2.0), and the BPF programs are GPL-2.0. Much of the code was written with Claude (Anthropic) as an assistant. The design, experiments and analysis are the author's.
