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

    def test_pressure_hitches_and_workload(self):
        first = Path(self.temp.name) / "first"
        second = Path(self.temp.name) / "second"
        for path, polygons, quota in ((first, 100, 40), (second, 400, 2)):
            path.write_text(
                "revision=a\nprofile=2 frame=60 fps=5\n"
                f"GPU3D polygonCalls={polygons}\n"
                f"GPU2D_A clearMs=0.2 objMs={quota} composeMs=3\n"
                "GPU2D_A objCacheRebuilds=1 objCachePatches=20 rectWindowLines=99 objMaskSkipLines=33 objWindowCoverageLines=10\n"
                "GPU2D_B objCacheRebuilds=7 objCachePatches=2 rectWindowLines=8\n"
                "GPU2D_A composeSamples=20 topOnlyBrightLines=15 uniformActionGroups=95 uniformColorGroups=42\n"
                "shortBudget ARM9=13 ARM7=7\n"
                f"ARM7 attempts=100 quota={quota}\n"
                "ARM7 compileMs=5 codeCapacityResets=1\n"
                "ARM7 codeArena largestFree=131072 reclaims=2 virginBytes=64000 reusedBytesTotal=128 reclaimMs=1.4 maxReclaimMs=1.0 windowRetires=1\n"
                "hitch scope=session rank=1 coreMs=1000\n"
                "hitch scope=window rank=1 coreMs=200 jitMs=3\n"
                "hitch scope=window rank=2 coreMs=100\n"
                "hitchDetail scope=window rank=1 arm7Quota=25\n",
                encoding="utf-8")
        old, new = parse(first), parse(second)
        self.assertEqual(old[(2,60)]["arm7.quota"], "40")
        self.assertEqual(new[(2,60)]["arm7.reclaims"], "2")
        self.assertEqual(new[(2,60)]["arm7.virginBytes"], "64000")
        self.assertEqual(new[(2,60)]["arm7.reusedBytesTotal"], "128")
        self.assertEqual(new[(2,60)]["arm7.maxReclaimMs"], "1.0")
        self.assertEqual(new[(2,60)]["hitch.coreMs"], "200")
        self.assertEqual(new[(2,60)]["hitch.arm7Quota"], "25")
        self.assertEqual(old[(2,60)]["gpu2d_a.objMs"], "40")
        self.assertEqual(new[(2,60)]["gpu2d_a.objCachePatches"], "20")
        self.assertEqual(new[(2,60)]["gpu2d_b.rectWindowLines"], "8")
        self.assertEqual(new[(2,60)]["gpu2d_a.topOnlyBrightLines"], "15")
        self.assertEqual(new[(2,60)]["gpu2d_a.uniformColorGroups"], "42")
        self.assertEqual(new[(2,60)]["gpu2d_a.objMaskSkipLines"], "33")
        self.assertEqual(new[(2,60)]["gpu2d_a.objWindowCoverageLines"], "10")
        self.assertEqual(new[(2,60)]["arm9.shortBudgetReoffers"], "13")
        self.assertEqual(new[(2,60)]["arm7.shortBudgetReoffers"], "7")
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            compare(old, new)
        self.assertIn("WARNING: workload differs", out.getvalue())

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
