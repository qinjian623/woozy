"""Exercise Linux build measurements without running generated programs."""

import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import build_benchmark


COMPILER = None
TRACE_TOOLS = False
FIXTURE = ROOT / "tests/incremental/fixtures/03-public-const-signature/base/lang.toml"
ALL = ("--mode", "normal", "--mode", "package-objects", "--mode", "source-make", "--jobs", "2")
FAKE = '''#!/usr/bin/env python3
import json
from pathlib import Path
import sys

if sys.argv[1:] == ["--version"]:
    print("test compiler")
    sys.exit(0)
assert sys.argv[1] == "build"
def option(name):
    return sys.argv[sys.argv.index(name) + 1]
project = Path(option("--project"))
out = Path(option("--out-dir"))
assert not out.exists()
out.mkdir()
action = project.read_text()
if action == "reject":
    print("E_BAD_INPUT", file=sys.stderr)
    sys.exit(3)
if action == "no-program":
    sys.exit(0)
program = out / "program"
program.write_text("#!/bin/sh\\ntouch '" + str(project.parent / "ran") + "'\\n")
program.chmod(0o755)
if "--cache-dir" in sys.argv:
    cache = Path(option("--cache-dir"))
    hit = int(cache.exists())
    cache.mkdir(exist_ok=True)
    stats = {"build_fingerprint": "abc", "object_hits": hit}
    if "--package-objects" in sys.argv:
        stats["llvm_emit_nanoseconds"] = 123
    if action == "invalid":
        stats["object_hits"] = False
    (out / "cache-statistics.json").write_text(json.dumps(stats))
'''


@unittest.skipUnless(sys.platform == "linux", "Linux wait4 measurements")
class BuildBenchmark(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.base = Path(temporary.name)
        self.project = self.base / "sample project/lang.toml"
        self.project.parent.mkdir()
        self.project.write_text("ok")
        self.compiler = self.base / "fake compiler"
        self.compiler.write_text(FAKE)
        self.compiler.chmod(0o755)

    def invoke(self, *args, status=0):
        run = subprocess.run([sys.executable, "-B", build_benchmark.__file__,
                              "--compiler", self.compiler, "--project", self.project, *args],
                             cwd=self.base, text=True, capture_output=True, timeout=300)
        self.assertEqual(run.returncode, status, run.stdout + run.stderr)
        return run

    def test_isolated_samples_and_build_only(self):
        output = self.base / "report.json"
        self.invoke(*ALL, "--samples", "2", "--report", output, "--opt", "2")
        report = json.loads(output.read_text())
        self.assertEqual(report["compiler"]["sha256"], hashlib.sha256(self.compiler.read_bytes()).hexdigest())
        self.assertEqual(report["status"], "passed")
        self.assertEqual(len(report["medians"]), 5)
        self.assertEqual(len(report["runs"]), 10)
        for row in report["runs"]:
            cmd = row["command"]
            self.assertEqual(cmd[cmd.index("--opt") + 1], "2")
            self.assertEqual("--jobs" in cmd, row["mode"] == "source-make")
            self.assertNotIn("tool_processes", row)
            self.assertGreater(row["peak_rss_kib"], 0)
            self.assertGreater(row["wall_ns"], 0)
            self.assertGreaterEqual(row["system_cpu_seconds"], 0)
            self.assertGreaterEqual(row["user_cpu_seconds"], 0)
            if row["mode"] == "normal":
                self.assertEqual(row["cache"], "disabled")
                self.assertNotIn("cache_statistics", row)
                self.assertNotIn("--cache-dir", cmd)
            else:
                stats = row["cache_statistics"]
                self.assertEqual(stats["object_hits"], int(row["cache"] == "warm"))
                if row["mode"] == "package-objects":
                    self.assertEqual(stats["llvm_emit_nanoseconds"], 123)
                else:
                    self.assertNotIn("llvm_emit_nanoseconds", stats)
        self.assertEqual(list(self.project.parent.iterdir()), [self.project])
        self.assertEqual(self.project.read_text(), "ok")

    def test_failures_stop_before_warm_sample(self):
        for action, exit_code, message in (("reject", 3, "E_BAD_INPUT"),
                                           ("no-program", 0, "without an executable"),
                                           ("invalid", 0, "invalid cache statistics")):
            with self.subTest(action=action):
                self.project.write_text(action)
                report = json.loads(self.invoke("--mode", "source-make", status=1).stdout)
                self.assertEqual(report["status"], "failed")
                self.assertNotIn("medians", report)
                row, = report["runs"]
                self.assertEqual(row["exit_code"], exit_code)
                self.assertIn(message, row["error"])

    def test_no_overwrite_or_project_output(self):
        existing = self.base / "prior.json"
        existing.write_text("keep")
        self.invoke("--report", existing, status=2)
        self.assertEqual(existing.read_text(), "keep")
        self.invoke("--report", self.project.parent / "new.json", status=2)
        self.assertEqual(list(self.project.parent.iterdir()), [self.project])
        self.invoke("--jobs", "2", status=2)
        self.invoke("--samples", "0", status=2)

    def test_trace_ignores_probes_and_nested_linker(self):
        def trace(pid, tool, option, exit_code=0):
            calls = [f'{ts} execve("{path}/{tool}", ["{tool}", "{option}"], 0x1) = 0\n'
                     for ts, path in (("10.000100", "/toolchain"), ("10.000200", "/toolchain/bin"))]
            (self.base / f"exec.{pid}").write_text(
                "".join(calls) + f"10.000301 +++ exited with {exit_code} +++\n")
        trace(1, "opt", "-passes=verify")
        trace(2, "opt", "-passes=verify")
        trace(3, "opt", "--version")
        trace(4, "llc", "-filetype=obj", 1)
        trace(5, "clang", "--ld-path=/tools/ld.lld")
        trace(6, "ld.lld", "--hash-style=gnu")
        trace(7, "ld.lld", "-r")
        self.assertEqual(build_benchmark.trace_tools(self.base), {
            "opt": {"count": 2, "sum_wall_us": 402},
            "clang_link": {"count": 1, "sum_wall_us": 201},
            "ld_lld_combine": {"count": 1, "sum_wall_us": 201}})

    def test_real_two_package_project(self):
        if not COMPILER:
            self.skipTest("requires --compiler")
        self.compiler = COMPILER
        self.project = FIXTURE
        report = json.loads(self.invoke(*ALL, *(["--trace-tools"] if TRACE_TOOLS else [])).stdout)
        self.assertEqual(report["status"], "passed")
        normal, cold, warm, make_cold, make_warm = report["runs"]
        self.assertNotIn("cache_statistics", normal)
        for first, repeat in ((cold, warm), (make_cold, make_warm)):
            initial = first["cache_statistics"]
            cached = repeat["cache_statistics"]
            self.assertEqual(initial["build_fingerprint"], cached["build_fingerprint"])
            self.assertEqual((initial["object_hits"], cached["object_hits"]), (0, 2))
            self.assertEqual((initial["opt_jobs"], cached["opt_jobs"]), (2, 0))
            if TRACE_TOOLS:
                self.assertEqual(first["tool_processes"]["opt"]["count"], 2)
                self.assertNotIn("llc", repeat["tool_processes"])
                self.assertEqual(repeat["tool_processes"]["clang_link"]["count"], 1)
        self.assertGreater(cold["cache_statistics"]["llvm_emit_nanoseconds"], 0)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path)
    parser.add_argument("--trace-tools", action="store_true")
    options, rest = parser.parse_known_args()
    if options.compiler:
        COMPILER = options.compiler.resolve(strict=True)
    TRACE_TOOLS = options.trace_tools
    unittest.main(argv=[sys.argv[0], *rest])
