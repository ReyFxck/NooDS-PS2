#!/usr/bin/env python3
"""Export only non-private native A/B metrics for versioned benchmark history."""
import argparse
import json
import math
import statistics
import re
from pathlib import Path

from pcsx2_native import compare_native, compare_workload, repeat_windows, GPU3D_FIELDS, GPU2D_EXPORTED_FIELDS, JIT_EXPORTED_FIELDS

FIELDS = ("end_frame", "fps", "coreMs", "coreExIoMs", "romIoMs",
          "arm9Instr", "arm7Instr", "gpu2dAMs", "gpu2dBMs", "gpu3dMs",
          "spuMs", "schedulerMs", "idleArm9Instr", "idleArm7Instr",
          "getFrameMs", "gsUploadMs", "presentMs", "dynarecCoveragePct",
          "dynarecActiveGuest", "arm7JitCoveragePct", "arm7JitGuest",
          "arm7JitGuestPerExec") + tuple(
              name for fields in GPU3D_FIELDS.values() for name in fields.values()) + GPU2D_EXPORTED_FIELDS + JIT_EXPORTED_FIELDS


def sanitized(result):
    # Explicit allowlist: never export manifest, input paths/digests,
    # BIOS/ROM data, screenshots, boot traces, stdout or error strings.
    # ELF digest identifies the exact tested executable, not any BIOS or
    # ROM. Validate its shape before including it in a public report.
    elf_digest = result.get("elf_sha256")
    return {
        "elf_sha256": elf_digest if isinstance(elf_digest, str) and re.fullmatch(r"[0-9a-f]{64}", elf_digest) else None,
        "status": result["status"],
        "revision": result.get("revision"),
        "build_state": result.get("build_state"),
        "profile_level": result.get("profile_level"),
        "vu1_self_test": result.get("vu1_self_test"),
        "checkpoints": [
            {key: f[key] for key in ("frame", "top", "bottom", "cycles")}
            for f in result["frames"]],
        "windows": [{k: w[k] for k in FIELDS if k in w}
                    for w in result.get("windows", [])],
    }


def export(baseline, candidate, scenario, measure_from):
    if measure_from < 0 or measure_from % 60:
        raise ValueError("measure-from must be a nonnegative multiple of 60")
    # Use only the known parser outputs for timing comparison. Never
    # include raw paths/phases/errors from a failed run.
    comparison = compare_native(baseline, candidate)
    workload = compare_workload(baseline, candidate, measure_from)
    return {
        "scenario": scenario,
        "measure_from": measure_from,
        "scope": "PCSX2 guest observations; not physical PS2 timing",
        "baseline": sanitized(baseline),
        "candidate": sanitized(candidate),
        "comparison": {k: comparison[k] for k in ("status", "common_checkpoints", "first_frame")
                       if k in comparison},
        "workload": {k: workload[k] for k in ("status", "windows", "first_frame", "field")
                     if k in workload},
        "matched_windows": repeat_windows([(baseline, candidate)], measure_from),
    }



def gate_report(report, limits):
    """Optional fail-closed performance gate for an equivalent profiled A/B.
    Thresholds are chosen by the caller; PCSX2 is not physical PS2 timing.
    Timing averages weight each complete 60-frame window equally.
    """
    if report["comparison"]["status"] != "checkpoints-match" or \
            report["workload"]["status"] != "equivalent-workload":
        return {"status": "incomparable-workload", "metrics": {}}
    a, b = report["baseline"], report["candidate"]
    if any(run["vu1_self_test"] != "passed" for run in (a, b)):
        return {"status": "vu1-not-qualified", "metrics": {}}
    if a["profile_level"] not in (1, 2) or a["profile_level"] != b["profile_level"]:
        return {"status": "profile-mismatch", "metrics": {}}
    windows = report["matched_windows"]
    if len(windows) != report["workload"]["windows"] or not windows:
        return {"status": "incomplete-windows", "metrics": {}}
    results = {}
    passed = True
    for metric, max_regression in limits.items():
        if not math.isfinite(max_regression) or max_regression < 0:
            raise ValueError("regression limits must be finite and nonnegative")
        entries = [w["metrics"].get(metric) for w in windows]
        if any(e is None for e in entries):
            return {"status": "missing-metric", "field": metric, "metrics": {}}
        base = [e["baseline_median"] for e in entries]
        cand = [e["candidate_median"] for e in entries]
        if any(not isinstance(x, (int, float)) or not math.isfinite(x) or x < 0
               for x in base + cand):
            return {"status": "invalid-metric", "field": metric, "metrics": {}}
        old, new = statistics.mean(base), statistics.mean(cand)
        # Zero baseline means no work measured, not a valid relative gain.
        if old <= 0:
            return {"status": "zero-baseline", "field": metric, "metrics": {}}
        change = (new - old) * 100 / old
        ok = change <= max_regression
        passed &= ok
        # A mean can hide a slow individual scene. Report the largest
        # absolute and relative increases independently; they may occur
        # at different checkpoints. Zero-duration baselines have no
        # meaningful percentage, but still contribute to absolute deltas.
        def detail(index):
            x, y = base[index], cand[index]
            return {"end_frame": windows[index]["end_frame"], "baseline": x,
                    "candidate": y, "delta": y - x,
                    "change_pct": (y - x) * 100 / x if x else None}
        absolute = max(range(len(base)), key=lambda i: cand[i] - base[i])
        relative = max((i for i, x in enumerate(base) if x > 0),
                       key=lambda i: (cand[i] - base[i]) / base[i])
        results[metric] = {"baseline_mean": old, "candidate_mean": new,
                           "change_pct": change, "max_regression_pct": max_regression,
                           "passed": ok, "largest_window_delta": detail(absolute),
                           "largest_window_change_pct": detail(relative),
                           "zero_baseline_windows": sum(x == 0 for x in base)}
    return {"status": "passed" if passed else "regression", "metrics": results}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--baseline", type=Path, required=True)
    p.add_argument("--candidate", type=Path, required=True)
    p.add_argument("--scenario", required=True)
    p.add_argument("--measure-from", type=int, default=0)
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--max-core-regression-pct", type=float)
    p.add_argument("--max-gpu3d-regression-pct", type=float)
    p.add_argument("--max-gpu2d-a-regression-pct", type=float)
    p.add_argument("--max-gpu2d-b-regression-pct", type=float)
    args = p.parse_args()
    value = export(json.loads(args.baseline.read_text()),
                   json.loads(args.candidate.read_text()), args.scenario, args.measure_from)
    limits = {name: limit for name, limit in
              (("coreMs", args.max_core_regression_pct),
               ("gpu3dMs", args.max_gpu3d_regression_pct),
               ("gpu2dAMs", args.max_gpu2d_a_regression_pct),
               ("gpu2dBMs", args.max_gpu2d_b_regression_pct)) if limit is not None}
    if limits:
        try:
            value["gate"] = gate_report(value, limits)
        except ValueError as exc:
            p.error(str(exc))
    with args.out.open("x") as output:
        json.dump(value, output, indent=2)
        output.write("\n")
    return int(bool(limits and value["gate"]["status"] != "passed"))


if __name__ == "__main__":
    raise SystemExit(main())
