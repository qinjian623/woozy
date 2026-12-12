"""Verify private impl declarations in a source-make dependency."""

import argparse
from pathlib import Path
import subprocess
import tempfile


def check(compiler):
    with tempfile.TemporaryDirectory(prefix="woozy-private-trait-") as directory:
        root = Path(directory)
        (root / "src/lib").mkdir(parents=True)
        (root / "lang.toml").write_text(
            'schema_version = 1\n[package]\nname = "private_trait"\n'
            'source_root = "src"\nentry = "app"\n'
            '[build]\nbackend = "native"\nword_bits = 64\n'
        )
        (root / "src/lib/value.wz").write_text("""package lib;
trait Read { func read(value Self) i32; }
impl Read for i32 { func read(value Self) i32 { return value; } }
trait First[T] { func first(value Self) T; }
impl[T] First[T] for Vec[T] { func first(value Self) T { return value[0]; } }
trait Choose { func choose[T](value Self, item T) T; }
impl Choose for i32 { func choose[T](value Self, item T) T { return item; } }
func get[T Read](value T) i32 { return value.read(); }
pub func relay[T](ignored T) i32 { return i32(42).read(); }
pub func answer() i32 { return get(i32(42)); }
""")
        main = root / "src/main.wz"
        main.write_text("""package app;
import "app/lib" as lib;
func main() i32 { return lib.answer() - 42; }
""")
        # The first build needs only declarations. The second also instantiates
        # a public template whose body calls a private method in its own module.
        original = main.read_text()
        for expression in ("lib.answer()", "lib.relay(i32(1))"):
            main.write_text(original.replace("lib.answer()", expression))
            subprocess.run([compiler, "check", "--project", "lang.toml"],
                           cwd=root, check=True, timeout=30)
            subprocess.run([compiler, "build", "--project", "lang.toml",
                            "--source-make", "--out-dir", "out"],
                           cwd=root, check=True, timeout=60)
            subprocess.run([root / "out/program"], cwd=root, check=True, timeout=10)

        # The declaration used to verify the impl must remain private.
        main.write_text(original.replace("lib.answer()", "lib.answer().read()"))
        result = subprocess.run([compiler, "check", "--project", "lang.toml"],
                                cwd=root, capture_output=True, text=True, timeout=30)
        assert result.returncode == 1 and 'E_PRIVATE_ACCESS' in result.stderr, result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    check(parser.parse_args().cli.resolve())
