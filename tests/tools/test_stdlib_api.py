"""Exercise the stdlib API checker against a real native doc catalog."""

import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
TOOL = ROOT / "tools/stdlib_api.py"
COMPILER = None
SOURCE = '''package sample;
import "std/os" as sys;
pub struct Item[T] { pub value T; hidden i64; }
pub enum State { Ready; Failed(code i32); }
pub trait Label { func label(value Self) string; }
impl Label for bool { func label(value Self) string { return "ok"; } }
pub const LIMIT i32 = 1;
pub async func send[T](item Item[T], count i32) string throws sys.Error { return "ok"; }
pub func expire() {}
'''


class StdlibAPI(unittest.TestCase):
    def setUp(self):
        if COMPILER is None:
            self.skipTest("requires a compiler with doc --format json")
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.src = self.root / "stdlib/sample/api.wz"
        self.src.parent.mkdir(parents=True)
        self.src.write_text(SOURCE)
        self.baseline = self.root / "api.json"

    def cli(self, *args, code=0):
        proc = subprocess.run([sys.executable, "-B", TOOL, "--compiler", COMPILER, *args],
                              capture_output=True, text=True, timeout=140)
        self.assertEqual(proc.returncode, code, proc.stderr + proc.stdout)
        return proc

    def save(self):
        self.cli("--stdlib", self.root / "stdlib", "--write", self.baseline)
        return json.loads(self.baseline.read_text())["modules"]["std/sample"]

    def compare(self, code=0):
        return self.cli("--stdlib", self.root / "stdlib", "--baseline", self.baseline,
                        code=code)

    def test_current_native_stdlib(self):
        result = self.cli()
        self.assertEqual(result.stdout, "")
        self.assertEqual(result.stderr, "")

    def test_public_members_and_changes(self):
        entries = self.save()
        self.assertEqual(entries["Label.label"], "func label(value Self) string")
        self.assertEqual(entries["Label[bool]"], "impl Label for bool")
        self.assertEqual(entries["Item.value"], "value T")
        self.assertNotIn("Item.hidden", entries)
        self.assertEqual(entries["State.Failed"], "Failed(code i32)")
        self.assertEqual(entries["LIMIT"], "pub const LIMIT i32")
        self.assertIn("pub async func send", entries["send"])
        self.assertIn("throws std/os.Error", entries["send"])
        self.src.write_text(SOURCE.replace("pub value T", "value T")
                            .replace("code i32", "code i64")
                            .replace("pub async func", "pub func")
                            .replace("pub func expire", "pub func fresh"))
        lines = self.compare(code=1).stdout.splitlines()
        self.assertEqual([line.split(":")[0] for line in lines], [
            "removed std/sample.Item.value", "changed std/sample.State.Failed",
            "removed std/sample.expire", "added std/sample.fresh", "changed std/sample.send"])
        self.assertIn("Failed(code i32) -> Failed(code i64)", lines[1])

    def test_internal_edits_comments_aliases_and_file_moves(self):
        self.save()
        edited = (SOURCE.replace("sys", "os").replace(" as os", "")
                  .replace("item Item[T], count", "item /* field */ Item [ T ], // count\n count")
                  .replace("hidden i64", "private_value string")
                  .replace('return "ok";', 'return "/* \\" //";')
                  .replace("pub struct", "// Summary\npub struct"))
        edited += '''
trait Hidden { func f(value Self) i32; }
impl Hidden for i32 { func f(value Self) i32 { return value; } }
func internal() string { return `// documentation /* pub func fake() {}`; }
'''
        self.src.write_text(edited)
        self.src.rename(self.src.with_name("renamed.wz"))
        self.assertEqual(self.compare().stdout, "")

    def test_retargeting_import_changes_signature(self):
        self.save()
        self.src.write_text(SOURCE.replace("std/os", "std/text"))
        line = self.compare(code=1).stdout
        self.assertIn("changed std/sample.send:", line)
        self.assertIn("std/text.Error", line)

    def test_invalid_baseline_is_an_error(self):
        self.baseline.write_text('{"schema_version":1,"modules":{"std/sample":[]}}')
        self.assertIn("invalid API manifest", self.compare(code=2).stderr)
        self.baseline.write_text('{"schema_version":1,"modules":{},"modules":{}}')
        self.assertIn("duplicate key", self.compare(code=2).stderr)

    def test_diagnostics_duplicate_names_and_existing_output(self):
        self.save()
        original = self.baseline.read_bytes()
        self.cli("--stdlib", self.root / "stdlib", "--write", self.baseline, code=2)
        self.assertEqual(self.baseline.read_bytes(), original)
        self.src.write_text(SOURCE + "\npub func broken(")
        self.assertIn("sample/api.wz", self.compare(code=2).stderr)
        self.src.write_text(SOURCE + "\npub func expire() {}")
        self.assertIn("duplicate API name", self.compare(code=2).stderr)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--compiler", default="woozyc")
    options, rest = parser.parse_known_args()
    COMPILER = options.compiler
    unittest.main(argv=[sys.argv[0], *rest])
