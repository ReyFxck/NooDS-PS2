#!/usr/bin/env python3
"""Generate an original, direct-boot NDS 2D smoke fixture (no commercial ROM data).

The ARM9 program configures both text engines with four 4bpp tile patterns,
two overlapping backgrounds, flip bits and fixed alpha. ARM7 runs an idle
branch. No BIOS, Nintendo logo, firmware, SDK assets, or game data are
embedded; intended only for emulator direct-boot tests, not cartridge boot.
"""
import argparse
import json
from pathlib import Path
import struct


def crc16(data):
    value = 0xFFFF
    for byte in data:
        value ^= byte
        for _ in range(8):
            value = (value >> 1) ^ (0xA001 if value & 1 else 0)
    return value


class ArmProgram:
    def __init__(self):
        self.words, self.literals = [], []

    def emit(self, word):
        self.words.append(word)

    def constant(self, reg, value):
        self.literals.append((len(self.words), reg, value))
        self.emit(0)

    def store(self, address, value, width=4):
        self.constant(0, address)
        self.constant(1, value)
        # STR / STRH / STRB r1,[r0]
        self.emit({4: 0xE5801000, 2: 0xE1C010B0, 1: 0xE5C01000}[width])

    def fill_map(self, address, first, second):
        # Four entries repeat at a time, so foreground sparse/opaque rows
        # alternate instead of all reaching the same cache lookup.
        self.constant(0, address)
        self.constant(1, first)
        self.constant(3, second)
        self.constant(2, 256)
        loop = len(self.words)
        self.emit(0xE4801004)  # STR r1,[r0],#4
        self.emit(0xE4803004)  # STR r3,[r0],#4
        self.emit(0xE2522001)  # SUBS r2,r2,#1
        self.emit(0x1A000000 | ((loop - len(self.words) - 2) & 0xFFFFFF))

    def disable_oam(self, address):
        self.constant(0, address)
        self.constant(1, 0x0200)
        self.constant(2, 128)
        loop = len(self.words)
        self.emit(0xE4801008)  # STR r1,[r0],#8: disable attr0, clear attr1
        self.emit(0xE2522001)  # SUBS r2,r2,#1
        self.emit(0x1A000000 | ((loop - len(self.words) - 2) & 0xFFFFFF))

    def wait_capture(self):
        # Poll DISPCAPCNT's busy bit until the full-frame capture completes.
        self.constant(0, 0x04000064)
        loop = len(self.words)
        self.emit(0xE5901000)  # LDR r1,[r0]
        self.emit(0xE3110102)  # TST r1,#0x80000000
        self.emit(0x1A000000 | ((loop - len(self.words) - 2) & 0xFFFFFF))

    def conditional_copy_workload(self, inject_fault=False):
        # Original bounded workload. Each copy executes conditional,
        # single-register LDMIA/STMIA with writeback, followed by a
        # deliberately false condition at the end. Validate every word
        # and the final writeback addresses before repeating.
        # Engine A stays dark until the first full verification succeeds.
        self.store(0x0400006C, 0x8010, 2)
        self.emit(0xE3A0A000)   # MOV r10,#0 (no successful copy yet)
        self.constant(6, 0x02200000)
        self.constant(7, 0x02201000)
        self.constant(8, 0x02200100)
        self.constant(9, 0x02201100)
        self.emit(0xE1A00006)   # MOV r0,r6
        self.emit(0xE3A02040)   # MOV r2,#64
        self.constant(3, 0xA5A50000)
        initialize = len(self.words)
        self.emit(0xE4803004)   # STR r3,[r0],#4
        self.emit(0xE2833001)   # ADD r3,r3,#1
        self.emit(0xE2522001)   # SUBS r2,r2,#1
        self.emit(0x1A000000 | ((initialize - len(self.words) - 2) & 0xFFFFFF))
        repeat = len(self.words)
        self.emit(0xE1A00006)   # MOV r0,r6
        self.emit(0xE1A01007)   # MOV r1,r7
        self.emit(0xE3A02040)   # MOV r2,#64
        copy = len(self.words)
        self.emit(0xE3520000)   # CMP r2,#0
        self.emit(0x18B00010)   # LDMNEIA r0!,{r4}
        # Fault fixture writes r5 instead of the loaded r4, so its
        # own verification must detect the deliberate incorrect data.
        self.emit(0x18A10020 if inject_fault else 0x18A10010)
        self.emit(0xE2522001)   # SUBS r2,r2,#1
        self.emit(0x1A000000 | ((copy - len(self.words) - 2) & 0xFFFFFF))
        self.emit(0x18B00010)   # false condition: no read/writeback
        self.emit(0x18A10010)   # false condition: no write/writeback
        fail_branches = []
        self.emit(0xE1500008)   # CMP r0,r8
        fail_branches.append(len(self.words)); self.emit(0)
        self.emit(0xE1510009)   # CMP r1,r9
        fail_branches.append(len(self.words)); self.emit(0)
        self.emit(0xE1A00006)
        self.emit(0xE1A01007)
        self.emit(0xE3A02040)
        self.constant(3, 0xA5A50000)
        verify = len(self.words)
        self.emit(0xE4904004)   # LDR r4,[r0],#4
        self.emit(0xE4915004)   # LDR r5,[r1],#4
        self.emit(0xE1540003)   # CMP r4,r3 (source remains intact)
        fail_branches.append(len(self.words)); self.emit(0)
        self.emit(0xE1550003)   # CMP r5,r3 (destination is correct)
        fail_branches.append(len(self.words)); self.emit(0)
        self.emit(0xE2833001)
        self.emit(0xE2522001)
        self.emit(0x1A000000 | ((verify - len(self.words) - 2) & 0xFFFFFF))
        self.emit(0xE35A0000)   # CMP r10,#0
        self.emit(0x1A000000 | ((repeat - len(self.words) - 2) & 0xFFFFFF))
        self.emit(0xE3A0A001)   # MOV r10,#1
        self.store(0x0400006C, 0, 2)
        self.emit(0xEA000000 | ((repeat - len(self.words) - 2) & 0xFFFFFF))
        failure = len(self.words)
        for index in fail_branches:
            self.words[index] = 0x1A000000 | ((failure - index - 2) & 0xFFFFFF)
        # Permanent bright white A is a distinct CT16 failure signal.
        self.store(0x0400006C, 0x4010, 2)

    def finish(self):
        self.emit(0xEAFFFFFE)  # B . ; do not execute literal pool
        for index, reg, value in self.literals:
            displacement = (len(self.words) - index - 2) * 4
            if not 0 <= displacement <= 4095:
                raise ValueError("ARM literal pool out of range")
            self.words[index] = 0xE59F0000 | (reg << 12) | displacement
            self.emit(value)
        return struct.pack("<" + "I" * len(self.words), *self.words)


SCENARIOS = ("text", "fade-a", "capture-a", "obj", "window", "halt9", "halt7", "conditional-copy", "conditional-copy-fail")


def build_rom(scenario="text"):
    if scenario not in SCENARIOS:
        raise ValueError("unknown fixture scenario")
    arm9 = ArmProgram()
    arm9.store(0x04000304, 0x8203, 2)  # LCD + both 2D engines
    arm9.store(0x04000240, 0x81, 1)  # VRAM A -> main BG
    arm9.store(0x04000242, 0x84, 1)  # VRAM C -> sub BG
    for engine in range(2):
        mmio = 0x04000000 + engine * 0x1000
        palette = 0x05000000 + engine * 0x400
        vram = 0x06000000 + engine * 0x200000
        # Hand-written original RGB555 colors, distinct between engines.
        for i, color in enumerate((0x0010, 0x03FF, 0x7C00, 0x021F,
                                   0x03E0, 0x7FFF, 0x4210, 0x7FE0)):
            arm9.store(palette + 2*i, color ^ (0x2108 if engine else 0), 2)
        # Tile 0 = transparent; tiles 1..4 = sparse, opaque, repeated sparse,
        # and mixed. Alternate flip bits in both maps.
        patterns = ((0, 0x12345671, 0x22222222, 0x76543217, 0x76543210)
                    if scenario == "window" else
                    (0, 0x01002030, 0x22222222, 0x10304050, 0x76543210))
        for tile, pattern in enumerate(patterns):
            for row in range(8):
                arm9.store(vram + tile*32 + row*4, pattern)
        arm9.fill_map(vram + 0x800, 0x00020001, 0x04030004)
        arm9.fill_map(vram + 0x1000, 0x00040002, 0x04010003)
        arm9.store(mmio + 0x08, 0x0100, 2)  # BG0 map block 1, priority 0
        arm9.store(mmio + 0x0A, 0x0201, 2)  # BG1 map block 2, priority 1
        arm9.store(mmio + 0x50, 0x0241, 2)  # BG0 alpha over BG1
        arm9.store(mmio + 0x52, 0x0808, 2)
        arm9.store(mmio, 0x00010300)  # normal display / BG0 + BG1
        if scenario == "window":
            # WIN0 ends at x=125 (split group), both BGs visible everywhere,
            # alpha enabled only inside the rectangle.
            arm9.store(mmio + 0x40, 0x007D, 2)
            arm9.store(mmio + 0x44, 0x00C0, 2)
            arm9.store(mmio + 0x48, 0x0023, 2)
            arm9.store(mmio + 0x4A, 0x0003, 2)
            arm9.store(mmio, 0x00012300)
    if scenario == "obj":
        # VRAM B -> main OBJ, D -> sub OBJ; one solid, non-alpha
        # 8x8 sprite per engine over the same text backgrounds.
        arm9.store(0x04000241, 0x82, 1)
        arm9.store(0x04000243, 0x84, 1)
        for engine in range(2):
            oam = 0x07000000 + engine*0x400
            palette = 0x05000200 + engine*0x400
            vram = 0x06400000 + engine*0x200000
            arm9.disable_oam(oam)
            arm9.store(palette+2, 0x7C1F if engine else 0x03E0, 2)
            for row in range(8):
                arm9.store(vram+row*4, 0x11111111)
            arm9.store(oam, 24, 2)
            arm9.store(oam+2, 16, 2)
            arm9.store(oam+4, 0, 2)
            arm9.store(0x04000000+engine*0x1000, 0x00011310)
    elif scenario in ("fade-a", "capture-a"):
        # Keep all engine-A text layers active while the LCD is black.
        arm9.store(0x0400006C, 0x8010, 2)
        if scenario == "capture-a":
            # Bank D in LCDC mode. Capture engine A's raw (unfaded) image
            # at the next frame, then select it as the main VRAM display.
            arm9.store(0x04000243, 0x80, 1)
            arm9.store(0x04000064, 0x80330000)
            arm9.wait_capture()
            arm9.store(0x0400006C, 0, 2)
            arm9.store(0x04000000, 0x000E0000)
    if scenario in ("conditional-copy", "conditional-copy-fail"):
        arm9.conditional_copy_workload(scenario == "conditional-copy-fail")
    if scenario == "halt9":
        arm9.emit(0xEE070F90)  # MCR p15,0,r0,c7,c0,4; ARM9 wait-for-IRQ
    binary9 = arm9.finish()
    if scenario in ("halt7", "conditional-copy", "conditional-copy-fail"):
        arm7 = ArmProgram()
        arm7.store(0x04000301, 0x80, 1)  # ARM7 HALTCNT; halt, not GBA or sleep
        binary7 = arm7.finish()
    else:
        binary7 = struct.pack("<I", 0xEAFFFFFE)
    # Small unencrypted direct-boot fixture; no retail secure-area bytes.
    rom = bytearray(0x7000)
    rom[:12] = b"NOODS 2DTEST"
    rom[0x0C:0x10] = b"N2DT"
    rom[0x10:0x12] = b"00"
    for offset, code, address, entry in (
            (0x20, binary9, 0x02000000, 0x4000),
            (0x30, binary7, 0x03800000, 0x6000)):
        if entry + len(code) > len(rom) or (entry == 0x4000 and len(code) > 0x2000):
            raise ValueError("fixture program exceeds ROM section")
        struct.pack_into("<4I", rom, offset, entry, address, address, len(code))
        rom[entry:entry+len(code)] = code
    struct.pack_into("<2I", rom, 0x80, len(rom), 0x200)
    struct.pack_into("<H", rom, 0x15E, crc16(rom[:0x15E]))
    return bytes(rom)


def expected_ct16_hashes(scenario="text"):
    """Independent scalar reference for the final static 256x192 images."""
    if scenario not in SCENARIOS:
        raise ValueError("unknown fixture scenario")
    patterns = ((0, 0x12345671, 0x22222222, 0x76543217, 0x76543210)
                if scenario == "window" else
                (0, 0x01002030, 0x22222222, 0x10304050, 0x76543210))
    top = (1, 2, 4, 0x403)
    lower = (2, 4, 3, 0x401)
    colors = (0x0010, 0x03FF, 0x7C00, 0x021F, 0x03E0, 0x7FFF, 0x4210, 0x7FE0)

    def index(tile, x):
        if tile & 0x400:
            x = 7-x
        return (patterns[tile & 0x3FF] >> (x*4)) & 15

    hashes = []
    for engine in range(2):
        palette = [c ^ (0x2108 if engine else 0) for c in colors]
        value = 2166136261
        for y in range(192):
            for x in range(256):
                tile = (x // 8) % 4
                a = index(top[tile], x % 8)
                b = index(lower[tile], x % 8)
                if a and b and (scenario != "window" or x < 125):
                    # Coefficients 8/16: sum the 5-bit components and
                    # truncate once on final RGB6 -> RGB5 conversion.
                    color = sum((((palette[a] >> shift) & 31)
                                 + ((palette[b] >> shift) & 31)) // 2 << shift
                                for shift in (0, 5, 10))
                else:
                    color = palette[a or b]
                if scenario == "obj" and 16 <= x < 24 and 24 <= y < 32:
                    color = 0x7C1F if engine else 0x03E0
                if engine == 0 and scenario == "fade-a":
                    color = 0
                if engine == 0 and scenario == "conditional-copy-fail":
                    color = 0x7FFF
                value = ((value ^ (0x8000 | color)) * 16777619) & 0xFFFFFFFF
        hashes.append(f"{value:08X}")
    return hashes


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("--scenario", choices=SCENARIOS, default="text")
    parser.add_argument("--print-expected", action="store_true",
                        help="Print golden CT16 hashes from the independent scalar reference")
    args = parser.parse_args()
    # Refuse to overwrite an existing ROM.
    with args.out.open("xb") as output:
        output.write(build_rom(args.scenario))
    if args.print_expected:
        top, bottom = expected_ct16_hashes(args.scenario)
        print(json.dumps({"top":top, "bottom":bottom, "from_frame":60}))


if __name__ == "__main__":
    main()
