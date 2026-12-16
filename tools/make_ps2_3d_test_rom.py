#!/usr/bin/env python3
"""Original textured-quad NDS fixture for direct-boot renderer A/B tests."""
import argparse
from pathlib import Path
import struct

from make_ps2_test_rom import ArmProgram, crc16


def build_rom():
    p = ArmProgram()
    p.store(0x04000304, 0x820F, 2)  # LCD, 2D, 3D geometry/render
    # Fill texture bank A and palette E while mapped to LCDC.
    p.store(0x04000240, 0x80, 1)
    p.store(0x04000244, 0x80, 1)
    for row, pattern in enumerate((0x12345670, 0x76543210, 0x11112222, 0x33334444,
                                   0x55556666, 0x77778888, 0x9999AAAA, 0xBBBBCCCC)):
        p.store(0x06800000 + row * 4, pattern)
    for index in range(16):
        color = ((index * 3) & 31) | (((index * 7) & 31) << 5) | (((index * 11) & 31) << 10)
        p.store(0x06880000 + index * 2, color, 2)
    p.store(0x04000240, 0x83, 1)  # texture slot 0
    p.store(0x04000244, 0x83, 1)  # texture palette slot 0
    p.store(0x04000060, 1, 2)  # texture enabled, AA disabled
    p.store(0x04000350, 0x001F4210)
    p.store(0x04000354, 0x7FFF, 2)
    p.store(0x04000000, 0x00010108)  # main BG0 is 3D
    p.store(0x04001000, 0x00010000)  # sub normal backdrop
    p.store(0x05000400, 0x001F, 2)
    p.store(0x04000440, 0)  # projection
    p.store(0x04000454, 0)  # identity
    p.store(0x04000440, 1)  # position
    p.store(0x04000454, 0)
    p.store(0x04000580, 0xBFFF0000)  # full viewport
    p.store(0x040004A4, 0x011F00C0)  # opaque modulation, both faces
    p.store(0x040004A8, (3 << 26) | (1 << 29) | (3 << 16))  # 4bpp, index 0 transparent, repeat ST
    p.store(0x040004AC, 0)
    loop = len(p.words)
    p.store(0x04000500, 1)  # independent quads
    p.store(0x04000480, 0x7FFF)  # flat white lighting
    for x, y, s, t in ((-3072, -3072, -64, -64), (3072, -3072, 256, -64),
                       (3072, 3072, 256, 256), (-3072, 3072, -64, 256)):
        p.store(0x04000488, (s & 0xFFFF) | ((t & 0xFFFF) << 16))
        p.store(0x0400048C, (x & 0xFFFF) | ((y & 0xFFFF) << 16))
        p.store(0x0400048C, 0)
    p.store(0x04000504, 0)
    p.store(0x04000540, 0)  # swap, Z buffer
    # SWAP halts geometry until V-blank, repeatedly submitting the same
    # original scene rather than only rasterizing a single initial frame.
    p.emit(0xEA000000 | ((loop - len(p.words) - 2) & 0xFFFFFF))
    arm9 = p.finish()
    arm7 = struct.pack("<I", 0xEAFFFFFE)
    rom = bytearray(0x7000)
    rom[:12] = b"NOODS 3DTEST"
    rom[0x0C:0x10] = b"N3DT"
    rom[0x10:0x12] = b"00"
    for offset, code, address, entry in ((0x20, arm9, 0x02000000, 0x4000),
                                         (0x30, arm7, 0x03800000, 0x6000)):
        if entry + len(code) > len(rom) or (entry == 0x4000 and len(code) > 0x2000):
            raise ValueError("fixture exceeds ROM section")
        struct.pack_into("<4I", rom, offset, entry, address, address, len(code))
        rom[entry:entry + len(code)] = code
    struct.pack_into("<2I", rom, 0x80, len(rom), 0x200)
    struct.pack_into("<H", rom, 0x15E, crc16(rom[:0x15E]))
    return bytes(rom)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    args.output.write_bytes(build_rom())
