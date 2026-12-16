import argparse
import json
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from pcsx2_suite import case_command, run_suite, performance_gate, PERSONAL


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
                    if len(calls)==3:
                        i=cmd.index("--expect-ct16")
                        self.assertEqual(cmd[i+1:i+3], ["AB8485C5","A53967C5"])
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

    def test_suite_gate_failure_continues_and_gpu3d_not_applicable(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            private = root / "private"
            private.mkdir()
            for leaf in ("bios9.bin", "bios7.bin", "firmware.bin"):
                (private / leaf).write_bytes(b"private")
            args = argparse.Namespace(
                pcsx2=root / "pcsx2", ps2_bios=root / "ps2.bin",
                baseline=root / "base", candidate=root / "new", workload=private,
                out=root / "out", timeout=600, repeat=1, variants=["level2"],
                no_xvfb=True, case=["text-window", "idle-arm9-halted", "perspective-z"],
                performance_limits={"coreMs": 2, "gpu3dMs": 2})
            def fake(cmd, check):
                out = Path(cmd[cmd.index("--out") + 1])
                out.mkdir()
                core = 105 if out.name == "text-window" else 90
                three = 11 if out.name == "perspective-z" else 0
                run = {"status": "target-reached", "vu1_self_test": "passed", "profile_level": 2}
                info = {"runs": {"baseline": run, "candidate": run},
                        "comparison": {"status": "checkpoints-match", "common_checkpoints": 1},
                        "workload": {"status": "equivalent-workload", "windows": 1},
                        "matched_windows": [{"end_frame": 60, "samples": 1,
                            "metrics": {"coreMs": {"baseline_median": 100, "candidate_median": core},
                                        "gpu3dMs": {"baseline_median": 10 if three else 0,
                                                    "candidate_median": three}}}]}
                (out / "summary.json").write_text(json.dumps({"level2": info}))
                return SimpleNamespace(returncode=0)
            self.assertEqual(run_suite(args, fake), 1)
            summary = json.loads((args.out / "suite-summary.json").read_text())
            self.assertEqual(summary["text-window"]["status"], "failed")
            self.assertEqual(summary["idle-arm9-halted"]["status"], "passed")
            self.assertEqual(summary["perspective-z"]["status"], "failed")
            self.assertNotIn("gpu3dMs", summary["idle-arm9-halted"]["performance_gate"]
                             ["variants"]["level2"]["metrics"])
            self.assertFalse(summary["perspective-z"]["performance_gate"]
                             ["variants"]["level2"]["metrics"]["gpu3dMs"]["passed"])

    def test_gate_repeat_medians_and_missing_evidence(self):
        from copy import deepcopy
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "summary.json"
            run = {"status": "target-reached", "vu1_self_test": "passed", "profile_level": 2}
            work = {"status": "equivalent-workload", "windows": 1}
            record = {"runs": {"baseline": run, "candidate": run},
                      "comparison": {"status": "checkpoints-match", "common_checkpoints": 1},
                      "workload": work}
            windows = [{"end_frame": 60, "samples": 2,
                        "metrics": {"coreMs": {"baseline_median": 100, "candidate_median": 101},
                                    "gpu2dAMs": {"baseline_median": 10, "candidate_median": 11}}}]
            data = {"level2": {"repeats": [record, dict(record, repeat_workload=work)],
                              "matched_windows": windows}}
            def gate(value, limits={"coreMs": 2}, repeats=2):
                path.write_text(json.dumps(value))
                return performance_gate(path, ["level2"], repeats, limits)["status"]
            self.assertEqual(gate(data), "passed")
            self.assertEqual(gate(data, {"coreMs": 2, "gpu2dAMs": 2}), "failed")
            bad = deepcopy(data)
            bad["level2"]["matched_windows"][0]["samples"] = 1
            self.assertEqual(gate(bad), "incomplete-evidence")
            bad = deepcopy(data)
            bad["level2"]["repeats"][1]["repeat_workload"] = {"status": "missing"}
            self.assertEqual(gate(bad), "incomplete-evidence")
            bad = deepcopy(data)
            bad["level2"]["repeats"][1]["runs"]["candidate"]["vu1_self_test"] = "failed"
            self.assertEqual(gate(bad), "incomplete-evidence")
            self.assertEqual(gate({"level2": dict(record, matched_windows=[dict(windows[0], samples=1)])},
                                  repeats=1), "passed")
            path.unlink()
            self.assertEqual(performance_gate(path, ["level2"], 1, {"coreMs": 2})["status"],
                             "incomplete-evidence")


if __name__ == "__main__":
    unittest.main()
