"""Compare source make and ordinary builds across package, async and C calls."""

import argparse
import json
from pathlib import Path
import platform
import subprocess
import tempfile


MANIFEST = """schema_version = 1
[package]
name = "source_make"
source_root = "src"
entry = "app"
[build]
backend = "native"
word_bits = 64
"""
HOSTED = """[build.native]
runtime = "hosted"
[dependencies.libc]
kind = "native"
binding = "libc.json"
libraries = []
library_dirs = []
"""


def write_binding(root):
    target = "arm64-apple-darwin" if platform.system() == "Darwin" else "x86_64-linux-gnu"
    binding = {
        "schema_version": 2, "contract": "compiler-dev/1", "abi": "c",
        "target": target, "requires_hosted": True,
        "modules": [{"logical_path": "libc/libc", "provider": "native_library", "library": ""}],
        "types": [{"id": "libc.OwnedBytes", "module": "libc/libc", "name": "OwnedBytes",
                   "kind": "resource", "release_symbol": "free"}],
        "callables": [{
            "id": "libc.abs", "module": "libc/libc", "name": "abs", "symbol": "abs",
            "parameters": [{"name": "value", "type": "i32"}], "result": {"type": "i32", "ownership": "value"},
        }, {
            "id": "libc.malloc", "module": "libc/libc", "name": "malloc", "symbol": "malloc",
            "parameters": [{"name": "size", "type": "usize"}],
            "result": {"type": "libc.OwnedBytes", "ownership": "owned", "release_symbol": "free"},
        }],
    }
    (root / "libc.json").write_text(json.dumps(binding))


def check(compiler, root):
    (root / "src/lib").mkdir(parents=True)
    manifest = root / "lang.toml"
    manifest.write_text(MANIFEST)
    main = root / "src/main.wz"
    lib = root / "src/lib/lib.wz"
    output = root / "out"

    def build(opt, *flags, expected=0):
        command = [compiler, "build", "--project", manifest, "--opt", str(opt),
                   "--out-dir", output, *flags]
        print(" ".join(map(str, command)), flush=True)
        subprocess.run(command, cwd=root, check=True, timeout=180)
        run = subprocess.run([output / "program"], cwd=root, timeout=10)
        if run.returncode != expected:
            raise AssertionError((command, run.returncode, expected))

    main.write_text("""package app;
import "app/lib" as lib;
async func main() i32 { return await lib.answer(); }
""")
    lib.write_text("""package lib;
import "std/async" as tasks;
pub async func answer() i32 {
    await tasks.sleep(1);
    return 23;
}
""")
    make = ("--source-make", "--jobs", "3", "--cache-dir", str(root / "cache"))
    build(0, expected=23)
    build(0, *make, "-g", expected=23)
    build(2, *make, expected=23)
    lib.write_text(lib.read_text().replace("return 23;", "return 31;"))
    build(2, *make, expected=31)

    # Two users of the same concrete async instance must share its entry point.
    shared = root / "src/shared"
    shared.mkdir()
    (shared / "shared.wz").write_text("""package shared;
pub async func identity[T](x T) T { return x; }
""")
    main.write_text("""package app;
import "app/lib" as lib;
import "app/shared" as shared;
async func main() i32 {
    let result = await lib.answer();
    return await shared.identity(result);
}
""")
    lib.write_text("""package lib;
import "app/shared" as shared;
pub async func answer() i32 { return await shared.identity(i32(17)); }
""")
    build(0, *make, expected=17)

    # Two packages use the same C declaration. Both wrappers must link,
    # including after changing just one caller with the same cache directory.
    manifest.write_text(MANIFEST + HOSTED)
    write_binding(root)
    main.write_text("""package app;
import "app/lib" as lib;
import "libc/libc" as libc;
func main() i32 { return libc.abs(lib.answer()) + libc.abs(-2); }
""")
    lib.write_text("""package lib;
import "libc/libc" as libc;
pub func answer() i32 { return -libc.abs(-37); }
""")
    build(0, expected=39)
    for opt in (0, 2):
        build(opt, *make, expected=39)
    lib.write_text(lib.read_text().replace("-37", "-19"))
    build(2, *make, expected=21)

    # Only the dependency calls C. The importer still has to release its result.
    main.write_text("""package app;
import "app/lib" as lib;
func main() i32 { let buffer = lib.allocate(); return 0; }
""")
    lib.write_text("""package lib;
import "libc/libc" as libc;
pub func allocate() libc.OwnedBytes { return libc.malloc(32); }
""")
    build(0)
    build(0, *make)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="woozy-source-make-") as directory:
        check(args.cli.resolve(), Path(directory))
