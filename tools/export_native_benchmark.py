#!/usr/bin/env python3
"""Export only non-private native A/B metrics for versioned benchmark history."""
import argparse
import json
import re
from pathlib import Path

from pcsx2_native import compare_native, compare_workload, repeat_windows, GPU3D_FIELDS

FIELDS = ("end_frame", "fps", "coreMs", "coreExIoMs", "romIoMs",
          "arm9Instr", "arm7Instr", "gpu2dAMs", "gpu2dBMs", "gpu3dMs",
          "spuMs", "schedulerMs", "idleArm9Instr", "idleArm7Instr") + tuple(
              name for fields in GPU3D_FIELDS.values() for name in fields.values())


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


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--baseline", type=Path, required=True)
    p.add_argument("--candidate", type=Path, required=True)
    p.add_argument("--scenario", required=True)
    p.add_argument("--measure-from", type=int, default=0)
    p.add_argument("--out", type=Path, required=True)
    args = p.parse_args()
    value = export(json.loads(args.baseline.read_text()),
                   json.loads(args.candidate.read_text()), args.scenario, args.measure_from)
    with args.out.open("x") as output:
        json.dump(value, output, indent=2)
        output.write("\n")


if __name__ == "__main__":
    main()
