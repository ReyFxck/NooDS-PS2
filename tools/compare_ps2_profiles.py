#!/usr/bin/env python3
"""Compare NooDS-PS2 profile histories at matching guest frames and levels.

Example: python3 tools/compare_ps2_profiles.py old.txt new.txt
Compare equivalent runs (same ROM, inputs, emulator settings and build level).
No external packages are required.
"""
import argparse
import math
import re
import sys
from pathlib import Path

_FIELDS = re.compile(r"(\w+)=([^\s]+)")
METRICS = (
    "fps", "windowFps", "coreMs", "romIoMs", "gpu2dAMs", "gpu2dBMs",
    "gpu3dMs", "spuMs", "schedulerMs", "getFrameMs", "gsUploadMs",
    "presentMs", "arm9JitPct", "arm7JitPct",
    "arm9Instr", "arm7Instr", "gpu3d.polygonCalls",
    "arm9.shortBudgetReoffers", "arm7.shortBudgetReoffers",
    "arm9.quota", "arm7.quota", "arm9.compileMs", "arm7.compileMs",
    "arm9.codeCapacityResets", "arm7.codeCapacityResets",
    "arm9.reclaims", "arm7.reclaims", "arm9.largestFree", "arm7.largestFree",
    "hitch.coreMs", "hitch.jitMs", "hitch.arm9Quota", "hitch.arm7Quota",
) + tuple(
    f"{cpu}.{metric}"
    for cpu in ("arm9", "arm7")
    for metric in ("virginBytes", "reusedBytesTotal", "reclaimedBytes",
                   "windowRetires", "reclaimMs", "maxReclaimMs", "reclaimFailures",
                   "metadataCompactions", "coldEvictions")
) + tuple(
    f"gpu2d_{engine}.{metric}"
    for engine in ("a", "b")
    for metric in ("textMs", "objMs", "composeMs", "brightnessMs",
                   "objCacheRebuilds", "objCachePatches", "objPatchOps",
                   "rectWindowLines", "objMaskSkipLines", "objWindowCoverageLines",
                   "topOnlyBrightLines", "inactiveBlend",
                   "alpha5", "alphaPairHits", "uniformActionGroups", "uniformColorGroups")
)


def parse(path):
    """Return (level, frame) -> record; reject ambiguous or mixed sessions."""
    revision = None
    records = {}
    current = None
    for line in Path(path).read_text(encoding="utf-8").splitlines():
        fields = dict(_FIELDS.findall(line))
        if line.startswith("revision="):
            revision = fields["revision"]
            current = None
        elif line.startswith("profile="):
            key = int(fields["profile"]), int(fields["frame"])
            if key in records:
                raise ValueError(f"{path}: duplicate level/frame {key}")
            current = {"revision": revision, **fields}
            records[key] = current
        elif current is not None and line.startswith(("coreMs=", "arm9Instr=")):
            current.update(fields)
        elif current is not None and line.startswith(("ARM9 ", "ARM7 ")):
            if any(line.startswith(cpu + " " + prefix) for cpu in ("ARM9", "ARM7")
                   for prefix in ("attempts=", "cacheBytes=", "compileMs=", "codeArena ")):
                cpu = line.split()[0].lower()
                current.update({f"{cpu}.{k}": v for k, v in fields.items()})
        elif current is not None and line.startswith("shortBudget "):
            for cpu in ("ARM9", "ARM7"):
                if cpu in fields:
                    current[f"{cpu.lower()}.shortBudgetReoffers"] = fields[cpu]
        elif current is not None and line.startswith("GPU3D polygonCalls="):
            current.update({f"gpu3d.{k}": v for k, v in fields.items()})
        elif current is not None and line.startswith(("GPU2D_A ", "GPU2D_B ")):
            engine = line.split()[0].lower()
            current.update({f"{engine}.{k}": v for k, v in fields.items()})
        elif (current is not None and line.startswith(("hitch ", "hitchDetail "))
              and fields.get("scope") == "window" and fields.get("rank") == "1"):
            current.update({f"hitch.{k}": v for k, v in fields.items()})
    if not records:
        raise ValueError(f"{path}: no profile records")
    if len({v["revision"] for v in records.values()}) != 1:
        raise ValueError(f"{path}: contains multiple revisions")
    if len({level for level, _ in records}) != 1:
        raise ValueError(f"{path}: contains multiple profiler levels")
    return records


def number(record, key):
    try:
        value = float(record[key])
        return value if math.isfinite(value) else None
    except (KeyError, ValueError):
        return None


def delta(old, new, key):
    a, b = number(old, key), number(new, key)
    if a is None or b is None:
        return "n/a"
    if key.endswith("Pct"):
        return f"{a:.2f} -> {b:.2f} ({b-a:+.2f} pp)"
    change = f"{100*(b-a)/a:+.1f}%" if a else "zero baseline"
    return f"{a:.2f} -> {b:.2f} ({change})"


def compare(before, after):
    levels_before = {k[0] for k in before}
    levels_after = {k[0] for k in after}
    if levels_before != levels_after:
        raise ValueError("profiler levels differ; use level 1 vs 1 or level 2 vs 2")
    common = sorted(before.keys() & after.keys())
    if not common:
        raise ValueError("no common guest frame")
    a, b = before[common[0]], after[common[0]]
    print(f"Revision: {a['revision']} -> {b['revision']}")
    print(f"Profile level: {common[0][0]}; same-scene comparison required")
    unmatched = sorted(set(before) ^ set(after))
    if unmatched:
        print("Unmatched frames (excluded): " + ", ".join(str(f) for _, f in unmatched))
    for key in common:
        print(f"\nFrame {key[1]}")
        for metric in METRICS:
            if metric in before[key] or metric in after[key]:
                print(f"  {metric:24s} {delta(before[key], after[key], metric)}")
        # Matching guest frame numbers do not guarantee equal gameplay.
        # Flag large workload differences rather than presenting a speedup
        # as an apples-to-apples benchmark.
        different = []
        for metric in ("arm9Instr", "arm7Instr", "gpu3d.polygonCalls"):
            a, b = number(before[key], metric), number(after[key], metric)
            if a is not None and b is not None and max(a, b) > 0 and abs(a-b) > 0.2*max(a,b):
                different.append(metric)
        if different:
            print("  WARNING: workload differs (>20% of larger count): " + ", ".join(different))
    print("\nFPS refers to the DS core, not the outer PS2 emulator.")
    print("JIT changes are percentage points; sampled subsystem times are estimates.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before", help="baseline history or compact profile")
    parser.add_argument("after", help="candidate history or compact profile")
    args = parser.parse_args()
    try:
        compare(parse(args.before), parse(args.after))
    except (ValueError, OSError, KeyError) as error:
        parser.exit(2, f"error: {error}\n")


if __name__ == "__main__":
    main()
