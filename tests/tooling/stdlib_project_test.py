"""Compile and run a standard-library API fixture."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("mode", choices=("native-o0", "native-o2"))
    parser.add_argument("--libxml")
    parser.add_argument("--source-make", action="store_true")
    parser.add_argument("--panic", help="expected Native Panic reason")
    parser.add_argument("--expect-panic")
    args = parser.parse_args()
    env = dict(os.environ)
    if args.libxml and Path(args.libxml).is_dir():
        env["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, (
            str(Path(args.libxml).resolve()), env.get("LD_LIBRARY_PATH"),
        )))
    with tempfile.TemporaryDirectory(prefix="woozy-stdlib-") as temporary:
        out = Path(temporary) / "result"
        command = [args.compiler.resolve(), "build", "--project", args.manifest.resolve(),
                   "--backend", "native", "--out-dir", out]
        command.extend(("--opt", args.mode[-1]))
        if args.source_make:
            command.extend(("--source-make", "--jobs", "2"))
        subprocess.run(command, cwd=temporary, env=env, check=True,
                       timeout=600 if args.source_make else 180)
        run = [out / "program"]
        if args.panic:
            result = subprocess.run(run, cwd=out, env=env, text=True,
                                    capture_output=True, timeout=10)
            marker = f"LANG_NATIVE_PANIC:v1:{args.panic}:"
            if result.returncode != 101 or marker not in result.stderr:
                raise SystemExit(f"Expected {marker}; exit={result.returncode}\n{result.stderr}")
        elif args.expect_panic:
            result = subprocess.run(run, cwd=out, env=env, capture_output=True,
                                    text=True, timeout=45)
            if (result.returncode != 101 or result.stdout or
                    args.expect_panic not in result.stderr):
                raise AssertionError((run, result.returncode, result.stdout, result.stderr))
        else:
            subprocess.run(run, cwd=out, env=env, check=True, timeout=45)


if __name__ == "__main__":
    main()
