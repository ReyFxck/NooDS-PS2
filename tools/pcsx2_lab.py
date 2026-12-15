#!/usr/bin/env python3
"""Run three matching NooDS PS2 build variants in isolated PCSX2 sessions."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import statistics
import subprocess
import tempfile
import time

TEMPLATE = Path(__file__).with_name("pcsx2-lab") / "PCSX2.ini"
VARIANTS = {
    "release": ("noods-ps2-release.elf", 0),
    "level1": ("noods-ps2-profile-level1.elf", 1),
    "level2": ("noods-ps2-profile.elf", 2),
}
ASSETS = {"bios9.bin": 4096, "bios7.bin": 16384, "firmware.bin": 262144,
          "game.nds": None}
HEX32 = re.compile(r"[0-9a-fA-F]{8}")
REVISION = re.compile(r"[0-9a-fA-F]{7,64}")


def sha(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def scenario(frames, warmup, event_path):
    if not (60 <= warmup < frames <= 36000 and frames % 60 == warmup % 60 == 0):
        raise ValueError("frames and warmup must be multiples of 60, 60 <= warmup < frames <= 36000")
    events = []
    previous = 0
    if event_path:
        for line in event_path.read_text().splitlines():
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            f, keys, x, y = map(int, line.split())
            if not (previous < f <= frames and 0 <= keys <= 4095 and
                    ((x, y) == (-1, -1) or (0 <= x < 256 and 0 <= y < 192))):
                raise ValueError(f"Invalid event: {line}")
            previous = f
            events.append((f, keys, x, y))
    if len(events) > 256:
        raise ValueError("At most 256 input events")
    return f"NOODS_LAB_V1 {frames} {warmup} {len(events)}\n" + "".join(
        " ".join(map(str, event)) + "\n" for event in events)


def config_text(interpreter=False, strict_vu_timing=True):
    # Preserve the committed strict timing preset; opt in for historical builds.
    template = TEMPLATE.read_text()
    if interpreter:
        template = template.replace("EnableEE = true", "EnableEE = false")
    if not strict_vu_timing:
        template = template.replace("vu1Instant = false", "vu1Instant = true")
    return template


def parse_report(raw, level, frames, warmup):
    lines = raw.splitlines()
    if len(lines) != frames // 60 + 2:
        raise ValueError("incomplete or unexpected checkpoint count")
    magic, rev, got_level, got_frames, got_warmup, hz = lines[0].split()
    hz = int(hz)
    if (magic != "NOODS_LAB_V1" or not REVISION.fullmatch(rev) or
            (int(got_level), int(got_frames), int(got_warmup)) != (level, frames, warmup)
            or hz <= 0):
        raise ValueError("wrong laboratory header, revision, build level or scenario")
    if lines[-1] != f"DONE {frames}":
        raise ValueError("no valid completion marker")
    records = []
    for expected, line in zip(range(60, frames + 1, 60), lines[1:-1]):
        marker, f, n, ticks, maximum, worst, top, bottom, cycles, arm9, arm7, jit9, jit7, failure = line.split()
        f, n, ticks, maximum, worst, cycles, jit9, jit7, failure = map(
            int, (f, n, ticks, maximum, worst, cycles, jit9, jit7, failure))
        sample_count = 60 if expected > warmup else 0
        if (marker != "F" or f != expected or n != sample_count or
                not 0 <= maximum <= 0xffffffff or not maximum <= ticks <= maximum * n or
                (n == 0 and worst != 0) or (n > 0 and (not f - 60 < worst <= f or ticks == 0)) or
                not 0 <= cycles <= 0xffffffff or
                not all(HEX32.fullmatch(h) for h in (top, bottom, arm9, arm7)) or
                any(v not in (0, 1) for v in (jit9, jit7, failure))):
            raise ValueError(f"invalid checkpoint at frame {expected}")
        records.append(dict(frame=f, samples=n, ticks=ticks, max_ticks=maximum,
                            worst_frame=worst, top=top.upper(), bottom=bottom.upper(),
                            cycles=cycles, arm9=arm9.upper(), arm7=arm7.upper(),
                            jit9=jit9, jit7=jit7, gate_failure=failure))
    measured = frames - warmup
    return dict(revision=rev, level=level, clock_hz=hz, records=records,
                guest_core_ms=1000 * sum(r["ticks"] for r in records) / hz / measured,
                guest_worst_ms=1000 * max(r["max_ticks"] for r in records) / hz)


def signature(report):
    return [(r["frame"], r["top"], r["bottom"], r["cycles"], r["arm9"], r["arm7"])
            for r in report["records"]]


def compare(a, b):
    if not a or not b or any(r.get("error") for r in a + b):
        return {"status": "incomplete"}
    if any(r["clock_hz"] != a[0]["clock_hz"] for r in a + b):
        return {"status": "clock-mismatch"}
    if any(len({r["revision"] for r in group}) != 1 for group in (a, b)):
        return {"status": "revision-mismatch"}
    if any(r["gate_failure"] for report in a + b for r in report["records"]):
        return {"status": "jit-gate-failure"}
    reference = signature(a[0])
    for group, reports in (("baseline", a), ("candidate", b)):
        for report in reports:
            for wanted, actual in zip(reference, signature(report)):
                if wanted != actual:
                    return {"status": "checkpoint-mismatch", "group": group,
                            "frame": wanted[0], "baseline": wanted, "observed": actual}
    am = statistics.median(r["guest_core_ms"] for r in a)
    bm = statistics.median(r["guest_core_ms"] for r in b)
    return {"status": "checkpoints-match", "baseline_core_ms": am, "candidate_core_ms": bm,
            "baseline_range_ms": [min(r["guest_core_ms"] for r in a), max(r["guest_core_ms"] for r in a)],
            "candidate_range_ms": [min(r["guest_core_ms"] for r in b), max(r["guest_core_ms"] for r in b)],
            "core_time_change_pct": (bm / am - 1) * 100,
            "baseline_worst_ms": statistics.median(r["guest_worst_ms"] for r in a),
            "candidate_worst_ms": statistics.median(r["guest_worst_ms"] for r in b),
            "windows": [
                {"frame": record["frame"],
                 "baseline_ms_per_frame": statistics.median(
                     r["records"][i]["ticks"] * 1000 / r["clock_hz"] / 60 for r in a),
                 "candidate_ms_per_frame": statistics.median(
                     r["records"][i]["ticks"] * 1000 / r["clock_hz"] / 60 for r in b)}
                for i, record in enumerate(a[0]["records"]) if record["samples"]
            ]}


def stop(process):
    # Own process group only: never touch a user's normal PCSX2 session.
    try:
        os.killpg(process.pid, signal.SIGTERM)
    except ProcessLookupError:
        pass
    try:
        process.wait(timeout=5)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(process.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        process.wait()


def run_one(args, elf, level, cfg, ini, out):
    out.mkdir()
    result = {"elf_sha256": sha(elf), "level": level}
    with tempfile.TemporaryDirectory(prefix="noods-pcsx2-") as temp:
        root = Path(temp)
        data = root / "data"
        data.mkdir()
        # PCSX2 2.8.2 appends its application name to -datapath on Linux.
        data_root = data / "PCSX2"
        data_root.mkdir()
        (data_root / "bios").mkdir()
        (data_root / "inis").mkdir()
        (data_root / "inis" / "PCSX2.ini").write_text(ini)
        shutil.copyfile(args.ps2_bios, data_root / "bios" / "lab-bios.bin")
        guest = root / "guest"
        guest.mkdir()
        for leaf in ASSETS:
            shutil.copyfile(args.workload / leaf, guest / leaf)
        seed = args.workload / "game.sav"
        if seed.is_file():
            shutil.copyfile(seed, guest / "game.sav")
        boot = guest / elf.name
        shutil.copyfile(elf, boot)
        (guest / "noods-lab.cfg").write_text(cfg)
        report = guest / "noods-lab.tsv"
        command = [str(args.pcsx2), "-nogui", "-batch", "-nofullscreen",
                   "-datapath", str(data), "-logfile", str(out / "emulog.txt"),
                   "-gameargs", "host:game.nds host:game.sav --lab", "-elf", str(boot)]
        if not args.no_xvfb:
            command = ["xvfb-run", "-a", "--server-args=-screen 0 800x600x24"] + command
        started = time.monotonic()
        raw, process = "", None
        try:
            with (out / "stdout.txt").open("wb") as log:
                process = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT,
                                           cwd=guest, start_new_session=True)
                while True:
                    if report.is_file():
                        raw = report.read_text(errors="replace")
                        if raw.endswith(f"DONE {args.frames}\n"):
                            result.update(parse_report(raw, level, args.frames, args.warmup))
                            break
                    if process.poll() is not None:
                        raise RuntimeError(f"PCSX2 exited {process.returncode} without DONE")
                    if time.monotonic() - started >= args.timeout:
                        raise RuntimeError("timeout without DONE")
                    time.sleep(0.25)
        except (OSError, ValueError, RuntimeError) as exc:
            result["error"] = str(exc)
        finally:
            if process is not None:
                stop(process)
            result["host_wall_seconds"] = time.monotonic() - started
            if report.is_file():
                shutil.copyfile(report, out / "checkpoints.tsv")
            for leaf in ("noods-ps2-profile.txt", "noods-ps2-profile-history.txt"):
                if (guest / leaf).is_file():
                    shutil.copyfile(guest / leaf, out / leaf)
            actual_ini = data_root / "inis" / "PCSX2.ini"
            if actual_ini.is_file():
                shutil.copyfile(actual_ini, out / "pcsx2-effective.ini")
    (out / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for name in ("pcsx2", "ps2-bios", "workload", "baseline", "candidate", "out"):
        p.add_argument("--" + name, required=True, type=lambda s: Path(s).expanduser().resolve())
    p.add_argument("--events", type=Path)
    p.add_argument("--frames", type=int, default=600)
    p.add_argument("--warmup", type=int, default=120)
    p.add_argument("--repeat", type=int, default=3)
    p.add_argument("--timeout", type=float, default=900)
    p.add_argument("--variants", nargs="+", choices=VARIANTS, default=list(VARIANTS))
    p.add_argument("--no-xvfb", action="store_true", help="Use an existing display (e.g. virtual display)")
    vu = p.add_mutually_exclusive_group()
    vu.add_argument("--strict-vu-timing", dest="strict_vu_timing", action="store_true", default=True, help="Disable Instant VU1 (default)")
    vu.add_argument("--instant-vu1", dest="strict_vu_timing", action="store_false", help="Compatibility with historical ELFs that stall without Instant VU1")
    p.add_argument("--ee-interpreter", action="store_true", help="Separate correctness diagnostic; not comparable to dynarec")
    args = p.parse_args()
    try:
        cfg = scenario(args.frames, args.warmup, args.events)
        if not 1 <= args.repeat <= 20 or not 0 < args.timeout <= 86400:
            raise ValueError("invalid repeat or timeout")
        if not args.pcsx2.is_file() or not os.access(args.pcsx2, os.X_OK):
            raise ValueError("PCSX2 executable is missing or not executable")
        if not args.no_xvfb and not shutil.which("xvfb-run"):
            raise ValueError("xvfb-run is required for headless mode; use --no-xvfb only with a working display")
        if args.ps2_bios.stat().st_size != 4194304:
            raise ValueError("Expected a personal 4 MiB PS2 BIOS dump")
        for leaf, size in ASSETS.items():
            path = args.workload / leaf
            if not path.is_file() or not path.stat().st_size or (size and path.stat().st_size != size):
                raise ValueError(f"Missing or incorrectly sized workload asset: {leaf}")
        for variant in args.variants:
            for source in (args.baseline, args.candidate):
                if not (source / VARIANTS[variant][0]).is_file():
                    raise ValueError(f"Missing {VARIANTS[variant][0]} in {source}")
        args.out.mkdir(parents=True, exist_ok=False)
    except (ValueError, OSError) as exc:
        p.error(str(exc))
    ini = config_text(args.ee_interpreter, args.strict_vu_timing)
    (args.out / "scenario.cfg").write_text(cfg)
    (args.out / "PCSX2.ini").write_text(ini)
    inputs = {leaf: sha(args.workload / leaf) for leaf in ASSETS}
    inputs["game.sav"] = sha(args.workload / "game.sav") if (args.workload / "game.sav").is_file() else None
    inputs["PS2_BIOS"] = sha(args.ps2_bios)
    manifest = {"pcsx2_sha256": sha(args.pcsx2), "inputs_sha256": inputs,
                "config_sha256": sha(args.out / "PCSX2.ini"), "scenario_sha256": sha(args.out / "scenario.cfg"),
                "frames": args.frames, "warmup": args.warmup, "repeat": args.repeat,
                "ee_interpreter": args.ee_interpreter, "strict_vu_timing": args.strict_vu_timing, "variants": args.variants}
    (args.out / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    summary = {}
    for variant in dict.fromkeys(args.variants):
        filename, level = VARIANTS[variant]
        reports = {"baseline": [], "candidate": []}
        for i in range(args.repeat):
            order = ("baseline", "candidate") if i % 2 == 0 else ("candidate", "baseline")
            for group in order:
                print(f"{variant}: {group} {i + 1}/{args.repeat}", flush=True)
                r = run_one(args, getattr(args, group) / filename, level, cfg, ini,
                            args.out / f"{variant}-{group}-{i + 1}")
                reports[group].append(r)
                if r.get("error"):
                    print(r["error"], flush=True)
                    # Stop immediately on a broken boot/protocol rather than wait for 18 timeouts.
                    summary[variant] = compare(reports["baseline"], reports["candidate"])
                    (args.out / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
                    return 1
        summary[variant] = compare(reports["baseline"], reports["candidate"])
        print(json.dumps(summary[variant], indent=2), flush=True)
        (args.out / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    return 0 if all(r["status"] == "checkpoints-match" for r in summary.values()) else 1


if __name__ == "__main__":
    raise SystemExit(main())
