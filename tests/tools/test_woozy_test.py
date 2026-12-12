"""Test discovery, exact reruns and reports for tools/woozy_test.py."""

import argparse
import contextlib
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import woozy_test


COMPILER = None
SOURCE = '''package app;
import "std/os" as sys;
func main() {}
pub func test_ok() {}
pub func test_again() throws sys.Error { throw sys.Error.System(2,0); }
'''


def project(root, name, text):
    (root / "src").mkdir(parents=True)
    (root / "lang.toml").write_text(
        f'schema_version=1\n[package]\nname="{name}"\nsource_root="src"\n'
        'entry="app"\n[build]\nbackend="native"\nword_bits=64\n')
    path = root / "src/main.wz"
    path.write_text(text)
    return path


class Reports(unittest.TestCase):
    def test_substring_groups(self):
        a, b, c = ("suite", "short"), ("suite", "short_long"), ("test", "app::test_short")
        self.assertEqual(woozy_test.plan({a, b, c}, "", {a, b, c}),
                         [("short", {a, b, c})])
        with self.assertRaisesRegex(ValueError, "ambiguous"):
            woozy_test.plan({a, b, c}, "", {a, b})
        with self.assertRaisesRegex(ValueError, "no longer"):
            woozy_test.plan({a}, "", {b})

    def test_reject_incomplete_and_duplicate_results(self):
        row = {"test": "f", "status": "passed", "exit_code": 0, "output": ""}
        legacy = {"tests": [row], "error": ""}
        self.assertEqual(woozy_test.unpack(legacy), {("test", "f"): row})
        for fields in ({"matched": 1}, {"matched": 1, "executed": 0},
                       {"matched": 2, "executed": 1}, {"tests": [row, row]},
                       {"tests": [{**row, "exit_code": 1}]}, {"error": "discovery failed"}):
            with self.subTest(fields=fields), self.assertRaises(ValueError):
                woozy_test.unpack({**legacy, **fields})

    def test_xml_controls(self):
        row = {"suite": "a&b", "status": "io_failed", "exit_code": 2, "output": "\0<&>"}
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            with contextlib.redirect_stderr(io.StringIO()), contextlib.redirect_stdout(io.StringIO()):
                woozy_test.write_reports(root / "out", root / "lang.toml", "0",
                                         {("suite", "a&b"): row})
            xml = ET.parse(root / "out/junit.xml")
            self.assertEqual(xml.find("testcase/error").text, "\ufffd<&>")
            self.assertEqual(json.loads((root / "out/results.json").read_text())["suites"], [row])

    def test_real_project(self):
        if not COMPILER:
            self.skipTest("requires --compiler")
        with tempfile.TemporaryDirectory(prefix="woozy-rerun-") as temp:
            root = Path(temp)
            source = project(root, "sample", SOURCE)
            suite = project(root / "tests/demo", "demo", "package app; func main() { missing(); }")

            def invoke(directory, *args, code=0):
                result = subprocess.run([sys.executable, "-B", woozy_test.__file__,
                                         "--compiler", COMPILER, "--project", "lang.toml",
                                         "--out-dir", directory, *args],
                                        cwd=root, capture_output=True, text=True, timeout=150)
                self.assertEqual(result.returncode, code, result.stdout + result.stderr)
                return result.stderr

            invoke("first", code=1)
            first = root / "first/results.json"
            data = json.loads(first.read_text())
            self.assertEqual((data["matched"], data["executed"]), (3, 2))
            self.assertEqual(data["suites"][0]["status"], "build_failed")
            xml = ET.parse(root / "first/junit.xml").getroot()
            self.assertEqual((xml.get("tests"), xml.get("failures"), xml.get("errors")),
                             ("3", "1", "1"))
            self.assertIn("missing", xml.find("testcase/error").text)
            self.assertEqual(xml.find("testcase/failure").get("type"), "run_failed")
            self.assertIn("already exists", invoke("first", code=2))
            self.assertIn("no tests", invoke("empty", "--filter", "none", code=2))
            self.assertFalse((root / "empty").exists())
            source.write_text(SOURCE + "\npub func test_again_extra() {}")
            self.assertIn("ambiguous", invoke("next", "--rerun-failed", first, code=2))
            source.write_text(SOURCE.replace("test_again", "test_different"))
            self.assertIn("no longer", invoke("next", "--rerun-failed", first, code=2))
            # The prior pass now fails. Rerunning it would give the wrong result.
            source.write_text(SOURCE.replace("test_ok", "test_again", 1)
                              .replace("test_again() throws", "test_ok() throws"))
            suite.write_text("package app; func main() {}")
            invoke("next", "--rerun-failed", first)
            second = root / "next/results.json"
            data = json.loads(second.read_text())
            self.assertEqual((data["matched"], data["executed"]), (2, 2))
            self.assertEqual([item["test"] for item in data["tests"]], ["sample::test_again"])
            self.assertEqual(data["suites"][0]["suite"], "demo")
            self.assertIn("no previous", invoke("third", "--rerun-failed", second, code=2))
            self.assertFalse((root / "third").exists())


if __name__ == "__main__":
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--compiler", type=Path)
    opts, rest = parser.parse_known_args()
    if opts.compiler:
        COMPILER = opts.compiler.resolve(strict=True)
    unittest.main(argv=[sys.argv[0], *rest])
