"""Protocol, strict A/B and process lifecycle tests; no real BIOS/ROM needed."""
import argparse
import copy
import importlib.util
import pathlib
import tempfile
import unittest

P = pathlib.Path
spec = importlib.util.spec_from_file_location("pcsx2_lab", P(__file__).resolve().parents[1] / "tools/pcsx2_lab.py")
lab = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lab)

HEADER = "NOODS_LAB_V1 a1b2c3d 0 120 60 1000\n"
WARM = "F 60 0 0 0 0 AAAAAAAA BBBBBBBB 100 00000001 00000002 1 0 0\n"
WORK = "F 120 60 600 20 95 CCCCCCCC DDDDDDDD 200 00000003 00000004 1 0 0\n"
REPORT = HEADER + WARM + WORK + "DONE 120\n"


class LabTest(unittest.TestCase):
    def test_scenario(self):
        self.assertEqual(lab.scenario(120, 60, None), "NOODS_LAB_V1 120 60 0\n")
        with tempfile.TemporaryDirectory() as d:
            events = P(d) / "events.txt"
            events.write_text("1 1 -1 -1 # A\n60 0 255 191\n")
            self.assertIn("120 60 2", lab.scenario(120, 60, events))
            for bad in ("0 1 -1 -1", "10 4096 -1 -1", "10 0 256 0", "10 0 -1 10", "10 0 -1 -1\n10 0 -1 -1"):
                events.write_text(bad)
                with self.assertRaises(ValueError):
                    lab.scenario(120, 60, events)
        with self.assertRaises(ValueError):
            lab.scenario(120, 0, None)

    def test_protocol(self):
        report = lab.parse_report(REPORT, 0, 120, 60)
        self.assertEqual(report["guest_core_ms"], 10)
        self.assertEqual(report["guest_worst_ms"], 20)
        for raw in (REPORT[:-9], REPORT.replace("a1b2c3d", "unknown"),
                    REPORT.replace("F 120 60", "F 120 59"),
                    REPORT.replace("F 120", "F 60"),
                    REPORT.replace(" 600 20 95 ", " 600 20 10 "),
                    REPORT.replace("CCCCCCCC", "xyz"),
                    REPORT.replace(" 1 0 0\n", " 1 0 2\n"),
                    REPORT + "DONE 120\n"):
            with self.assertRaises(ValueError):
                lab.parse_report(raw, 0, 120, 60)
        with self.assertRaises(ValueError):
            lab.parse_report(REPORT, 1, 120, 60)

    def test_compare(self):
        a = lab.parse_report(REPORT, 0, 120, 60)
        b = lab.parse_report(REPORT.replace(" 600 20 95 ", " 480 15 95 "), 0, 120, 60)
        result = lab.compare([a, a], [b, b])
        self.assertEqual(result["status"], "checkpoints-match")
        self.assertAlmostEqual(result["core_time_change_pct"], -20)
        self.assertEqual(result["windows"][0]["frame"], 120)
        wrong = copy.deepcopy(b)
        wrong["records"][1]["top"] = "DEADBEEF"
        self.assertEqual(lab.compare([a], [b, wrong])["status"], "checkpoint-mismatch")
        wrong = copy.deepcopy(b)
        wrong["records"][1]["gate_failure"] = 1
        self.assertEqual(lab.compare([a], [wrong])["status"], "jit-gate-failure")
        self.assertEqual(lab.compare([a], [{"error": "timeout"}])["status"], "incomplete")

    def test_process_lifecycle(self):
        with tempfile.TemporaryDirectory() as d:
            root = P(d)
            for leaf in lab.ASSETS:
                (root / leaf).write_bytes(b"fixture")
            ps2 = root / "bios"
            ps2.write_bytes(b"fixture")
            elf = root / "test.elf"
            elf.write_bytes(b"fixture")
            fake = root / "fake-pcsx2"
            fake.write_text("#!/usr/bin/env python3\nfrom pathlib import Path\nimport time\n"
                            "Path('noods-lab.tsv').write_text(" + repr(REPORT) + ")\ntime.sleep(60)\n")
            fake.chmod(0o755)
            args = argparse.Namespace(pcsx2=fake, ps2_bios=ps2, workload=root,
                                      no_xvfb=True, frames=120, warmup=60, timeout=5)
            result = lab.run_one(args, elf, 0, lab.scenario(120, 60, None),
                                 lab.config_text(), root / "report")
            self.assertNotIn("error", result)
            self.assertEqual(result["guest_core_ms"], 10)
            self.assertTrue((root / "report/checkpoints.tsv").is_file())
            self.assertFalse((root / "report/game.nds").exists())
            fake.write_text("#!/usr/bin/env python3\nraise SystemExit(0)\n")
            result = lab.run_one(args, elf, 0, lab.scenario(120, 60, None),
                                 lab.config_text(), root / "failure")
            self.assertIn("without DONE", result["error"])

    def test_config(self):
        ini = lab.config_text()
        self.assertIn("EECycleRate = 0", ini)
        self.assertIn("EECycleSkip = 0", ini)
        self.assertIn("Renderer = 13", ini)
        self.assertIn("vu1Instant = false", ini)
        self.assertIn("vu1Instant = true", lab.config_text(strict_vu_timing=False))
        self.assertIn("EnableEE = false", lab.config_text(True))


if __name__ == "__main__":
    unittest.main()
