#!/usr/bin/env python3
"""Extract a relocation-free DVP microprogram from its ELF32 object."""
import pathlib
import struct
import sys

def extract(data):
    if data[:6] != b"\x7fELF\x01\x01" or len(data) < 52:
        raise ValueError("expected a little-endian ELF32 DVP object")
    shoff = struct.unpack_from("<I", data, 32)[0]
    entsize, count, names = struct.unpack_from("<HHH", data, 46)
    if entsize < 40 or not count or names >= count or shoff + entsize * count > len(data):
        raise ValueError("invalid ELF section table")
    sections = [struct.unpack_from("<10I", data, shoff + i * entsize) for i in range(count)]
    def payload(section):
        offset, size = section[4:6]
        if offset + size > len(data):
            raise ValueError("truncated section")
        return data[offset:offset + size]
    strings = payload(sections[names])
    matches = []
    for i, section in enumerate(sections):
        end = strings.find(b"\0", section[0])
        if end < 0:
            raise ValueError("invalid section name")
        if strings[section[0]:end] == b".vutext":
            matches.append(i)
    if len(matches) != 1:
        raise ValueError("expected one .vutext section")
    idx = matches[0]
    if any(s[1] in (4, 9) and s[7] == idx and s[5] for s in sections):
        raise ValueError("microprogram contains unresolved relocations")
    code = payload(sections[idx])
    if not code or len(code) % 16 or len(code) > 16384:
        raise ValueError("invalid VU1 microprogram size")
    return code

if __name__ == "__main__":
    try:
        src, dst = map(pathlib.Path, sys.argv[1:])
        dst.write_bytes(extract(src.read_bytes()))
        print(f"Extracted {dst.stat().st_size} bytes of VU1 microcode")
    except (OSError, ValueError, struct.error) as exc:
        sys.exit(f"VU1 extraction failed: {exc}")
