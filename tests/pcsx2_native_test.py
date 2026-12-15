import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from pcsx2_native import parse_native, compare_native, host_events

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

    def test_summary_windows(self):
        summary = "[PS2][SUMMARY] fps=6.2 gpu2dAMs=15.13 arm9Instr=123 hotPc=02116258 hotOpcode=E123ABCD\n"
        log = BOOT + summary + FRAME + FRAME.replace("frame=60", "frame=120")
        windows = parse_native(log)["windows"]
        self.assertEqual(windows, [{"end_frame": 60, "fps": 6.2,
                                   "gpu2dAMs": 15.13, "arm9Instr": 123}])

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

    def test_comparison(self):
        a = {"status": "target-reached", **parse_native(BOOT + FRAME)}
        b = {"status": "target-reached", **parse_native(BOOT + FRAME.replace("AABBCCDD", "12345678"))}
        self.assertEqual(compare_native(a, a)["status"], "checkpoints-match")
        self.assertEqual(compare_native(a, b)["first_frame"], 60)
        self.assertEqual(compare_native(a, {"status": "timeout", **parse_native(BOOT)})["status"], "incomplete")


if __name__ == "__main__":
    unittest.main()
