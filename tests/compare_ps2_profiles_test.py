import contextlib
import io
import sys
import tempfile
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from compare_ps2_profiles import compare, delta, parse


class ProfileComparison(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)

    def profile(self, name, level, frames, revision="a"):
        path = Path(self.temp.name) / name
        path.write_text("".join(
            f"revision={revision}\nprofile={level} frame={f} fps={fps} windowFps={fps}\n"
            f"coreMs=10 romIoMs=0\narm9Instr=100 arm9JitPct={fps}\n"
            for f, fps in frames
        ), encoding="utf-8")
        return parse(path)

    def test_match_frames_and_delta(self):
        old = self.profile("old", 2, [(60, 5), (300, 10)])
        new = self.profile("new", 2, [(60, 6), (600, 20)], "b")
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            compare(old, new)
        text = out.getvalue()
        self.assertIn("Frame 60", text)
        self.assertIn("Unmatched frames (excluded): 300, 600", text)
        self.assertIn("+20.0%", text)
        self.assertNotIn("Frame 300\n", text)
        self.assertIn("+1.00 pp", text)
        self.assertIn("zero baseline", delta(old[(2, 60)], new[(2, 60)], "romIoMs"))

    def test_reject_incompatible(self):
        old = self.profile("old", 2, [(60, 5)])
        with self.assertRaisesRegex(ValueError, "levels differ"):
            compare(old, self.profile("level1", 1, [(60, 6)]))
        with self.assertRaisesRegex(ValueError, "no common"):
            compare(old, self.profile("later", 2, [(300, 6)]))
        with self.assertRaisesRegex(ValueError, "duplicate"):
            self.profile("duplicate", 2, [(60, 1), (60, 2)])


if __name__ == "__main__":
    unittest.main()
