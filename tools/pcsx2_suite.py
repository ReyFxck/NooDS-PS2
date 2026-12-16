#!/usr/bin/env python3
"""Run a reproducible sequential native PCSX2 A/B regression battery."""
import argparse
import json
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

from make_ps2_3d_test_rom import build_rom
from make_ps2_test_rom import build_rom as build_2d_rom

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
    if args.no_xvfb:
        cmd.append("--no-xvfb")
    if name == PERSONAL[1]:
        cmd.extend(["--host-events", str(ROOT / "pcsx2-lab" / "scenarios" /
                                         "advwars-battle-menu.txt")])
    return cmd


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
    args = p.parse_args()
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
