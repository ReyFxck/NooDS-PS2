import sys
import tempfile
import struct
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from compare_ps2_elf_layout import compare, parse_symbols, read_elf


class LayoutTest(unittest.TestCase):
    def test_defined_symbols_and_ambiguity(self):
        data = """
 1: 00100100 32 FUNC LOCAL DEFAULT 1 Gpu3D_hot
 2: 00100100 32 FUNC GLOBAL DEFAULT 1 Gpu3D_hot
 3: 00000000 0 FUNC GLOBAL DEFAULT UND missing
 4: 00100120 0 FUNC LOCAL DEFAULT 1 empty
 5: 00100200 32 OBJECT LOCAL DEFAULT 6 object
 6: 00100300 20 FUNC LOCAL DEFAULT 1 duplicate
 7: 00100400 20 FUNC LOCAL DEFAULT 1 duplicate
"""
        a, ambiguous = parse_symbols(data)
        self.assertEqual(a, {"Gpu3D_hot": (0x100100, 32)})
        self.assertEqual(ambiguous, {"duplicate"})

    def test_reject_non_ps2_and_relocatable_elf(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "bad.elf"
            path.write_bytes(b"not an executable")
            with self.assertRaises(ValueError):
                read_elf(path)
            data = bytearray(52)
            data[:6] = b"\x7fELF\x01\x01"
            struct.pack_into("<HH", data, 16, 1, 8)
            path.write_bytes(data)
            with self.assertRaises(ValueError):
                read_elf(path)

    def test_compare_address_size_and_modulus(self):
        a = ("a", {"Gpu3D_hot": (0x100100, 32), "Gpu3D_old": (0x100130, 12),
                   "Gpu3D_excluded": (0x100200, 8)}, set())
        b = ("b", {"Gpu3D_hot": (0x100110, 36), "Gpu3D_new": (0x100150, 12)},
             {"Gpu3D_excluded"})
        r = compare(a, b, "Gpu3D", 64)
        rows = {x["name"]: x for x in r["symbols"]}
        self.assertEqual(r["ambiguous_excluded"], ["Gpu3D_excluded"])
        self.assertEqual(rows["Gpu3D_hot"]["address_delta"], 16)
        self.assertEqual(rows["Gpu3D_hot"]["size_delta"], 4)
        self.assertEqual(rows["Gpu3D_hot"]["candidate"]["alignment_offset"], 16)
        self.assertIsNone(rows["Gpu3D_new"]["baseline"])
        self.assertIsNone(rows["Gpu3D_old"]["candidate"])
        with self.assertRaises(ValueError):
            compare(a, b, "missing", 64)
        with self.assertRaises(ValueError):
            compare(a, b, "Gpu3D", 63)


if __name__ == "__main__":
    unittest.main()
