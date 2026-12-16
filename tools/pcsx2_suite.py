#!/usr/bin/env python3
"""Run a reproducible sequential native PCSX2 A/B regression battery."""
import argparse
import json
import math
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

from export_native_benchmark import gate_report
from make_ps2_3d_test_rom import build_rom
from make_ps2_test_rom import build_rom as build_2d_rom, expected_ct16_hashes

ROOT = Path(__file__).resolve().parent
# Original homebrew fixtures. The personal cases require an explicit selection.
FIXTURES = {
    "2bpp-toon": dict(bits=2, mode=2),
    "4bpp-aa": dict(bits=4, aa=True),
    "8bpp-aa-decal": dict(bits=8, aa=True, mode=1),
    "perspective-z": dict(perspective=True),
    "perspective-w-aa": dict(perspective=True, w_buffer=True, aa=True),
    "text-window": dict(scenario="window"),
    "idle-arm9-halted": dict(scenario="halt9"),
    "idle-arm7-halted": dict(scenario="halt7"),
    "conditional-copy": dict(scenario="conditional-copy"),
}
PERSONAL = ("personal-no-input", "personal-battle-menu")
CASES = tuple(FIXTURES) + PERSONAL


def case_command(args, name, workload):
    frames, measure_from = (120, 0) if name in FIXTURES else (
        (1020, 360) if name == PERSONAL[1] else (1500, 360))
    cmd = [sys.executable, str(ROOT / "pcsx2_native.py"),
           "--pcsx2", str(args.pcsx2), "--ps2-bios", str(args.ps2_bios),
           "--workload", str(workload),
           "--baseline", str(args.baseline), "--candidate", str(args.candidate),
           "--out", str(args.out / name), "--frames", str(frames),
           "--measure-from", str(measure_from), "--timeout", str(args.timeout),
           "--repeat", str(args.repeat), "--variants", *args.variants,
           "--require-vu1", "--require-matching-checkpoints",
           "--require-equivalent-workload"]
    if name in FIXTURES and "scenario" in FIXTURES[name]:
        cmd.extend(["--expect-ct16", *expected_ct16_hashes(FIXTURES[name]["scenario"])])
    if args.no_xvfb:
        cmd.append("--no-xvfb")
    if name == PERSONAL[1]:
        cmd.extend(["--host-events", str(ROOT / "pcsx2-lab" / "scenarios" /
                                         "advwars-battle-menu.txt")])
    return cmd


def performance_gate(path, variants, repeats, limits):
    """Gate complete repeated A/B medians; missing evidence is a failure."""
    try:
        report = json.loads(path.read_text())
        results = {}
        for variant in dict.fromkeys(variants):
            value = report[variant]
            records = [value] if repeats == 1 else value["repeats"]
            if len(records) != repeats:
                raise ValueError("repeat coverage")
            first = records[0]
            expected_windows = first["workload"]["windows"]
            for index, record in enumerate(records):
                if record["comparison"]["status"] != "checkpoints-match" or \
                        record["workload"] != {"status": "equivalent-workload",
                                               "windows": expected_windows}:
                    raise ValueError("incomparable workload")
                if index and record["repeat_workload"] != {
                        "status": "equivalent-workload", "windows": expected_windows}:
                    raise ValueError("incomparable repeats")
                for run in (record["runs"]["baseline"], record["runs"]["candidate"]):
                    if run["status"] != "target-reached" or run["vu1_self_test"] != "passed" or \
                            run["profile_level"] != int(variant[-1]):
                        raise ValueError("unqualified build")
            merged = {"baseline": first["runs"]["baseline"],
                      "candidate": first["runs"]["candidate"],
                      "comparison": first["comparison"], "workload": first["workload"],
                      "matched_windows": value["matched_windows"]}
            if any(w["samples"] != repeats for w in merged["matched_windows"]):
                raise ValueError("incomplete timing repeat")
            results[variant] = gate_report(merged, limits)
        return {"status": "passed" if all(r["status"] == "passed" for r in results.values())
                else "failed", "variants": results}
    except (OSError, ValueError, KeyError, TypeError, IndexError):
        return {"status": "incomplete-evidence"}


def run_suite(args, runner=subprocess.run):
    args.out.mkdir(parents=True, exist_ok=False)
    summary = {}
    for name in dict.fromkeys(args.case):
        # Use private transient directories; never copy the BIOS or save
        # into results or into the repository.
        with tempfile.TemporaryDirectory(prefix="noods-suite-") as tmp:
            if name in FIXTURES:
                workload = Path(tmp)
                for leaf in ("bios9.bin", "bios7.bin", "firmware.bin"):
                    shutil.copyfile(args.workload / leaf, workload / leaf)
                options = FIXTURES[name]
                data = build_2d_rom(**options) if "scenario" in options else build_rom(**options)
                (workload / "game.nds").write_bytes(data)
            else:
                workload = args.workload
            print(f"=== {name} ===", flush=True)
            completed = runner(case_command(args, name, workload), check=False)
        summary[name] = {"status": "passed" if completed.returncode == 0 else "failed",
                         "exit_code": completed.returncode}
        limits = dict(getattr(args, "performance_limits", {}))
        # 2D/idle fixtures have no GPU3D work (zero denominator), so a
        # GPU3D limit applies only to the 3D and personal cases.
        if name in FIXTURES and "scenario" in FIXTURES[name]:
            limits.pop("gpu3dMs", None)
        if completed.returncode == 0 and limits:
            verdict = performance_gate(args.out / name / "summary.json",
                                       args.variants, args.repeat, limits)
            summary[name]["performance_gate"] = verdict
            if verdict["status"] != "passed":
                summary[name].update(status="failed", exit_code=1)
        (args.out / "suite-summary.json").write_text(
            json.dumps(summary, indent=2) + "\n")
    return int(any(result["exit_code"] != 0 for result in summary.values()))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for name in ("pcsx2", "ps2-bios", "workload", "baseline", "candidate", "out"):
        p.add_argument("--" + name, required=True,
                       type=lambda x: Path(x).expanduser().resolve())
    p.add_argument("--case", nargs="+", choices=CASES, default=list(FIXTURES))
    p.add_argument("--variants", nargs="+", choices=("level1", "level2"), default=["level2"])
    p.add_argument("--repeat", type=int, choices=range(1, 11), default=1)
    p.add_argument("--timeout", type=float, default=600)
    p.add_argument("--no-xvfb", action="store_true")
    for option, field in (("core", "coreMs"), ("gpu2d-a", "gpu2dAMs"),
                          ("gpu2d-b", "gpu2dBMs"), ("gpu3d", "gpu3dMs")):
        p.add_argument("--max-" + option + "-regression-pct", type=float, dest=field,
                       help="Maximum allowed increase in mean matched-window time (percent). "
                            "GPU3D applies to 3D and personal cases only.")
    args = p.parse_args()
    args.performance_limits = {k: getattr(args, k) for k in
                               ("coreMs", "gpu2dAMs", "gpu2dBMs", "gpu3dMs")
                               if getattr(args, k) is not None}
    if any(not math.isfinite(v) or v < 0 for v in args.performance_limits.values()):
        p.error("regression thresholds must be finite and nonnegative")
    if not 0 < args.timeout <= 86400:
        p.error("timeout must be positive and at most 86400 seconds")
    if PERSONAL[1] in args.case and not args.no_xvfb:
        p.error("battle menu requires isolated display wrapper and --no-xvfb")
    try:
        return run_suite(args)
    except OSError as exc:
        p.error(str(exc))


if __name__ == "__main__":
    raise SystemExit(main())
