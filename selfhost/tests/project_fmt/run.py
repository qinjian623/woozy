#!/usr/bin/env python3
"""Build and run the selfhost project_fmt test suite."""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--opt", choices=("0", "2"), action="append",
                        help="optimization level(s) to run (default: 0 and 2)")
    parser.add_argument("--libxml")
    parser.add_argument("--source-make", action="store_true",
                        help="use a private package cache for the self-hosted compiler")
    args = parser.parse_args()

    compiler = args.compiler.resolve()
    manifest = (HERE / "lang.toml").resolve()
    opts = args.opt or ["0", "2"]

    env = dict(os.environ)
    if args.libxml and Path(args.libxml).is_dir():
        env["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, (
            str(Path(args.libxml).resolve()), env.get("LD_LIBRARY_PATH"),
        )))

    with tempfile.TemporaryDirectory(prefix="woozy-project-fmt-") as temporary:
        temp = Path(temporary)
        for opt in opts:
            out_dir = temp / f"out-o{opt}"
            build_cmd = [
                str(compiler), "build",
                "--project", str(manifest),
                "--backend", "native",
                "--opt", opt,
                "--out-dir", str(out_dir),
            ]
            if args.source_make:
                build_cmd.extend(["--source-make", "--jobs", "2", "--cache-dir", str(temp / "cache")])
            subprocess.run(build_cmd, cwd=temporary, env=env, check=True, timeout=420)
            program = out_dir / "program"
            result = subprocess.run([str(program), str(compiler)], cwd=out_dir,
                                    env=env, text=True, capture_output=True, timeout=120)
            if result.returncode != 0:
                raise SystemExit(
                    f"project_fmt O{opt} failed (exit={result.returncode})\n"
                    f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}"
                )
            if "PROJECT_FMT passed=" not in result.stdout or " failed=0\n" not in result.stdout:
                raise SystemExit(
                    f"project_fmt O{opt} missing expected pass summary\n"
                    f"stdout:\n{result.stdout}"
                )
            caps_lines = [line for line in result.stdout.splitlines()
                          if line.startswith("CAPABILITIES\t")]
            if len(caps_lines) != 1:
                raise SystemExit(f"project_fmt O{opt} missing CAPABILITIES JSON line")
            parsed = json.loads(caps_lines[0].split("\t", 1)[1])
            if parsed.get("schema_version") != 1:
                raise SystemExit(f"project_fmt O{opt} unexpected capabilities schema")
            print(f"PASS: project_fmt O{opt}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
