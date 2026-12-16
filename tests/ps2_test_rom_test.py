import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from make_ps2_test_rom import build_rom, crc16, expected_ct16_hashes, SCENARIOS
from make_ps2_3d_test_rom import build_rom as build_3d_rom


class FixtureTest(unittest.TestCase):
    def test_reference_hashes(self):
        self.assertEqual(expected_ct16_hashes(), ["809CADC5", "E4EF2DC5"])

    def test_fade_and_capture_scenarios(self):
        self.assertEqual(expected_ct16_hashes("fade-a"), ["A7039DC5", "E4EF2DC5"])
        self.assertEqual(expected_ct16_hashes("capture-a"), expected_ct16_hashes())
        self.assertEqual(expected_ct16_hashes("obj"), ["814A0B45", "11D16605"])
        for scenario in SCENARIOS:
            rom = build_rom(scenario)
            self.assertEqual(rom, build_rom(scenario))
            self.assertEqual(len(rom), 0x7000)
            self.assertEqual(struct.unpack_from("<H", rom, 0x15E)[0], crc16(rom[:0x15E]))
        self.assertNotEqual(build_rom("text"), build_rom("fade-a"))
        self.assertNotEqual(build_rom("fade-a"), build_rom("capture-a"))
        self.assertNotEqual(build_rom("text"), build_rom("obj"))
        self.assertEqual(expected_ct16_hashes("halt9"), expected_ct16_hashes())
        self.assertEqual(expected_ct16_hashes("halt7"), expected_ct16_hashes())
        self.assertEqual(expected_ct16_hashes("window"), ["AB8485C5", "A53967C5"])
        self.assertIn(struct.pack("<I",0xEE070F90),build_rom("halt9"))
        self.assertGreater(struct.unpack_from("<I",build_rom("halt7"),0x3C)[0],4)
        with self.assertRaises(ValueError):
            build_rom("invalid")

    def test_conditional_copy_fixture(self):
        rom = build_rom("conditional-copy")
        self.assertEqual(expected_ct16_hashes("conditional-copy"), expected_ct16_hashes())
        self.assertEqual(rom.count(struct.pack("<I", 0x18B00010)), 2)
        self.assertEqual(rom.count(struct.pack("<I", 0x18A10010)), 2)
        self.assertIn(struct.pack("<I", 0xE1500008), rom)
        self.assertIn(struct.pack("<I", 0xE1510009), rom)
        self.assertIn(struct.pack("<I", 0xA5A50000), rom)
        self.assertIn(struct.pack("<I", 0xE3A0A001), rom)
        self.assertIn(struct.pack("<I", 0x8010), rom)
        self.assertIn(struct.pack("<I", 0x4010), rom)
        self.assertGreater(struct.unpack_from("<I", rom, 0x3C)[0], 4)
        self.assertNotEqual(rom, build_rom("halt7"))
        bad = build_rom("conditional-copy-fail")
        self.assertEqual(bad, rom.replace(struct.pack("<I",0x18A10010),
                                          struct.pack("<I",0x18A10020),1))
        self.assertEqual(expected_ct16_hashes("conditional-copy-fail"),
                         ["9AFEDDC5","E4EF2DC5"])

    def test_original_3d_fixture(self):
        rom = build_3d_rom()
        self.assertEqual(rom, build_3d_rom())
        self.assertEqual(len(rom), 0x7000)
        self.assertEqual(rom[0xC:0x10], b"N3DT")
        self.assertEqual(rom[0xC0:0x15C], bytes(0x9C))
        self.assertEqual(struct.unpack_from("<H", rom, 0x15E)[0], crc16(rom[:0x15E]))
        offset, entry, address, size = struct.unpack_from("<4I", rom, 0x20)
        self.assertEqual((offset, entry, address), (0x4000, 0x02000000, 0x02000000))
        self.assertLessEqual(offset + size, 0x6000)
        self.assertEqual(size % 4, 0)
        self.assertEqual(struct.unpack_from("<I", rom, 0x6000)[0], 0xEAFFFFFE)

    def test_indexed_3d_variants(self):
        variants = set()
        for bits in (2, 4, 8):
            for aa in (False, True):
                for mode in (0, 1, 2):
                    rom = build_3d_rom(bits, aa, mode)
                    self.assertEqual(rom, build_3d_rom(bits, aa, mode))
                    self.assertEqual(len(rom), 0x7000)
                    self.assertLessEqual(struct.unpack_from("<I", rom, 0x2C)[0], 0x2000)
                    self.assertEqual(struct.unpack_from("<H", rom, 0x15E)[0], crc16(rom[:0x15E]))
                    variants.add(rom)
        self.assertEqual(len(variants), 18)
        for options in ((1, False, 0), (4, False, 3)):
            with self.assertRaises(ValueError):
                build_3d_rom(*options)

    def test_perspective_fixture(self):
        fixtures = [build_3d_rom(4, aa, 0, perspective, w_buffer)
                    for aa in (False, True) for perspective in (False, True)
                    for w_buffer in (False, True)]
        self.assertEqual(len(set(fixtures)), 8)
        for rom in fixtures:
            self.assertEqual(len(rom), 0x7000)
            self.assertEqual(struct.unpack_from("<H", rom, 0x15E)[0], crc16(rom[:0x15E]))

    def test_header_and_programs(self):
        rom = build_rom()
        self.assertEqual(rom, build_rom())
        self.assertEqual(len(rom), 0x7000)
        self.assertEqual(rom[0xC:0x10], b"N2DT")
        self.assertEqual(rom[0xC0:0x15C], bytes(0x9C))  # no commercial boot logo
        self.assertEqual(struct.unpack_from("<H", rom, 0x15E)[0], crc16(rom[:0x15E]))
        offset, entry, address, size = struct.unpack_from("<4I", rom, 0x20)
        self.assertEqual((offset, entry, address), (0x4000, 0x02000000, 0x02000000))
        self.assertLessEqual(offset + size, 0x6000)
        self.assertEqual(size % 4, 0)
        self.assertEqual(struct.unpack_from("<4I", rom, 0x30),
                         (0x6000, 0x03800000, 0x03800000, 4))
        self.assertEqual(struct.unpack_from("<I", rom, 0x6000)[0], 0xEAFFFFFE)


if __name__ == "__main__":
    unittest.main()
