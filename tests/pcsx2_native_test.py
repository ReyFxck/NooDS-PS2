import sys
import json
import subprocess
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from pcsx2_native import parse_native, compare_native, compare_workload, host_events, repeat_windows, complete_checkpoints, unexpected_ct16, ASSETS, NATIVE_VARIANTS

BOOT = """[PS2] Source HEAD: 3fe889bf1111 (clean)
[PS2] Instrumentation: PROFILE level 2
[PS2] M0 bootstrap started.
[PS2] ROM read succeeded. M1 data path is alive.
[PS2] Constructing NooDS core (no frame execution yet)...
"""
FRAME = """[PS2][OK] M2: Core constructed, BIOS/firmware/ROM paths were accepted.
[PS2] interpreter benchmark: 60 frames in 6.000 s = 10.00 NDS fps
[PS2] M5 stream CT16: frame=60 top(hash=AABBCCDD white=0/49152) bottom(hash=11223344 white=1/49152) cycles=345
"""


class NativeTest(unittest.TestCase):
    def test_boot_failure(self):
        result = parse_native(BOOT + "[PS2][BOOT] Reading NDS firmware\n")
        self.assertEqual(result["revision"], "3fe889bf1111")
        self.assertEqual(result["profile_level"], 2)
        self.assertEqual(result["last_phase"], "Constructing NooDS core")
        self.assertEqual(result["boot_trace"], ["Reading NDS firmware"])
        self.assertEqual(result["frames"], [])
        self.assertEqual(parse_native(BOOT + "[PS2][ERROR] failed")["errors"], ["[ERROR] failed"])

    def test_frame_checkpoint(self):
        result = parse_native(BOOT + FRAME)
        self.assertEqual(result["last_phase"], "M5 stream CT16:")
        self.assertEqual(result["frames"][0]["top"], "AABBCCDD")
        self.assertEqual(result["fps"][0]["guest_fps"], 10)

    def test_complete_checkpoints(self):
        def frames(*items):
            return [{"frame": f} for f in items]
        self.assertTrue(complete_checkpoints(frames(60, 120, 180), 120))
        self.assertFalse(complete_checkpoints(frames(60, 180), 180))
        self.assertFalse(complete_checkpoints(frames(60, 60, 120), 120))
        self.assertFalse(complete_checkpoints(frames(60), 120))

    def test_expected_ct16(self):
        frames = [{"frame":60, "top":"AAAAAAAA", "bottom":"BBBBBBBB"},
                  {"frame":120, "top":"CCCCCCCC", "bottom":"DDDDDDDD"}]
        self.assertIsNone(unexpected_ct16(frames, ["CCCCCCCC","DDDDDDDD"], 120, 120))
        self.assertEqual(unexpected_ct16(frames, ["CCCCCCCC","DDDDDDDD"], 60, 120),frames[0])

    def test_summary_windows(self):
        summary = "[PS2][SUMMARY] fps=6.2 gpu2dAMs=15.13 arm9Instr=123 hotPc=02116258 hotOpcode=E123ABCD\n"
        log = BOOT + summary + FRAME + FRAME.replace("frame=60", "frame=120")
        windows = parse_native(log)["windows"]
        self.assertEqual(windows, [{"end_frame": 60, "fps": 6.2,
                                   "gpu2dAMs": 15.13, "arm9Instr": 123}])

    def test_gpu3d_detail_windows(self):
        summary = "[PS2][SUMMARY] fps=6.2 arm9Instr=123\n"
        detail = ("[PS2][PROF] gpu3d-detail: polygonCalls=6 sampledPixels=9 linear=7 perspective=2\n"
                  "[PS2][PROF] gpu3d-pixel: texture=9 fmt3=8 fmt4=1 private=42\n"
                  "[PS2][PROF] gpu3d-phase-detail: polygonAvgUs=123.45\n"
                  "[PS2][PROF] gpu3d-indexed-span: calls=4 pixels=8\n"
                  "[PS2][PROF] gpu3d-indexed-extended: calls=3 pixels=7 aa=2 equal=1 backWrites=4 fmt4=2 persp=2 perspPixels=5\n"
                  "[PS2][PROF] gpu3d-indexed-eligibility: candidates=6 mapping=1 perspective=1 private=99\n")
        # The middle checkpoint lacks a summary: never leak its detail to
        # the following window, or pretend that absent counters are zero.
        log = (BOOT + detail + summary + FRAME +
               detail + FRAME.replace("frame=60", "frame=120") +
               summary + FRAME.replace("frame=60", "frame=180"))
        a, b = parse_native(log)["windows"]
        self.assertEqual(a["gpu3dIndexedSpanCalls"], 4)
        self.assertEqual(a["gpu3dIndexedExtendedCalls"], 3)
        self.assertEqual(a["gpu3dIndexedAaCalls"], 2)
        self.assertEqual(a["gpu3dIndexedBackWrites"], 4)
        self.assertEqual(a["gpu3dIndexedPerspectiveCalls"], 2)
        self.assertEqual(a["gpu3dIndexedPerspectivePixels"], 5)
        self.assertEqual(a["gpu3dIndexedRejectPerspective"], 1)
        self.assertEqual(a["gpu3dIndexedCandidates"], 6)
        self.assertEqual(a["gpu3dTexture4bpp"], 8)
        self.assertEqual(a["gpu3dPolygonAvgUs"], 123.45)
        self.assertNotIn("private", a)
        self.assertEqual(b, {"end_frame": 180, "fps": 6.2, "arm9Instr": 123})

    def test_gpu2d_detail_windows(self):
        summary = "[PS2][SUMMARY] fps=6.2 arm9Instr=123\n"
        detail = ("[PS2][PROF] gpu2dA count/avg-us/est-ms: clear=10/4.5/0.04 text=20/7.25/0.145 affine=0/0/0 private=1/4/4\n"
                  "[PS2][PROF] gpu2dB count/avg-us/est-ms: text=30/5.0/0.15 compose=30/6.0/0.18\n"
                  "[PS2][PROF] gpu2dA text-memory: pixels=12 palette=7 private=42\n"
                  "[PS2][PROF] gpu2dB compose-detail: pixels=20 alpha=13 3d=3\n")
        log = (BOOT + detail + summary + FRAME + detail +
               FRAME.replace("frame=60", "frame=120") +
               summary + FRAME.replace("frame=60", "frame=180"))
        first, last = parse_native(log)["windows"]
        self.assertEqual(first["gpu2dATextAvgUs"], 7.25)
        self.assertEqual(first["gpu2dATextEstMs"], 0.145)
        self.assertEqual(first["gpu2dBTextAvgUs"], 5.0)
        self.assertEqual(first["gpu2dBComposeAlphaPixels"], 13)
        self.assertEqual(first["gpu2dBCompose3dPixels"], 3)
        self.assertEqual(first["gpu2dATextPaletteReads"], 7)
        self.assertNotIn("gpu2dAAffineAvgUs",first)
        self.assertNotIn("gpu2dAPrivateAvgUs",first)
        self.assertEqual(last, {"end_frame":180,"fps":6.2,"arm9Instr":123})

    def test_jit_detail_windows(self):
        summary = "[PS2][SUMMARY] fps=6.2 arm9Instr=123\n"
        detail = ("[PS2][JIT] active attempts=10 exec=20 guest=30 compileMiss=4 budgetFallback=2 private=99\n"
                  "[PS2][ARM7JIT] active attempts=11 exec=22 guest=33 compileMiss=5 budgetFallback=1\n"
                  "[PS2][JIT] ARM9-Thumb active attempts=99 exec=99\n")
        log = (BOOT + detail + summary + FRAME + detail +
               FRAME.replace("frame=60", "frame=120") +
               summary + FRAME.replace("frame=60", "frame=180"))
        first, last = parse_native(log)["windows"]
        self.assertEqual(first["arm9JitAttempts"], 10)
        self.assertEqual(first["arm9JitExecutions"], 20)
        self.assertEqual(first["arm9JitBudgetFallbacks"], 2)
        self.assertEqual(first["arm7JitActiveGuest"], 33)
        self.assertEqual(first["arm7JitCompileMisses"], 5)
        self.assertNotIn("arm9JitPrivate",first)
        self.assertEqual(last, {"end_frame":180,"fps":6.2,"arm9Instr":123})

    def test_vu1_status(self):
        self.assertEqual(parse_native(BOOT + FRAME)["vu1_self_test"], "not-observed")
        ok = "[VU1] Self-test passed; measuring exact batches."
        self.assertEqual(parse_native(BOOT + ok + FRAME)["vu1_self_test"], "passed")
        self.assertEqual(parse_native(BOOT + ok + "\n[VU1] timeout; continuing with exact EE geometry." + FRAME)["vu1_self_test"], "fallback")

    def test_host_events(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "events.txt"
            path.write_text("# scene\n60 l 1.2\n120 Return 0.5\n")
            self.assertEqual(host_events(path, 180), [
                {"frame": 60, "key": "l", "hold_seconds": 1.2},
                {"frame": 120, "key": "Return", "hold_seconds": 0.5}])
            for invalid in ("1 l 1.2", "180 l 1.2", "60 Escape 1.2",
                            "60 l nan", "60 l 6", "120 l 1\n60 l 1"):
                path.write_text(invalid)
                with self.assertRaises(ValueError):
                    host_events(path, 180)

    def test_repeat_windows(self):
        base = {"status": "target-reached", **parse_native(
            BOOT + "[PS2][SUMMARY] fps=5 coreMs=200 arm9Instr=100 arm7Instr=20\n" + FRAME)}
        fast = {**base, "windows": [{"end_frame": 60, "fps": 6, "coreMs": 160, "arm9Instr":100, "arm7Instr":20}]}
        faster = {**base, "windows": [{"end_frame": 60, "fps": 7, "coreMs": 140, "arm9Instr":100, "arm7Instr":20}]}
        rows = repeat_windows([(base, fast), (base, faster)])
        self.assertEqual(rows[0]["samples"], 2)
        self.assertEqual(rows[0]["metrics"]["coreMs"], {
            "baseline_median": 200, "candidate_median": 150,
            "baseline_range": [200, 200], "candidate_range": [140, 160]})
        self.assertEqual(repeat_windows([(base, fast)], measure_from=60), [])
        unequal = {**fast, "windows": [{**fast["windows"][0], "arm9Instr":101}]}
        self.assertEqual(repeat_windows([(base, unequal)]), [])
        missing = {**fast, "windows": [{"end_frame":60, "coreMs":160}]}
        self.assertEqual(repeat_windows([(base, missing)]), [])
        bad = {**base, "status": "timeout"}
        self.assertEqual(repeat_windows([(base, fast), (base, bad)]), [])
        other_scene = {**base, "frames": [{**base["frames"][0], "top": "12345678"}]}
        self.assertEqual(repeat_windows([(base, fast), (other_scene, other_scene)]), [])

    def test_equivalent_workload(self):
        log = BOOT + "[PS2][SUMMARY] coreMs=200 arm9Instr=100 arm7Instr=20\n" + FRAME
        base = {"status": "target-reached", **parse_native(log)}
        self.assertEqual(compare_workload(base, base), {"status": "equivalent-workload", "windows": 1})
        different = {**base, "windows": [{**base["windows"][0], "arm7Instr": 21}]}
        self.assertEqual(compare_workload(base, different)["status"], "instruction-count-mismatch")
        missing = {**base, "windows": [{"end_frame": 60, "arm9Instr": 100}]}
        self.assertEqual(compare_workload(base, missing)["status"], "missing-instruction-count")
        self.assertEqual(compare_workload(base, {**base, "windows": []})["status"], "window-coverage-mismatch")
        self.assertEqual(compare_workload(base, {**base, "windows": base["windows"]*2})["status"],
                         "window-coverage-mismatch")
        self.assertEqual(compare_workload(base, base, 60)["status"], "no-measured-windows")
        longer = {**base, "frames": base["frames"]+[dict(base["frames"][0], frame=120)]}
        self.assertEqual(compare_native(base, longer)["status"], "checkpoint-coverage-mismatch")
        self.assertEqual(compare_native(longer, base)["status"], "checkpoint-coverage-mismatch")
        self.assertEqual(repeat_windows([(base, longer)]), [])

    def test_repeat_cli(self):
        # Fake process is only a lifecycle/parser fixture, not PS2 emulation.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            ps2 = root / "ps2-bios"
            ps2.write_bytes(bytes(4194304))
            workload = root / "workload"
            workload.mkdir()
            for leaf, size in ASSETS.items():
                (workload / leaf).write_bytes(bytes(size or 4))
            for group in ("base", "candidate"):
                source = root / group
                source.mkdir()
                (source / NATIVE_VARIANTS["level2"][0]).write_text("fixture")
            fake = root / "fake-pcsx2"
            fake.write_text("#!/usr/bin/env python3\nfrom pathlib import Path\n"
                            "import sys, time\n"
                            "log = Path(sys.argv[sys.argv.index('-logfile')+1])\n"
                            "elf = Path(sys.argv[sys.argv.index('-elf')+1])\n"
                            "report = " + repr(BOOT + "[VU1] Self-test passed\n"
                                              + "[PS2][SUMMARY] fps=5 coreMs=200 arm9Instr=100 arm7Instr=20\n" + FRAME)
                            + "\nif elf.read_text() == 'workload': report = report.replace('arm9Instr=100', 'arm9Instr=101')"
                            "\nelif elf.read_text() != 'fixture': report = report.replace('AABBCCDD', 'DEADBEEF')"
                            "\nlog.write_text(report)\ntime.sleep(30)\n")
            fake.chmod(0o755)
            cmd = [sys.executable, str(Path(__file__).resolve().parents[1] / "tools/pcsx2_native.py"),
                   "--no-xvfb", "--pcsx2", str(fake), "--ps2-bios", str(ps2), "--workload",
                   str(workload), "--baseline", str(root / "base"), "--candidate", str(root / "candidate"),
                   "--variants", "level2", "--frames", "60", "--timeout", "5",
                   "--require-vu1", "--require-matching-checkpoints", "--require-equivalent-workload"]
            proc = subprocess.run(cmd + ["--repeat", "2", "--expect-ct16", "aabbccdd", "11223344",
                                         "--out", str(root / "runs")],
                                  capture_output=True, text=True, timeout=20)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            report = json.loads((root / "runs/summary.json").read_text())["level2"]
            self.assertEqual(len(report["repeats"]), 2)
            self.assertEqual(list(report["repeats"][1]["runs"]), ["candidate", "baseline"])
            self.assertEqual(report["matched_windows"][0]["samples"], 2)
            self.assertEqual(report["repeats"][0]["workload"]["status"], "equivalent-workload")
            (root / "candidate" / NATIVE_VARIANTS["level2"][0]).write_text("workload")
            proc = subprocess.run(cmd + ["--out", str(root / "workload-bad")],
                                  capture_output=True, text=True, timeout=20)
            self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
            bad = json.loads((root / "workload-bad/summary.json").read_text())["level2"]
            self.assertEqual(bad["comparison"]["status"], "checkpoints-match")
            self.assertEqual(bad["workload"]["status"], "instruction-count-mismatch")
            (root / "candidate" / NATIVE_VARIANTS["level2"][0]).write_text("different")
            proc = subprocess.run(cmd + ["--out", str(root / "bad")],
                                  capture_output=True, text=True, timeout=20)
            self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)

    def test_comparison(self):
        a = {"status": "target-reached", **parse_native(BOOT + FRAME)}
        b = {"status": "target-reached", **parse_native(BOOT + FRAME.replace("AABBCCDD", "12345678"))}
        self.assertEqual(compare_native(a, a)["status"], "checkpoints-match")
        self.assertEqual(compare_native(a, b)["first_frame"], 60)
        self.assertEqual(compare_native(a, {"status": "timeout", **parse_native(BOOT)})["status"], "incomplete")


if __name__ == "__main__":
    unittest.main()
