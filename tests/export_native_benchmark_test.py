import json
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from export_native_benchmark import export, gate_report


class ExportTest(unittest.TestCase):
    def test_allowlist_and_aggregate(self):
        run = {"status":"target-reached", "last_phase":"private/path", "revision":"abcd",
               "profile_level":2, "vu1_self_test":"passed", "fps":[],
               "elf_sha256":"a"*64, "rom_sha256":"private/path",
               "boot_trace":["private/path"], "errors":["private/path"],
               "frames":[{"frame":60,"top":"12345678","bottom":"ABCDEF01","cycles":33333,
                          "path":"private/path"}],
               "windows":[{"end_frame":60,"fps":5,"coreMs":200,"arm9Instr":100,"arm7Instr":20,
                           "gpu3dIndexedSpanPixels": 42, "gpu3dIndexedRejectColor": 12, "gpu2dATextAvgUs": 42.5, "arm9JitBudgetFallbacks": 75, "secret":"private/path"}]}
        report = export(run,run,"fixture",0)
        self.assertNotIn("private/path",json.dumps(report))
        self.assertEqual(report["comparison"]["status"],"checkpoints-match")
        self.assertEqual(report["workload"], {"status":"equivalent-workload","windows":1})
        self.assertEqual(report["baseline"]["elf_sha256"], "a"*64)
        self.assertEqual(report["candidate"]["windows"][0]["gpu3dIndexedSpanPixels"], 42)
        self.assertEqual(report["candidate"]["windows"][0]["gpu3dIndexedRejectColor"], 12)
        self.assertEqual(report["candidate"]["windows"][0]["gpu2dATextAvgUs"],42.5)
        self.assertEqual(report["candidate"]["windows"][0]["arm9JitBudgetFallbacks"],75)
        self.assertIsNone(export(dict(run,elf_sha256="private/path"),run,"fixture",0)["baseline"]["elf_sha256"])
        self.assertEqual(report["matched_windows"][0]["metrics"]["coreMs"]["baseline_median"],200)
        self.assertEqual(export(run,run,"fixture",60)["matched_windows"],[])

    def test_gate_requires_equivalence_and_qualified_vu(self):
        def run(core=100, gpu=30, a=10, b=15):
            return {"status":"target-reached", "profile_level":2,
                    "vu1_self_test":"passed", "fps":[],
                    "frames":[{"frame":60,"top":"A","bottom":"B","cycles":100}],
                    "windows":[{"end_frame":60,"coreMs":core,"gpu3dMs":gpu,
                                "arm9Instr":100,"arm7Instr":20,"gpu2dAMs":a,"gpu2dBMs":b}]}
        a, b = run(), run(101, 20)
        report = export(a,b,"fixture",0)
        self.assertEqual(gate_report(report,{"coreMs":2,"gpu3dMs":0})["status"],"passed")
        self.assertEqual(gate_report(report,{"coreMs":0})["status"],"regression")
        self.assertEqual(gate_report(report,{"gpu2dAMs":0,"gpu2dBMs":0})["status"],"passed")
        different_2d=export(a,run(a=11,b=14),"fixture",0)
        verdict=gate_report(different_2d,{"gpu2dAMs":2,"gpu2dBMs":0})
        self.assertEqual(verdict["status"],"regression")
        self.assertFalse(verdict["metrics"]["gpu2dAMs"]["passed"])
        self.assertTrue(verdict["metrics"]["gpu2dBMs"]["passed"])
        self.assertEqual(gate_report(report,{"spuMs":0})["status"],"missing-metric")
        self.assertEqual(gate_report(export(run(gpu=0),b,"fixture",0),{"gpu3dMs":0})["status"],
                         "zero-baseline")
        self.assertEqual(gate_report(export(a,dict(b,vu1_self_test="failed"),"fixture",0),
                                     {"coreMs":0})["status"],"vu1-not-qualified")
        self.assertEqual(gate_report(export(a,dict(b,profile_level=1),"fixture",0),
                                     {"coreMs":0})["status"],"profile-mismatch")
        b["windows"][0]["arm7Instr"] += 1
        self.assertEqual(gate_report(export(a,b,"fixture",0),{"coreMs":0})["status"],
                         "incomparable-workload")
        with self.assertRaises(ValueError):
            gate_report(report,{"coreMs":float("nan")})

    def test_gate_reports_absolute_and_relative_window_hotspots(self):
        base = {"status":"target-reached","profile_level":2,"vu1_self_test":"passed",
                "fps":[],"frames": [{"frame":i,"top":"A","bottom":"B","cycles":i}
                                     for i in (60,120,180)],
                "windows":[{"end_frame":i,"arm9Instr":100,"arm7Instr":20,"gpu3dMs":x}
                           for i,x in zip((60,120,180),(0,100,1))]}
        cand = dict(base,windows=[dict(w,gpu3dMs=x) for w,x in zip(base["windows"],(.4,102,1.25))])
        metric = gate_report(export(base,cand,"fixture",0),{"gpu3dMs":5})["metrics"]["gpu3dMs"]
        self.assertEqual(metric["largest_window_delta"]["end_frame"],120)
        self.assertEqual(metric["largest_window_delta"]["delta"],2)
        self.assertEqual(metric["largest_window_change_pct"]["end_frame"],180)
        self.assertEqual(metric["largest_window_change_pct"]["change_pct"],25)
        self.assertEqual(metric["zero_baseline_windows"],1)
        cand["windows"][0]["gpu3dMs"] = 3
        metric = gate_report(export(base,cand,"fixture",0),{"gpu3dMs":10})["metrics"]["gpu3dMs"]
        self.assertEqual(metric["largest_window_delta"]["end_frame"],60)
        self.assertIsNone(metric["largest_window_delta"]["change_pct"])

if __name__ == "__main__":
    unittest.main()
