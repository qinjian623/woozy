"""Run Woozy binaries compiled for this test under GDB. No existing process is attached."""

import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


TOOL = Path(__file__).resolve().parents[2] / "tools" / "woozy_coverage.py"
COMPILER = None
GDB = "gdb"
MANIFEST = '''schema_version = 1
[package]
name = "app"
source_root = "src"
entry = "app"
[build]
backend = "native"
word_bits = 64
'''
MAIN = '''package app;
import "app/rules" as rules;

pub func test_positive() {
    let answer = rules.choose(7);
}

pub func test_negative() {
    let answer = rules.choose(-4);
}

func main() i32 {
    return rules.choose(0);
}
'''
RULES = '''package rules;

pub func choose(value i32) i32 {
    var count i32 = 0;
    defer {
        count += 1;
    }
    if value < 0 {
        return -value;
    }
    return value;
}
'''


class NativeCoverage(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not COMPILER:
            raise unittest.SkipTest("requires --compiler")
        temp = tempfile.TemporaryDirectory(prefix="woozy coverage ")
        cls.addClassCleanup(temp.cleanup)
        cls.root = root = Path(temp.name)
        (root / "src/rules").mkdir(parents=True)
        (root / "lang.toml").write_text(MANIFEST)
        (root / "src/main.wz").write_text(MAIN)
        (root / "src/rules/main.wz").write_text(RULES)
        (root / "src/unused.wz").write_text("package app;\n")

        def compile_program(action, output, *args):
            result = subprocess.run([COMPILER, action, "--project", "lang.toml", "--opt", "0",
                                     "--out-dir", output, *args], cwd=root,
                                    text=True, capture_output=True, timeout=240)
            if result.returncode:
                raise RuntimeError(result.stdout + result.stderr)
            return result.stdout

        compile_program("build", "normal", "-g")
        compile_program("build", "no-debug")
        result = json.loads(compile_program("test", "runner", "-g", "--format", "json"))
        if result["executed"] != 2 or len(result["debug_programs"]) != 1:
            raise AssertionError(result)
        cls.harness = result["debug_programs"][0]

    def invoke(self, program, *args, fail=False):
        result = subprocess.run([sys.executable, "-B", TOOL, "--project", "lang.toml",
                                 "--program", program, "--gdb", GDB, "--format", "json",
                                 *args], cwd=self.root, capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, 2 if fail else 0, result.stdout + result.stderr)
        if fail:
            self.assertEqual(result.stdout, "")
            return result.stderr
        report = json.loads(result.stdout)
        seen = measured = 0
        for path, row in report["files"].items():
            union = row["hit"] + row["missed"] + row["unmapped"]
            self.assertEqual(sorted(union),
                             list(range(1, len((self.root / path).read_text().splitlines()) + 1)))
            seen += len(row["hit"])
            measured += len(row["hit"]) + len(row["missed"])
        self.assertEqual((report["covered"], report["measured"]), (seen, measured))
        return report["files"]

    def test_build_and_scope(self):
        rows = self.invoke("normal/program", "--source", "src")
        self.assertIn(13, rows["src/main.wz"]["hit"])
        self.assertIn(5, rows["src/main.wz"]["missed"])
        self.assertIn(9, rows["src/rules/main.wz"]["missed"])
        self.assertIn(11, rows["src/rules/main.wz"]["hit"])
        self.assertEqual(rows["src/unused.wz"], {"hit": [], "missed": [], "unmapped": [1]})
        single = self.invoke("normal/program", "--source", "src/rules/main.wz")
        self.assertEqual(single, {"src/rules/main.wz": rows["src/rules/main.wz"]})

    def test_test_harness_and_distinct_return_addresses(self):
        def run(*names):
            options = [part for name in names for part in ("--test", "wztest_app::test_" + name)]
            return self.invoke(self.harness, "--source", "src", *options)

        positive, negative = run("positive"), run("negative")
        self.assertIn(5, positive["src/main.wz"]["hit"])
        self.assertIn(9, positive["src/main.wz"]["missed"])
        self.assertIn(13, positive["src/main.wz"]["missed"])
        rules = "src/rules/main.wz"
        self.assertIn(9, positive[rules]["missed"])
        self.assertIn(11, positive[rules]["hit"])
        self.assertIn(9, negative[rules]["hit"])
        self.assertIn(11, negative[rules]["missed"])
        for report in (positive, negative):
            self.assertIn(6, report[rules]["hit"])  # defer on both return paths
        combined = run("positive", "negative")
        for path in combined:
            expected = set(positive[path]["hit"]) | set(negative[path]["hit"])
            self.assertEqual(combined[path]["hit"], sorted(expected))

    def test_reject_incomplete_data(self):
        self.invoke("no-debug/program", "--source", "src", fail=True)
        self.invoke("normal/program", "--source", "src/unused.wz", fail=True)
        self.invoke("normal/program", "--source", ".", fail=True)
        self.invoke(self.harness, "--source", "src", "--test", "wztest_app::test_positive",
                    "--test", "wztest_app::test_missing", fail=True)
        with tempfile.NamedTemporaryFile(dir=self.root / "src", suffix=".wz") as newer:
            message = self.invoke("normal/program", "--source", newer.name, fail=True)
            self.assertIn("newer than program", message)

    def test_missing_gdb_request(self):
        result = subprocess.run([GDB, "-nx", "-q", "-batch",
                                 "-iex", "set auto-load off",
                                 "-iex", "set debuginfod enabled off",
                                 "-x", TOOL.parent / "gdb/coverage.py"],
                                cwd=self.root, text=True, capture_output=True, timeout=15)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("missing coverage request", result.stderr)
        self.assertEqual(result.stdout, "")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--gdb", default="gdb")
    args = parser.parse_args()
    COMPILER, GDB = args.compiler.resolve(strict=True), args.gdb
    unittest.main(argv=[sys.argv[0]], verbosity=2)
