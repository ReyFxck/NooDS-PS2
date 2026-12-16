#!/usr/bin/env python3
"""Compare defined function symbols in two unstripped PS2 ELFs.

This is a layout diagnostic, not a cache simulator or a performance gate.
The output contains only executable hashes and symbol metadata, no paths,
ROMs, BIOSes, or runtime logs.
"""
import argparse
import hashlib
import json
import re
import struct
import subprocess
from pathlib import Path

DEFAULT_MATCH = r"Gpu3D|Gpu2D|Core.*(?:runNdsFrame|tryIdlePairUntil)|Interpreter.*(?:runOpcode|execute)"
SYMBOL = re.compile(r"^\s*\d+:\s+([0-9a-fA-F]+)\s+(\d+)\s+FUNC\s+\S+\s+\S+\s+\d+\s+(\S+)\s*$")


def parse_symbols(output):
    """Return unambiguous, defined, nonempty function symbols."""
    symbols, ambiguous = {}, set()
    for line in output.splitlines():
        match = SYMBOL.match(line)
        if not match:
            continue
        address, size, name = match.groups()
        value = (int(address, 16), int(size))
        if not value[1]:
            continue
        if name in symbols and symbols[name] != value:
            ambiguous.add(name)
        symbols[name] = value
    for name in ambiguous:
        symbols.pop(name, None)
    return symbols, ambiguous


def read_elf(path):
    data = path.read_bytes()
    if len(data) < 52 or data[:6] != b"\x7fELF\x01\x01" or struct.unpack_from("<H", data, 18)[0] != 8:
        raise ValueError("expected an ELF32 little-endian MIPS executable")
    if struct.unpack_from("<H", data, 16)[0] != 2:
        raise ValueError("expected an executable ELF, not an object/shared library")
    result = subprocess.run(["readelf", "-Ws", str(path.resolve())],
                            check=True, text=True, capture_output=True)
    symbols, ambiguous = parse_symbols(result.stdout)
    if not symbols:
        raise ValueError("ELF lacks usable function symbols (unstripped build recommended)")
    return hashlib.sha256(data).hexdigest(), symbols, ambiguous


def compare(base, candidate, pattern, alignment):
    if alignment <= 0 or alignment & (alignment - 1):
        raise ValueError("alignment must be a positive power of two")
    regex = re.compile(pattern)
    a, b = base[1], candidate[1]
    excluded = base[2] | candidate[2]
    names = sorted(name for name in (a.keys() | b.keys()) - excluded if regex.search(name))
    if not names:
        raise ValueError("no matching, unambiguous function symbols")
    result = {"baseline_elf_sha256": base[0], "candidate_elf_sha256": candidate[0],
              "match": pattern, "alignment_bytes": alignment,
              "ambiguous_excluded": sorted(n for n in excluded if regex.search(n)),
              "symbols": []}
    for name in names:
        row = {"name": name}
        for label, symbols in (("baseline", a), ("candidate", b)):
            if name in symbols:
                address, size = symbols[name]
                row[label] = {"address": address, "size": size, "alignment_offset": address % alignment}
            else:
                row[label] = None
        if name in a and name in b:
            row["address_delta"] = b[name][0] - a[name][0]
            row["size_delta"] = b[name][1] - a[name][1]
        result["symbols"].append(row)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--match", default=DEFAULT_MATCH, help="regex matched against mangled function names")
    parser.add_argument("--alignment", type=int, default=64, help="address modulus (diagnostic only)")
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    try:
        result = compare(read_elf(args.baseline), read_elf(args.candidate), args.match, args.alignment)
    except (OSError, ValueError, re.error, subprocess.CalledProcessError) as exc:
        parser.error(str(exc))
    content = json.dumps(result, indent=2) + "\n"
    if args.out:
        with args.out.open("x") as f:
            f.write(content)
    else:
        print(content, end="")


if __name__ == "__main__":
    main()
