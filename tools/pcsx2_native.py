#!/usr/bin/env python3
"""Run ordinary NooDS-PS2 ELFs using the native profiler, without --lab."""
import argparse
import json
import math
import os
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import tempfile
import sys
import time

from pcsx2_lab import ASSETS, TEMPLATE, VARIANTS, config_text, sha, stop

NATIVE_VARIANTS = {**VARIANTS, "debug": ("noods-ps2-debug.elf", 0)}
HOST_KEYS = {"l", "k", "Return", "Up", "Down", "Left", "Right", "3"}
INPUT_HELPER = Path(__file__).with_name("pcsx2-lab") / "x11-pad.py"


def host_events(path, frames):
    """An external pad sequence keyed to native 60-frame log checkpoints."""
    events = []
    if path is None:
        return events
    for number, raw in enumerate(path.read_text().splitlines(), 1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        try:
            frame, key, hold = line.split()
            frame, hold = int(frame), float(hold)
            if (frame <= 0 or frame >= frames or frame % 60 or key not in HOST_KEYS
                    or not math.isfinite(hold) or not 0.05 <= hold <= 5
                    or (events and frame <= events[-1]["frame"])):
                raise ValueError()
        except ValueError as exc:
            raise ValueError(f"Invalid host event on line {number}") from exc
        events.append({"frame": frame, "key": key, "hold_seconds": hold})
    if len(events) > 256:
        raise ValueError("At most 256 host events")
    return events


FRAME_RE = re.compile(
    r"M5 stream CT16: frame=(\d+) top\(hash=([0-9A-Fa-f]{8}) white=\d+/49152\) "
    r"bottom\(hash=([0-9A-Fa-f]{8}) white=\d+/49152\) cycles=(\d+)")
FPS_RE = re.compile(r"interpreter benchmark: (\d+) frames in ([\d.]+) s = ([\d.]+) NDS fps")
REV_RE = re.compile(r"Source HEAD: ([0-9a-fA-F]+) \(([^)]+)\)")
LEVEL_RE = re.compile(r"Instrumentation: PROFILE level (\d+)")
SUMMARY_RE = re.compile(r"\[PS2\]\[SUMMARY\] ([^\r\n]+)")
NUMERIC_METRIC_RE = re.compile(r"(\w+)=(-?\d+(?:\.\d+)?)(?=\s|$)")

# Profile detail is emitted before the summary and belongs to the following
# checkpoint. Keep an allowlist rather than storing arbitrary log lines.
GPU3D_PROFILE_RE = re.compile(
    r"\[PS2\]\[PROF\] (gpu3d-detail|gpu3d-pixel|gpu3d-phase-detail|gpu3d-indexed-span|gpu3d-indexed-extended|gpu3d-indexed-eligibility): ([^\r\n]+)")
GPU3D_FIELDS = {
    "gpu3d-detail": {"polygonCalls": "gpu3dPolygonCalls", "sampledPixels": "gpu3dSampledPixels",
                     "linear": "gpu3dLinearPixels", "perspective": "gpu3dPerspectivePixels",
                     "depthFailBoth": "gpu3dDepthRejects"},
    "gpu3d-pixel": {"texture": "gpu3dTextureSamples", "fmt3": "gpu3dTexture4bpp",
                    "fmt4": "gpu3dTexture8bpp", "opaqueWrite": "gpu3dOpaqueWrites",
                    "alphaReject": "gpu3dAlphaRejects"},
    "gpu3d-phase-detail": {"clearAvgUs": "gpu3dClearAvgUs", "polygonAvgUs": "gpu3dPolygonAvgUs",
                            "finishAvgUs": "gpu3dFinishAvgUs"},
    "gpu3d-indexed-span": {"calls": "gpu3dIndexedSpanCalls", "pixels": "gpu3dIndexedSpanPixels"},
    "gpu3d-indexed-extended": {
        "calls": "gpu3dIndexedExtendedCalls", "pixels": "gpu3dIndexedExtendedPixels",
        "aa": "gpu3dIndexedAaCalls", "equal": "gpu3dIndexedEqualCalls",
        "backWrites": "gpu3dIndexedBackWrites", "decal": "gpu3dIndexedDecalCalls",
        "toon": "gpu3dIndexedToonCalls", "fmt2": "gpu3dIndexed2bppCalls",
        "fmt4": "gpu3dIndexed8bppCalls",
        "persp": "gpu3dIndexedPerspectiveCalls", "perspPixels": "gpu3dIndexedPerspectivePixels"},
    "gpu3d-indexed-eligibility": {
        "candidates": "gpu3dIndexedCandidates", "mapping": "gpu3dIndexedRejectMapping",
        "palette": "gpu3dIndexedRejectPalette", "mode": "gpu3dIndexedRejectMode",
        "color": "gpu3dIndexedRejectColor", "perspective": "gpu3dIndexedRejectPerspective",
        "depth": "gpu3dIndexedRejectDepth"},
}


# Level 2 reports per-phase cost and sampled activity for both 2D engines.
# Store only known fields and never the original profiler line. Estimated
# phase times scale the sampled average by its call count.
GPU2D_PROFILE_RE = re.compile(
    r"\[PS2\]\[PROF\] gpu2d([AB]) (count/avg-us/est-ms|text-detail|text-memory|obj-memory|compose-detail): ([^\r\n]+)")
GPU2D_PHASE_RE = re.compile(r"(\w+)=(\d+)/([\d.]+)/([\d.]+)(?=\s|$)")
GPU2D_PHASES = ("clear", "obj", "text", "affine", "extended", "large", "compose", "output", "bright")
GPU2D_FIELDS = {
    "text-detail": {"tiles": "TextTiles", "culled": "TextCulledTiles", "3d": "Text3dCalls", "windowed": "TextWindowedCalls"},
    "text-memory": {"pixels": "TextPixels", "transparent": "TextTransparent", "palette": "TextPaletteReads",
                    "writes": "TextWrites"},
    "obj-memory": {"texels": "ObjTexels", "objWinWrites": "ObjWindowWrites", "pixelWrites": "ObjPixelWrites"},
    "compose-detail": {"pixels": "ComposePixels", "3d": "Compose3dPixels", "alpha": "ComposeAlphaPixels",
                       "windowed": "ComposeWindowedCalls", "winReject": "ComposeWindowRejects"},
}
GPU2D_EXPORTED_FIELDS = tuple(
    "gpu2d" + engine + suffix for engine in ("A", "B") for suffix in
    tuple(phase.capitalize() + metric for phase in GPU2D_PHASES for metric in ("AvgUs", "EstMs"))
    + tuple(suffix for fields in GPU2D_FIELDS.values() for suffix in fields.values()))


JIT_PROFILE_RE = re.compile(r"\[PS2\]\[(JIT|ARM7JIT)\] active ([^\r\n]+)")
JIT_FIELDS = {"attempts": "Attempts", "exec": "Executions", "guest": "ActiveGuest",
              "chain": "Chains", "compileMiss": "CompileMisses",
              "budgetFallback": "BudgetFallbacks", "verifyFallback": "VerifyFallbacks",
              "stateFallback": "StateFallbacks", "compileCooldown": "CompileCooldowns",
              "codeInv": "CodeInvalidations"}
JIT_EXPORTED_FIELDS = tuple(prefix + suffix for prefix in ("arm9Jit", "arm7Jit")
                            for suffix in JIT_FIELDS.values())


def parse_native(log):
    frames = [{"frame": int(f), "top": top.upper(), "bottom": bottom.upper(),
               "cycles": int(cycles)} for f, top, bottom, cycles in FRAME_RE.findall(log)]
    fps = [{"frames": int(f), "guest_seconds": float(sec), "guest_fps": float(fps)}
           for f, sec, fps in FPS_RE.findall(log)]
    # Pair only an observed summary with its subsequent native checkpoint;
    # a missing/truncated summary must not shift all following windows.
    windows = []
    metrics = None
    detail = {}
    for match in re.finditer(SUMMARY_RE.pattern + "|" + FRAME_RE.pattern + "|" +
                             GPU3D_PROFILE_RE.pattern + "|" + GPU2D_PROFILE_RE.pattern + "|" +
                             JIT_PROFILE_RE.pattern, log):
        if match.group(1) is not None:
            metrics = {k: float(v) if "." in v else int(v)
                       for k, v in NUMERIC_METRIC_RE.findall(match.group(1))
                       if k not in ("hotPc", "hotOpcode")}
        elif match.group(6) is not None:
            fields = GPU3D_FIELDS[match.group(6)]
            for k, v in NUMERIC_METRIC_RE.findall(match.group(7)):
                if k in fields:
                    detail[fields[k]] = float(v) if "." in v else int(v)
        elif match.group(8) is not None:
            engine, category, payload = match.group(8, 9, 10)
            prefix = "gpu2d" + engine
            if category == "count/avg-us/est-ms":
                for phase, count, average, estimated in GPU2D_PHASE_RE.findall(payload):
                    if phase in GPU2D_PHASES and int(count):
                        detail[prefix + phase.capitalize() + "AvgUs"] = float(average)
                        detail[prefix + phase.capitalize() + "EstMs"] = float(estimated)
            else:
                fields = GPU2D_FIELDS[category]
                for k, v in NUMERIC_METRIC_RE.findall(payload):
                    if k in fields:
                        detail[prefix + fields[k]] = float(v) if "." in v else int(v)
        elif match.group(11) is not None:
            prefix = "arm9Jit" if match.group(11) == "JIT" else "arm7Jit"
            for k, v in NUMERIC_METRIC_RE.findall(match.group(12)):
                if k in JIT_FIELDS and "." not in v:
                    detail[prefix + JIT_FIELDS[k]] = int(v)
        else:
            if metrics is not None:
                windows.append({"end_frame": int(match.group(2)), **metrics, **detail})
            metrics = None
            detail = {}
    rev = REV_RE.search(log)
    level = LEVEL_RE.search(log)
    phases = ("M0 bootstrap started", "M1 data path is alive", "Constructing NooDS core",
              "M2: Core constructed", "M3: running first NDS frame",
              "M4: frame=", "M5 stream CT16:")
    return {"revision": rev.group(1) if rev else None,
            "build_state": rev.group(2) if rev else None,
            "profile_level": int(level.group(1)) if level else (0 if "Instrumentation: disabled" in log else None),
            "last_phase": next((p for p in reversed(phases) if p in log), None),
            "vu1_self_test": ("fallback" if re.search(r"\[VU1\].*continuing with exact EE geometry", log)
                              else "passed" if "[VU1] Self-test passed" in log else "not-observed"),
            "boot_trace": re.findall(r"\[PS2\]\[BOOT\] ([^\r\n]+)", log),
            "frames": frames, "fps": fps, "windows": windows,
            "errors": [line.split("[PS2]", 1)[1] for line in log.splitlines()
                       if "[PS2][ERROR]" in line or "[PS2][BLOCKED]" in line]}


def complete_checkpoints(frames, target):
    return [f["frame"] for f in frames if f["frame"] <= target] == list(range(60, target+1, 60))


def unexpected_ct16(frames, expected, start, target):
    if not expected:
        return None
    for frame in frames:
        if start <= frame["frame"] <= target and (frame["top"], frame["bottom"]) != tuple(expected):
            return frame
    return None


def run(args, source, variant, out):
    name, expected_level = NATIVE_VARIANTS[variant]
    elf = source / name
    out.mkdir()
    result = {"variant": variant, "elf_sha256": sha(elf), "host_inputs": [],
              "captures": []}
    pending = list(args.host_sequence)
    capture_pending = list(args.capture_checkpoints)
    with tempfile.TemporaryDirectory(prefix="noods-native-") as tmp:
        root = Path(tmp)
        data = root / "data"
        data_root = data / "PCSX2"  # verified on PCSX2 2.8.2 Linux
        guest = root / "guest"
        (data_root / "bios").mkdir(parents=True)
        (data_root / "inis").mkdir()
        guest.mkdir()
        ini = config_text(args.ee_interpreter, args.strict_vu_timing)
        (data_root / "inis" / "PCSX2.ini").write_text(ini)
        (out / "PCSX2.ini").write_text(ini)
        shutil.copyfile(args.ps2_bios, data_root / "bios" / "lab-bios.bin")
        for leaf in ASSETS:
            shutil.copyfile(args.workload / leaf, guest / leaf)
        if (args.workload / "game.sav").is_file():
            shutil.copyfile(args.workload / "game.sav", guest / "game.sav")
        boot = guest / name
        shutil.copyfile(elf, boot)
        log = out / "emulog.txt"
        cmd = [str(args.pcsx2), "-nogui", "-batch", "-nofullscreen"]
        env = os.environ.copy()
        if args.legacy_datapath:
            # PCSX2 2.0.2 has no -datapath; Linux honors XDG locations.
            env["XDG_CONFIG_HOME"] = str(data)
            env["XDG_DATA_HOME"] = str(data)
        else:
            cmd += ["-datapath", str(data)]
        cmd += ["-logfile", str(log), "-gameargs", "host:game.nds host:game.sav",
                "-elf", str(boot)]
        if not args.no_xvfb:
            cmd = ["xvfb-run", "-a", "--server-args=-screen 0 800x600x24"] + cmd
        process = None
        begin = time.monotonic()
        try:
            with (out / "stdout.txt").open("wb") as stdout:
                process = subprocess.Popen(cmd, cwd=guest, stdout=stdout, stderr=subprocess.STDOUT,
                                           start_new_session=True, env=env)
                while True:
                    info = parse_native(log.read_text(errors="replace")) if log.is_file() else parse_native("")
                    if info["errors"]:
                        result["status"] = "guest-error"
                        break
                    current = info["frames"][-1]["frame"] if info["frames"] else 0
                    if pending and current >= pending[0]["frame"]:
                        event = pending.pop(0)
                        if current != event["frame"]:
                            result.update(status="host-event-missed", missed_event=event)
                            break
                        # The window belongs to the isolated PCSX2 session, not the guest.
                        try:
                            subprocess.run([sys.executable, str(INPUT_HELPER), event["key"],
                                            str(event["hold_seconds"])],
                                           check=True, timeout=event["hold_seconds"] + 8,
                                           stdout=stdout, stderr=subprocess.STDOUT)
                        except (OSError, subprocess.SubprocessError) as exc:
                            result.update(status="host-input-error", error=str(exc))
                            break
                        result["host_inputs"].append({**event, "observed_checkpoint": current})
                        continue
                    while capture_pending and current >= capture_pending[0]:
                        requested = capture_pending.pop(0)
                        # Private optional image: never commit it with a scenario.
                        if current != requested:
                            result["captures"].append({"requested": requested, "status": "missed"})
                            continue
                        image = out / f"checkpoint-{requested}.png"
                        try:
                            subprocess.run(["import", "-window", "root", str(image)], check=True,
                                           timeout=3, stdout=stdout, stderr=subprocess.STDOUT)
                            result["captures"].append({"requested": requested, "status": "captured",
                                                       "file": image.name})
                        except (OSError, subprocess.SubprocessError):
                            result["captures"].append({"requested": requested, "status": "failed"})
                    if current >= args.frames:
                        result["status"] = "target-reached" if not pending else "host-event-missed"
                        break
                    if process.poll() is not None:
                        result["status"] = "process-exited"
                        result["exit_code"] = process.returncode
                        break
                    if time.monotonic() - begin >= args.timeout:
                        result["status"] = "timeout"
                        break
                    next_action = min([e["frame"] for e in pending[:1]]
                                      + capture_pending[:1] + [args.frames])
                    time.sleep(.025 if (pending or capture_pending) and next_action <= current+60 else .25)
        except OSError as exc:
            result.update(status="launch-error", error=str(exc))
        finally:
            if process is not None:
                stop(process)
            result["host_wall_seconds"] = time.monotonic() - begin
            result.update(parse_native(log.read_text(errors="replace") if log.is_file() else ""))
            if result["status"] == "target-reached" and not complete_checkpoints(result["frames"], args.frames):
                result["status"] = "incomplete-checkpoints"
            if result["status"] == "target-reached":
                mismatch = unexpected_ct16(result["frames"], args.expect_ct16, args.expect_from, args.frames)
                if mismatch is not None:
                    result.update(status="unexpected-ct16", unexpected_checkpoint=mismatch)
            if result["status"] == "target-reached":
                result["frames"] = [f for f in result["frames"] if f["frame"] <= args.frames]
                result["windows"] = [w for w in result["windows"] if w["end_frame"] <= args.frames]
            if result["status"] == "target-reached" and result["profile_level"] != expected_level:
                result["status"] = "wrong-variant"
            if result["status"] == "target-reached" and args.require_vu1 and result["vu1_self_test"] != "passed":
                result["status"] = "vu1-self-test-not-passed"
            for leaf in ("noods-ps2-profile.txt", "noods-ps2-profile-history.txt"):
                if (guest / leaf).is_file():
                    shutil.copyfile(guest / leaf, out / leaf)
    (out / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    return result


def compare_native(a, b):
    if a["status"] != "target-reached" or b["status"] != "target-reached":
        return {"status": "incomplete", "baseline_phase": a["last_phase"],
                "candidate_phase": b["last_phase"]}
    # Refuse matching prefixes with different checkpoint coverage.
    # Each native run below is clipped to its requested target; trailing
    # frames written while the host stops PCSX2 must not affect comparison.
    af, bf = a["frames"], b["frames"]
    if not af or not bf:
        return {"status": "no-common-checkpoints"}
    for x, y in zip(af, bf):
        if x != y:
            return {"status": "checkpoint-mismatch", "first_frame": min(x["frame"], y["frame"]),
                    "baseline": x, "candidate": y}
    if len(af) != len(bf):
        return {"status": "checkpoint-coverage-mismatch",
                "baseline_checkpoints": len(af), "candidate_checkpoints": len(bf)}
    # Direct mode deliberately does not freeze the NDS RTC or manipulate input.
    # Return raw native profiler observations, not a declared optimization gain.
    return {"status": "checkpoints-match", "common_checkpoints": len(af),
            "baseline_last_native_fps": a["fps"][-1] if a["fps"] else None,
            "candidate_last_native_fps": b["fps"][-1] if b["fps"] else None}


def compare_workload(a, b, measure_from=0):
    """Require identical CPU work for every intended profiled checkpoint."""
    comparison = compare_native(a, b)
    if comparison["status"] != "checkpoints-match":
        return comparison
    frames = [f["frame"] for f in a["frames"] if f["frame"] > measure_from]
    if not frames:
        return {"status": "no-measured-windows"}
    maps = []
    for run in (a, b):
        windows = [w for w in run.get("windows", []) if w["end_frame"] > measure_from]
        if [w["end_frame"] for w in windows] != frames:
            return {"status": "window-coverage-mismatch"}
        maps.append(windows)
    for x, y in zip(*maps):
        for key in ("arm9Instr", "arm7Instr"):
            if key not in x or key not in y:
                return {"status": "missing-instruction-count", "first_frame": x["end_frame"], "field": key}
            if x[key] != y[key]:
                return {"status": "instruction-count-mismatch", "first_frame": x["end_frame"], "field": key}
    return {"status": "equivalent-workload", "windows": len(frames)}


def repeat_windows(pairs, measure_from=0):
    """Median of raw native timing windows for fully checkpoint-matched pairs.

    This reports observations, not statistical confidence or hardware timing.
    A failed/mismatched repeat invalidates the aggregate rather than hiding it.
    Windows additionally require equivalent ARM9/ARM7 instruction counts.
    """
    if not pairs or any(compare_native(a, b)["status"] != "checkpoints-match"
                        or compare_native(pairs[0][0], a)["status"] != "checkpoints-match"
                        for a, b in pairs):
        return []
    fields = ("fps", "coreMs", "coreExIoMs", "gpu2dAMs", "gpu2dBMs",
              "gpu3dMs", "romIoMs", "spuMs", "schedulerMs")
    all_windows = [({w["end_frame"]: w for w in a.get("windows", [])},
                    {w["end_frame"]: w for w in b.get("windows", [])})
                   for a, b in pairs]
    common = set(all_windows[0][0])
    for a, b in all_windows:
        common.intersection_update(a, b)
    aggregated = []
    for frame in sorted(common):
        if frame <= measure_from:
            continue
        # Equal sampled images/cycles do not imply equal CPU work. Require
        # native instruction counts to match across both sides and repeats.
        # Release runs without these metrics remain raw observations.
        workload = ("arm9Instr", "arm7Instr")
        runs = [window[frame] for pair in all_windows for window in pair]
        if any(any(k not in w or w[k] != runs[0].get(k) for k in workload) for w in runs):
            continue
        metrics = {}
        for key in fields:
            if all(key in a[frame] and key in b[frame] for a, b in all_windows):
                base = [a[frame][key] for a, _ in all_windows]
                cand = [b[frame][key] for _, b in all_windows]
                metrics[key] = {"baseline_median": statistics.median(base),
                                "candidate_median": statistics.median(cand),
                                "baseline_range": [min(base), max(base)],
                                "candidate_range": [min(cand), max(cand)]}
        aggregated.append({"end_frame": frame, "samples": len(pairs), "metrics": metrics})
    return aggregated


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for name in ("pcsx2", "ps2-bios", "workload", "candidate", "out"):
        p.add_argument("--" + name, required=True, type=lambda x: Path(x).expanduser().resolve())
    p.add_argument("--baseline", type=lambda x: Path(x).expanduser().resolve())
    p.add_argument("--variants", nargs="+", choices=NATIVE_VARIANTS, default=list(VARIANTS))
    p.add_argument("--frames", type=int, default=600)
    p.add_argument("--timeout", type=float, default=180)
    p.add_argument("--expect-ct16", nargs=2, metavar=("TOP", "BOTTOM"),
                   help="Require static golden CT16 hashes at every checkpoint from --expect-from")
    p.add_argument("--expect-from", type=int, default=60,
                   help="First checkpoint for --expect-ct16 (default: 60)")
    p.add_argument("--measure-from", type=int, default=0,
                   help="Exclude windows ending at/before this checkpoint from timing aggregates")
    p.add_argument("--repeat", type=int, default=1,
                   help="Number of sequential repeats per variant; alternate A/B order")
    p.add_argument("--require-matching-checkpoints", action="store_true",
                   help="Fail an A/B pair on any sampled CT16 or cycle mismatch")
    p.add_argument("--require-equivalent-workload", action="store_true",
                   help="Require matching checkpoints and ARM9/ARM7 counts in every measured profile window")
    p.add_argument("--no-xvfb", action="store_true", help="Use an already running virtual display")
    p.add_argument("--host-events", type=Path, help="Optional checkpoint/key/hold-seconds file for isolated X11 pad input")
    p.add_argument("--capture-checkpoints", type=int, nargs="+", default=[],
                   help="Optional private X11 screenshots at listed checkpoints")
    vu = p.add_mutually_exclusive_group()
    vu.add_argument("--strict-vu-timing", dest="strict_vu_timing", action="store_true", default=True, help="Disable Instant VU1 (default)")
    vu.add_argument("--instant-vu1", dest="strict_vu_timing", action="store_false", help="Compatibility with historical ELFs")
    p.add_argument("--require-vu1", action="store_true", help="Require VU1 self-test success and no logged fallback")
    p.add_argument("--legacy-datapath", action="store_true", help="For older Linux PCSX2 without -datapath (e.g. 2.0.2)")
    p.add_argument("--ee-interpreter", action="store_true", help="CPU correctness diagnostic, not a performance baseline")
    args = p.parse_args()
    try:
        if not (60 <= args.frames <= 36000 and args.frames % 60 == 0 and 0 < args.timeout <= 86400):
            raise ValueError("frames must be a multiple of 60; timeout must be positive")
        if args.expect_ct16:
            if not 60 <= args.expect_from <= args.frames or args.expect_from % 60:
                raise ValueError("expect-from must be a checkpoint within frames")
            if any(not re.fullmatch(r"[0-9a-fA-F]{8}", h) for h in args.expect_ct16):
                raise ValueError("expect-ct16 requires exactly two eight-digit hex hashes")
            args.expect_ct16 = [h.upper() for h in args.expect_ct16]
        if not 0 <= args.measure_from < args.frames or args.measure_from % 60:
            raise ValueError("measure-from must be a multiple of 60 smaller than frames")
        if args.require_equivalent_workload and (not args.baseline or
                any(NATIVE_VARIANTS[v][1] == 0 for v in args.variants)):
            raise ValueError("equivalent workload requires a baseline and profile variants only")
        if not 1 <= args.repeat <= 10:
            raise ValueError("repeat must be between 1 and 10")
        if args.require_matching_checkpoints and not args.baseline:
            raise ValueError("--require-matching-checkpoints requires --baseline")
        args.host_sequence = host_events(args.host_events, args.frames)
        args.capture_checkpoints = sorted(set(args.capture_checkpoints))
        if any(not 60 <= f <= args.frames or f % 60 for f in args.capture_checkpoints):
            raise ValueError("Capture checkpoints must be multiples of 60 within run")
        if (args.host_sequence or args.capture_checkpoints) and (
                not args.no_xvfb or os.environ.get("NOODS_ISOLATED_DISPLAY") != "1"
                or not os.environ.get("DISPLAY")):
            raise ValueError("Host events/captures require the isolated virtual display wrapper and --no-xvfb")
        if not args.pcsx2.is_file() or not os.access(args.pcsx2, os.X_OK):
            raise ValueError("Missing PCSX2 executable")
        if not args.no_xvfb and not shutil.which("xvfb-run"):
            raise ValueError("Missing xvfb-run; use --no-xvfb with a working DISPLAY")
        if args.ps2_bios.stat().st_size != 4194304:
            raise ValueError("Missing personal 4 MiB PS2 BIOS dump")
        for leaf, size in ASSETS.items():
            f = args.workload / leaf
            if not f.is_file() or not f.stat().st_size or (size and f.stat().st_size != size):
                raise ValueError(f"Missing or wrong-sized input: {leaf}")
        sources = {"candidate": args.candidate}
        if args.baseline:
            sources = {"baseline": args.baseline, **sources}
        for source in sources.values():
            for variant in args.variants:
                if not (source / NATIVE_VARIANTS[variant][0]).is_file():
                    raise ValueError(f"Missing {NATIVE_VARIANTS[variant][0]} in {source}")
        args.out.mkdir(parents=True, exist_ok=False)
    except (OSError, ValueError) as exc:
        p.error(str(exc))
    manifest = {"pcsx2_sha256": sha(args.pcsx2), "frames": args.frames,
                "variants": args.variants, "repeat": args.repeat, "measure_from": args.measure_from,
                "expect_ct16": args.expect_ct16, "expect_from": args.expect_from,
                "require_matching_checkpoints": args.require_matching_checkpoints,
                "require_equivalent_workload": args.require_equivalent_workload,
                "ee_interpreter": args.ee_interpreter,
                "strict_vu_timing": args.strict_vu_timing, "require_vu1": args.require_vu1,
                "inputs_sha256": {f: sha(args.workload / f) for f in ASSETS},
                "ps2_bios_sha256": sha(args.ps2_bios),
                "save_sha256": sha(args.workload / "game.sav") if (args.workload / "game.sav").is_file() else None,
                "preset_sha256": sha(TEMPLATE), "host_events": args.host_sequence,
                "capture_checkpoints": args.capture_checkpoints}
    (args.out / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    summary = {}
    success = True
    for variant in dict.fromkeys(args.variants):
        records, pairs = [], []
        for index in range(args.repeat):
            results = {}
            groups = list(sources)
            if index % 2:
                groups.reverse()
            suffix = f"-r{index + 1}" if args.repeat > 1 else ""
            for group in groups:
                source = sources[group]
                print(f"Native {variant} ({group}, repeat {index + 1}/{args.repeat})", flush=True)
                results[group] = run(args, source, variant, args.out / f"{variant}-{group}{suffix}")
                print(f"{results[group]['status']}: {results[group]['last_phase']}", flush=True)
                success &= results[group]["status"] == "target-reached"
            record = {"runs": {k: {v: r[v] for v in ("status", "revision", "last_phase",
                                                      "profile_level", "vu1_self_test")}
                               for k, r in results.items()}}
            if args.baseline:
                pair = (results["baseline"], results["candidate"])
                pairs.append(pair)
                record["comparison"] = compare_native(*pair)
                if args.require_matching_checkpoints:
                    success &= record["comparison"]["status"] == "checkpoints-match"
                if args.require_equivalent_workload:
                    record["workload"] = compare_workload(*pair, args.measure_from)
                    success &= record["workload"]["status"] == "equivalent-workload"
                    if len(pairs) > 1:
                        record["repeat_workload"] = compare_workload(pairs[0][0], pair[0], args.measure_from)
                        success &= record["repeat_workload"]["status"] == "equivalent-workload"
            records.append(record)
            if args.repeat == 1:
                summary[variant] = {**records[0], "matched_windows": repeat_windows(pairs, args.measure_from)}
            else:
                summary[variant] = {"repeats": records,
                                    "matched_windows": repeat_windows(pairs, args.measure_from)}
            (args.out / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    return 0 if success else 1



if __name__ == "__main__":
    raise SystemExit(main())
