#!/usr/bin/env python3
"""Consolidate every benchmark run under bench/results/ into three files.

    python3 bench/collect_results.py        (from nvsched/)

Writes to bench/results/:
    all_reps.csv  one row per rep of every listed run, with the run's metadata
    medians.csv   the median per run / part / config (what SUMMARY.md reports)
    scale.csv     the host-side scaling points (scale-20261210-232117)
    INDEX.md      every listed run: what it was and its status

Only runs listed in NOTES are collected; any other run directory is reported
and skipped. The run directories themselves are not in the git repo.

Run directories are left as recorded. Runs from before 2026-12-11 call the
system "vsched"; the cfg column is renamed to nvsched* here, and the original
name is kept in cfg_recorded.
"""
import csv
import pathlib
import re
import statistics
import sys

RES = pathlib.Path(__file__).resolve().parent / "results"

# Curated notes: status and purpose of each run (keyed by directory, and by
# directory/part where parts differ). Status values:
#   headline    reported in RESULTS.md
#   superseded  replaced by a later run (reason given)
#   dev         development run, before the policy was frozen (see PROGRESS.md)
NOTES = {
    "20261111-155057": ("dev", "First dry run: fair only, without root"),
    "20261111-155224": ("dev", "Run 1: agent unpinned and starved; static hit by the keep_prev >= bug"),
    "20261111-155800": ("dev", "Run 2: agent on the HIGH vCPU copies mostly IDLE (p99 156 ms); led to the housekeeping vCPU"),
    "20261111-160604": ("dev", "Quick check: fair only, 10 s x 1 rep"),
    "20261111-160735": ("dev", "Run 3: first evidence it helps (housekeeping vCPU added, no isolation)"),
    "20261111-161944": ("dev", "Run 4: isolation on; p99 tied with fair, p99.9 worse"),
    "20261111-163247": ("dev", "Run 5: inflated by the 1 s classification artifact"),
    "20261111-164724": ("dev", "Run 6: max-wait sweep"),
    "20261116-214840": ("dev", "Disturbed: bench.sh edited while running"),
    "20261116-220016": ("dev", "Clean run after the review fixes; 2 s warm-up added"),
    "eval-20261116-222912": ("superseded", "Quick eval, 1 rep each (smoke test of eval.sh)"),
    "eval-20261116-225019/A_main": ("headline", "Part A, heavy load (November)"),
    "eval-20261116-225019/B_medium": ("headline", "Part B, medium load"),
    "eval-20261116-225019/C_light": ("superseded", "Part C; a host suspend overlapped, rerun in eval-20261116-235925"),
    "eval-20261116-225019/D_overhead": ("superseded", "Part D, first sweep; rerun in eval-20261116-235925"),
    "eval-20261116-235925/C_light": ("headline", "Part C, light load (rerun)"),
    "eval-20261116-235925/D_overhead": ("headline", "Part D, agent poll-interval sweep (rerun)"),
    "eval-20261117-003849/E1_pinned": ("headline", "E1: pinned task vs per-vCPU nice (nice0)"),
    "eval-20261117-003849/E2_moving": ("headline", "E2: task moving every 100 ms; nvsched fails"),
    "eval-20261117-013420": ("headline", "E2 rerun with the sticky option (100 ms)"),
    "eval-20261208-232152": ("headline", "Part A with sysbench as the batch load"),
    "eval-20261208-233358": ("headline", "E2 at a 1 s rotation; sticky passes"),
    "eval-20261208-235958/D_overhead": ("headline", "Part D again, halt polling on (control for D_nopoll)"),
    "eval-20261208-235958/D_nopoll": ("headline", "Part D with KVM halt polling off"),
    "eval-20261209-003037": ("headline", "Sticky vs frozen policy on Part A (all reps in the slow mode)"),
    "eval-20261209-003803": ("headline", "Part A rerun (December)"),
    "eval-20261210-232939": ("headline", "Part A with cyclictest as the latency task"),
    "scale-20261210-232117": ("headline", "Host-side scaling, 4 to 256 vCPU slots (no VMs)"),
}

METRICS = ["n", "missed", "wake_p50", "wake_p99", "wake_p999", "wake_max",
           "resp_p50", "resp_p99", "resp_p999", "resp_max",
           "batch_vm0", "batch_vm1", "agent_vm0_pct", "agent_vm1_pct",
           "hk_host_vm0_pct", "hk_host_vm1_pct"]
META = ["run", "part", "date", "status", "guest_kernel", "vcpus_vm0", "vcpus_vm1",
        "latency_task", "wl_mode", "rotate_ms", "load_vm0_batch", "load_vm1_batch",
        "batch_unit", "secs"]


def note(run, part):
    return NOTES.get(f"{run}/{part}") or NOTES.get(run)


def meta_from_summary(text, run, part):
    m = {"run": run, "part": part, "date": "-".join(re.findall(r"(\d{4})(\d{2})(\d{2})", run)[0])}
    if g := re.search(r"guest (\S+)", text):
        m["guest_kernel"] = g.group(1).replace("-generic", "")
    if g := re.search(r"vm0: (\d+) vCPUs, vm1: (\d+) vCPUs", text):
        m["vcpus_vm0"], m["vcpus_vm1"] = g.groups()
    if g := re.search(r"(\d+)s x \d+ reps", text):
        m["secs"] = g.group(1)
    if g := re.search(r"load: vm0 (\w+) \+ (\d+) batch, vm1 (\d+) batch", text):
        m["latency_task"], m["load_vm0_batch"], m["load_vm1_batch"] = g.groups()
    else:
        m["latency_task"] = "wakelat"
    m["wl_mode"] = "free" if "wakelat free" in text else "pinned"
    if m["wl_mode"] == "free":
        m["rotate_ms"] = "1000" if part == "S_E2_slow" else "100"
    m["batch_unit"] = "sysbench events/s" if "batch sysbench" in text else "burn Mops/s"
    return m


def new_name(cfg):
    return re.sub(r"^vsched", "nvsched", cfg)


def main():
    reps, medians, index, skipped = [], [], [], []
    for csvf in sorted(RES.glob("*/results.csv")) + sorted(RES.glob("*/*/results.csv")):
        d = csvf.parent
        run, part = (d.name, "") if d.parent == RES else (d.parent.name, d.name)
        if run.startswith("scale-"):
            continue
        if note(run, part) is None:
            skipped.append(f"{run}/{part}" if part else run)
            continue
        summary = (d / "summary.txt").read_text(errors="replace") if (d / "summary.txt").exists() else ""
        m = meta_from_summary(summary, run, part)
        status, what = note(run, part)
        m["status"] = status
        rows = list(csv.DictReader(csvf.open()))
        by_cfg = {}
        for r in rows:
            r["batch_vm0"] = r.pop("batch_vm0_Mops", "")
            r["batch_vm1"] = r.pop("batch_vm1_Mops", "")
            out = {**{k: m.get(k, "") for k in META}, "cfg": new_name(r["cfg"]),
                   "cfg_recorded": r["cfg"], "rep": r["rep"],
                   **{k: r.get(k, "") for k in METRICS}}
            reps.append(out)
            by_cfg.setdefault(out["cfg"], []).append(out)
        for cfg, rs in by_cfg.items():
            med = {**{k: m.get(k, "") for k in META}, "cfg": cfg, "reps": len(rs)}
            for k in METRICS:
                vals = [float(x[k]) for x in rs if x[k] not in ("", "nan")]
                med[k] = round(statistics.median(vals), 1) if vals else ""
            medians.append(med)
        cfgs = " ".join(by_cfg)
        nrep = max((len(v) for v in by_cfg.values()), default=0)
        index.append((run, part, m, status, what, cfgs, nrep))

    with (RES / "all_reps.csv").open("w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=META + ["cfg", "cfg_recorded", "rep"] + METRICS)
        w.writeheader()
        w.writerows(reps)
    with (RES / "medians.csv").open("w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=META + ["cfg", "reps"] + METRICS)
        w.writeheader()
        w.writerows(medians)

    scale = RES / "scale-20261210-232117" / "results.csv"
    if scale.exists():
        (RES / "scale.csv").write_text(scale.read_text())

    order = {"headline": 0, "superseded": 1, "dev": 2}
    lines = [
        "# Benchmark runs",
        "",
        "Generated by `bench/collect_results.py`; do not edit by hand. The per-run directories",
        "are not in the repo; their data is consolidated here:",
        "",
        "- `all_reps.csv`: every rep of every run below, with the run's setup in each row.",
        "- `medians.csv`: the median per run, part and configuration.",
        "- `scale.csv`: the host-side scaling points (one row per VM count, rate and poll interval).",
        "- Runs before 2026-12-11 recorded the system as `vsched`; both files rename it to",
        "  `nvsched` and keep the recorded name in `cfg_recorded`.",
        "- **headline** runs are the ones in `RESULTS.md`; **dev** runs predate the frozen policy",
        "  and are kept for the record.",
        "",
        "| status | run | part | what | configs | reps | guest kernel | vCPUs (vm0+vm1) |",
        "|---|---|---|---|---|---|---|---|",
    ]
    for run, part, m, status, what, cfgs, nrep in sorted(index, key=lambda x: (order.get(x[3], 9), x[0], x[1])):
        vc = f"{m['vcpus_vm0']}+{m['vcpus_vm1']}" if m.get("vcpus_vm0") else ""
        lines.append(f"| {status} | `{run}` | {part} | {what} | {cfgs} | {nrep} | "
                     f"{m.get('guest_kernel', '')} | {vc} |")
    st, what = NOTES["scale-20261210-232117"]
    lines.append(f"| {st} | `scale-20261210-232117` | | {what} | host_agent poll 50 / 500 µs | 1 per point | | |")
    (RES / "INDEX.md").write_text("\n".join(lines) + "\n")

    print(f"{len(reps)} reps, {len(medians)} medians, {len(index)} run parts -> {RES}")
    if skipped:
        print(f"skipped {len(skipped)} runs not in NOTES:", ", ".join(skipped), file=sys.stderr)


if __name__ == "__main__":
    main()
