# Results

These are the notable measurements from the evaluation (Nov 11 – Dec 10, 2026). Each section names its run ID. The per-run directories are not in the repo; every rep of every run is in `nvsched/bench/results/all_reps.csv`, keyed by run ID.

Every run, including development and superseded ones, is listed in [`nvsched/bench/results/INDEX.md`](nvsched/bench/results/INDEX.md), with its status. Medians are in `medians.csv` and the scaling points in `scale.csv`, in the same folder. To regenerate them from the run directories, use `python3 nvsched/bench/collect_results.py`.

The project was called `vsched` until 2026-12-11, so the run directories recorded the old names: `vsched` for `nvsched` and `vsched-s` for `nvsched-s`. The consolidated CSVs use the new names and keep the recorded one in `cfg_recorded`.

## Setup (all runs unless noted)
- **Host:** laptop, Intel i5-10210U (4 cores, 8 threads), Fedora 43, kernel 7.3.3. All CPUs are fixed at 800 MHz, and CPU isolation is on (`scripts/isolate.sh`).
- **Guests:** Ubuntu 26.04, kernel 7.0 (7.0.0-38 in November, -43 from Dec 8, -48 for cyclictest).
  - **vm0:** 5 vCPUs, the latency-sensitive VM. It runs the latency task (HIGH) plus batch work (LOW).
  - **vm1:** 3 vCPUs. It runs batch work (NORMAL).
  - Each VM has one housekeeping vCPU for the guest agent.
  - The 6 workload vCPUs share host CPUs 3 and 7, two hyperthreads of one physical core: a 3:1 overcommit. The housekeeping vCPUs are on host CPU 2.
- **Latency task:**
  - `wakelat`: a 2 ms period with ~200 µs of work per period.
  - Reported values: wake latency (how late it started), response latency (how late it finished) and missed deadlines (periods skipped, out of ~10k per run).
  - Percentiles exclude skipped periods, so missed deadlines is the primary metric.
- **Batch load:** `burn` (Mops/s), or sysbench (events/s) where noted.
  - **Heavy (A):** vm0 runs 3 batch processes, vm1 runs 2.
  - **Medium (B):** 1 each.
  - **Light (C):** vm0 runs none, vm1 runs 1.
- **Reps:** 20 s each with a 2 s warm-up excluded. Values are **medians over reps**.
- **Configurations:**
  - **fair:** default schedulers everywhere.
  - **nice:** all of vm0's vCPU threads at nice −10 on the host.
  - **nice0:** only vm0's vCPU 0 at nice −10.
  - **nvsched:** our schedulers, guest agent polling every 500 µs, host agent every 50 µs.
  - **nvsched-s:** nvsched plus the sticky option.
  - **nvsched-pN:** guest poll interval of N µs.
- **Agent cost columns:**
  - `agent%` is the guest agent's CPU use inside the guest.
  - `hk%` is the housekeeping vCPU thread's CPU use on the host.

## 1. Main result: heavy load (Part A)

The original run, `eval-20261116-225019`, used 10 reps.

| config | wake p50 | wake p99 | wake p99.9 | resp p99 | missed | vm0 / vm1 batch |
|---|---|---|---|---|---|---|
| fair | 154 µs | 4.47 ms | 9.13 ms | 4.72 ms | 2,210 | 142 / 89 |
| nice | 147 µs | 5.26 ms | 7.46 ms | 5.49 ms | 1,611 | 212 / 14 |
| **nvsched** | 205 µs | **0.97 ms** | **3.83 ms** | **1.60 ms** | **108** | 23 / 176 |

The rerun, `eval-20261209-003803`, used 10 reps on guest kernel -43.

| config | wake p50 | wake p99 | wake p99.9 | resp p99 | missed | vm0 / vm1 batch |
|---|---|---|---|---|---|---|
| fair | 154 µs | 4.42 ms | 9.35 ms | 4.67 ms | 2,218 | 143 / 90 |
| nice | 146 µs | 5.08 ms | 5.82 ms | 5.31 ms | 1,491 | 214 / 15 |
| **nvsched** | 202 µs | **0.90 ms** | 5.62 ms | **1.39 ms** | **91** | 27 / 199 |

- Both runs show 15–25× fewer missed deadlines and about 5× better p99.
- **p99.9:** the November run shows it better than both baselines, but the rerun ties it with nice.
- **Costs:**
  - a higher median wake latency (~200 vs ~150 µs);
  - vm0's LOW batch is squeezed;
  - total batch is −14% (November) and −3.5% (rerun) vs fair.

## 2. Load levels (Parts B and C)

Medium load (`eval-20261116-225019`, 5 reps):

| config | wake p99 | wake p99.9 | missed | vm0 / vm1 batch |
|---|---|---|---|---|
| fair | 2.27 ms | 5.42 ms | 250 | 111 / 108 |
| nice | 1.85 ms | 2.97 ms | 135 | 132 / 85 |
| **nvsched** | **1.31 ms** | **1.68 ms** | **25** | 89 / 121 |

Light load (rerun `eval-20261116-235925`, 5 reps):

| config | wake p99 | wake p99.9 | missed |
|---|---|---|---|
| fair | 2.87 ms | 3.55 ms | 806 |
| nice | 2.85 ms | 4.50 ms | 820 |
| nvsched | 2.78 ms | 3.13 ms | 610 |

At light load the three configurations are about even. Every configuration flips between a good mode (nvsched missed 0 in one rep) and a bad environmental mode on the shared core (~600–940 missed), so light-load numbers mostly measure that.

## 3. Other workloads

### sysbench as the batch load
`eval-20261208-232152`, Part A load, 3 reps, batch in events/s:

| config | wake p99 | wake p99.9 | missed | vm0 / vm1 batch |
|---|---|---|---|---|
| fair | 4.51 ms | 9.82 ms | 2,137 | 80 / 52 |
| nice | 5.37 ms | 8.33 ms | 1,496 | 121 / 8 |
| **nvsched** | **0.86 ms** | **1.49 ms** | **39** | 14 / 115 |

The ordering is the same as with `burn`. Total batch is −2% vs fair.

### cyclictest as the latency task
`eval-20261210-232939`, Part A load, 5 reps.
- cyclictest runs as SCHED_OTHER (`-p 0 --policy=other`), classified HIGH. It measures wake latency only.

| config | wake p50 | wake p99 | wake p99.9 | vm0 / vm1 batch |
|---|---|---|---|---|
| fair | 153 µs | 4.23 ms | 7.33 ms | 147 / 93 |
| nice | 149 µs | 3.49 ms | **5.30 ms** | 222 / 15 |
| nvsched | 249 µs | **1.35 ms** | 5.86 ms | 33 / 196 |

- **p99:** nvsched's worst rep (2.36 ms) beats the baselines' best.
- **p99.9:** nvsched is not better than nice.
- **Margin:** smaller than with `wakelat`, partly because two of the five reps were in the slow mode.

## 4. Does guest information beat a fixed per-vCPU priority? (Part E)

### Latency task pinned to vCPU 0 (E1)
`eval-20261117-003849`, 5 reps.

| config | wake p99 | wake p99.9 | missed | vm0 / vm1 batch |
|---|---|---|---|---|
| fair | 4.36 ms | 8.64 ms | 2,151 | 141 / 91 |
| nice0 | 1.78 ms | 4.37 ms | 125 | 142 / 87 |
| **nvsched** | **0.81 ms** | 4.85 ms | **37** | 35 / 181 |

- nice0, the right vCPU at a fixed priority, gets most of the benefit.
- nvsched still misses about 3× fewer deadlines and has about 2× better p99.
- nice0 keeps more total batch (229 vs 216).

### Latency task moving over vm0's 4 vCPUs every 100 ms (E2)
`eval-20261117-003849`, plus the sticky rerun `eval-20261117-013420`.

| config | wake p99 | resp p99 | missed |
|---|---|---|---|
| fair | 6.53 ms | 9.02 ms | 4,736 |
| nice | 5.62 ms | 6.23 ms | 3,245 |
| nice0 | 12.9 ms | 16.1 ms | 5,304 |
| nvsched | 74.8 ms | 88.0 ms | 8,775 |
| nvsched-s (rerun) | 0.58 ms | 27.6 ms | 5,122 (nice 3,133 in the same run) |

- **nvsched fails here.** A vCPU running LOW batch is LOW on the host and nearly starved, and the guest can't report the waiting latency task until that vCPU runs.
- **The sticky option** (`host_agent --sticky` + `guest_agent --tick-refresh`): the host uses the higher of the current class and the highest class in the last 20 ms. It fixes wake p99, but it still misses more deadlines than nice.

### Moving every 1 s
`eval-20261208-233358`, 5 reps.

| config | wake p99 | resp p99 | missed (min / median / max) |
|---|---|---|---|
| fair | 13.4 ms | 14.3 ms | 5,249 (median) |
| nice | 8.30 ms | 9.23 ms | 3,365 / 3,816 / 4,074 |
| nvsched | 80.5 ms | 92.8 ms | 8,511 / 8,713 / 8,842 |
| **nvsched-s** | **2.83 ms** | **3.12 ms** | **883 / 953 / 1,321** |

- At a realistic rate of change, sticky beats per-VM nice in every rep. That's 4× fewer missed deadlines.
- This run has no nice0.
- The proposed fix for the 100 ms case, a migrate boost, was not implemented.

### Sticky on the pinned test
`eval-20261209-003037`, 3 reps:
- nvsched missed 1,080, and nvsched-s missed 984;
- p99 3.87 vs 3.77 ms.

So sticky costs nothing measurable. All reps of this run were in the slow mode, so compare the two configurations only with each other.

## 5. Cost of the agents (Part D)

Poll-interval sweep at heavy load (`eval-20261116-235925`; repeated in `eval-20261208-235958`):

| guest poll interval | guest agent CPU (of its vCPU) | housekeeping vCPU (of a host CPU) |
|---|---|---|
| 50 µs | 21–24% | 41–42% |
| 200 µs | 15–16% | 30–34% |
| **500 µs (default)** | **~10%** | **23–25%** |
| 2,000 µs | 4–5% | 13–14% |

- **Latency in the sweep follows the environmental mode more than the poll interval.** A 2,000 µs poll, equal to the task's own period, can push the wake median to ~1.3 ms.
- **KVM halt polling** (`D_nopoll` in `eval-20261208-235958`, with `kvm.halt_poll_ns=0`):
  - the sweep shows no difference, because the shared housekeeping CPU 2 caps the 50 µs points;
  - a manual check with the housekeeping vCPU alone at a 50 µs poll gave **97%** of a host CPU with halt polling on and **50%** with it off.

## 6. Host-side scaling (no VMs)

`scale-20261210-232117`, `scripts/scale_check.sh`:
- `tools/slotchurn` stands in for the guest agents of many VMs and changes slot words at a set rate;
- fake vCPU threads are scheduled by the host scheduler;
- 10 s per point, isolation off.

| VMs × vCPUs (slots) | lag p50 / p99 (µs), host poll 50 µs | host_agent CPU | lag p50 / p99 (µs), host poll 500 µs | host_agent CPU |
|---|---|---|---|---|
| 1×4 (4) | 57 / 86 | 1.3% | 291 / 588 | 0.7% |
| 2×8 (16) | 48 / 102 | 1.4% | 295 / 595 | 0.8% |
| 4×16 (64) | 50 / 102 | 1.8% | 297 / 600 | 1.0% |
| 8×16 (128) | 50 / 103 | 2.8% | 298 / 601 | 1.3% |
| 16×16 (256) | 53 / 106 | 5.7% | 299 / 601 | 2.0% |

(The table shows 1,000 changes/s per slot; 100/s gives the same lag.)
- **Lag is flat from 4 to 256 slots.**
- **Host agent cost:** it grows faster than linearly but stays small, because each VM's poll scans all of its vCPUs.
- **The per-VM cost that dominates is on the guest side:** ~25% of a host CPU per VM for the housekeeping vCPU.

## 7. End-to-end check (M4)

A HIGH and a LOW vCPU from two VMs share one host CPU for 600 s, with the policy used for all the results above.
- **CPU share:** the HIGH vCPU got **95.9%** of the CPU and the LOW vCPU **1.97%**.
- **No watchdog ejection** of the scheduler.
- **Heartbeat fallbacks:** 1 for vm0 and 9 for vm1.

Logs are not in the repo.

## Caveats
- **Hardware:** one laptop, and the two contended CPUs are SMT siblings of one physical core. CPUs are fixed at 800 MHz, so absolute latencies are inflated.
- **Workloads and threat model:** synthetic latency workloads, deliberately heavy overcommit, and trusted guests that declare their own priority.
- **Slow mode:** an environmental slow mode, cause unknown, affects some reps and whole runs.
- **Kernel drift:** the guest kernel was updated between runs (7.0.0-38 → -43 → -48). Runs on different kernels are reported separately.
- **Where sticky ran:** the sticky option was added after E2. The headline results use the policy without it, and sticky was measured only on E2 (both rates) and on the pinned test.

