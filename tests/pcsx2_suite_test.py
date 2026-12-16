import argparse
import json
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from pcsx2_suite import case_command, run_suite, PERSONAL


class SuiteTest(unittest.TestCase):
    def test_sequential_cases_and_private_fixtures(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            private = root / "private"
            private.mkdir()
            for leaf in ("bios9.bin", "bios7.bin", "firmware.bin", "game.nds", "game.sav"):
                (private / leaf).write_bytes(b"private")
            args = argparse.Namespace(
                pcsx2=root / "pcsx2", ps2_bios=root / "ps2.bin",
                baseline=root / "base", candidate=root / "new",
                workload=private, out=root / "out", timeout=600, repeat=2,
                variants=["level2"], no_xvfb=True,
                case=["perspective-z", "perspective-w-aa", "text-window", PERSONAL[1]])
            calls = []
            def fake(cmd, check):
                self.assertFalse(check)
                self.assertIn("--require-vu1",cmd)
                self.assertIn("--require-equivalent-workload",cmd)
                self.assertIn("--require-matching-checkpoints",cmd)
                workload = Path(cmd[cmd.index("--workload") + 1])
                calls.append(workload)
                if len(calls) <= 3:
                    self.assertNotEqual(workload, private)
                    expected = b"NOODS 2DTEST" if len(calls)==3 else b"NOODS 3DTEST"
                    self.assertEqual((workload / "game.nds").read_bytes()[:12], expected)
                    self.assertFalse((workload / "game.sav").exists())
                    self.assertEqual(cmd[cmd.index("--frames")+1], "120")
                else:
                    self.assertEqual(workload, private)
                    self.assertIn("--host-events",cmd)
                    self.assertEqual(cmd[cmd.index("--frames")+1], "1020")
                    self.assertEqual(cmd[cmd.index("--measure-from")+1], "360")
                return SimpleNamespace(returncode=1 if len(calls)==2 else 0)
            self.assertEqual(run_suite(args, fake), 1)
            self.assertEqual(len(calls), 4)
            self.assertFalse(calls[0].exists())
            self.assertFalse(calls[1].exists())
            self.assertFalse(calls[2].exists())
            self.assertTrue(private.exists())
            summary = json.loads((args.out / "suite-summary.json").read_text())
            self.assertEqual(summary["perspective-z"]["status"], "passed")
            self.assertEqual(summary["perspective-w-aa"]["status"], "failed")
            self.assertEqual(summary["text-window"]["status"], "passed")
            self.assertEqual(summary[PERSONAL[1]]["status"], "passed")
            self.assertNotIn(str(private), json.dumps(summary))
            self.assertEqual(case_command(args,PERSONAL[0],private)[-1],
                             "--no-xvfb")


if __name__ == "__main__":
    unittest.main()
