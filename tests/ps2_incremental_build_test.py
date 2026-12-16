"""Exercise Makefile dependency/stamp behavior with an isolated fake compiler."""
import json
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class IncrementalBuildTest(unittest.TestCase):
    def test_rebuilds_only_when_inputs_change(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            shutil.copyfile(ROOT / "Makefile.ps2", root / "Makefile.ps2")
            (root / "src/ps2").mkdir(parents=True)
            (root / "src/core.cpp").write_text('#include "core.h"\n')
            (root / "src/core.h").write_text("// header\n")
            (root / "src/ps2/main.cpp").write_text("// main\n")
            compiler = root / "compiler"
            # No actual compilation: this checks invocation/dependency
            # semantics, and the normal PS2 CI builds the real four ELFs.
            compiler.write_text("""#!/usr/bin/env python3
import json,sys
from pathlib import Path
args=sys.argv[1:]
with open('invocations.jsonl','a') as f: f.write(json.dumps(args)+'\\n')
out=Path(args[args.index('-o')+1])
out.write_text('object')
if '-c' in args:
    source=args[args.index('-c')+1]
    extra=' src/core.h' if source=='src/core.cpp' else ''
    out.with_suffix('.d').write_text(str(out)+': '+source+extra+'\\n')
""")
            compiler.chmod(0o755)
            trace = root / "invocations.jsonl"
            cmd = ["make", "-f", "Makefile.ps2", "-j2", "all",
                   "PS2SDK=/fake/sdk", "GSKIT=/fake/gskit", f"EE_CXX={compiler}",
                   "VU1=0", "CORE_SOURCES=src/core.cpp",
                   "PS2_SOURCES=src/ps2/main.cpp", "BUILD_STATE=dirty"]

            def run(revision, *flags):
                trace.write_text("")
                proc = subprocess.run(cmd + ["BUILD_REVISION=" + revision, *flags],
                                      cwd=root, text=True, capture_output=True, timeout=20)
                self.assertEqual(proc.returncode, 0, proc.stdout+proc.stderr)
                calls = [json.loads(line) for line in trace.read_text().splitlines()]
                sources = sorted(x[x.index("-c")+1] for x in calls if "-c" in x)
                links = [x for x in calls if "-c" not in x]
                return sources, len(links), calls

            all_sources = ["src/core.cpp", "src/ps2/main.cpp"]
            self.assertEqual(run("aaaa")[:2], (all_sources, 1))
            self.assertEqual(run("aaaa")[:2], ([], 0))
            sources, links, calls = run("bbbb")
            self.assertEqual((sources, links), (["src/ps2/main.cpp"], 1))
            self.assertTrue(any("bbbb" in x for call in calls for x in call))
            (root / "src/core.h").write_text("// changed header\n")
            self.assertEqual(run("bbbb")[:2], (["src/core.cpp"], 1))
            self.assertEqual(run("bbbb", "PROFILE=1", "PROFILE_LEVEL=2")[:2], (all_sources, 1))
            self.assertEqual(run("bbbb", "PROFILE=1", "PROFILE_LEVEL=2")[:2], ([], 0))
            self.assertEqual(run("bbbb", "PROFILE=1", "PROFILE_LEVEL=1")[:2], (all_sources, 1))
            self.assertEqual(run("bbbb", "PROFILE=1", "PROFILE_LEVEL=1", "SYNC_QUANTUM=32")[:2],
                             (all_sources, 1))
            self.assertEqual(run("bbbb", "PROFILE=1", "PROFILE_LEVEL=1", "SYNC_QUANTUM=32",
                                 "PRESENT=vsync")[:2], (all_sources, 1))


if __name__ == "__main__":
    unittest.main()
