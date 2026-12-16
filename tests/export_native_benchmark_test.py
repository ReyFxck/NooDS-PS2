import json
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from export_native_benchmark import export


class ExportTest(unittest.TestCase):
    def test_allowlist_and_aggregate(self):
        run = {"status":"target-reached", "last_phase":"private/path", "revision":"abcd",
               "profile_level":2, "vu1_self_test":"passed", "fps":[],
               "elf_sha256":"a"*64, "rom_sha256":"private/path",
               "boot_trace":["private/path"], "errors":["private/path"],
               "frames":[{"frame":60,"top":"12345678","bottom":"ABCDEF01","cycles":33333,
                          "path":"private/path"}],
               "windows":[{"end_frame":60,"fps":5,"coreMs":200,"arm9Instr":100,"arm7Instr":20,
                           "gpu3dIndexedSpanPixels": 42, "gpu3dIndexedRejectColor": 12, "secret":"private/path"}]}
        report = export(run,run,"fixture",0)
        self.assertNotIn("private/path",json.dumps(report))
        self.assertEqual(report["comparison"]["status"],"checkpoints-match")
        self.assertEqual(report["workload"], {"status":"equivalent-workload","windows":1})
        self.assertEqual(report["baseline"]["elf_sha256"], "a"*64)
        self.assertEqual(report["candidate"]["windows"][0]["gpu3dIndexedSpanPixels"], 42)
        self.assertEqual(report["candidate"]["windows"][0]["gpu3dIndexedRejectColor"], 12)
        self.assertIsNone(export(dict(run,elf_sha256="private/path"),run,"fixture",0)["baseline"]["elf_sha256"])
        self.assertEqual(report["matched_windows"][0]["metrics"]["coreMs"]["baseline_median"],200)
        self.assertEqual(export(run,run,"fixture",60)["matched_windows"],[])


if __name__ == "__main__":
    unittest.main()
