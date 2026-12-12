#!/usr/bin/env python3
"""Build and run the selfhost project_lint suite using --source-make."""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent


def validate_lint_json(document: object) -> None:
    """Validate the lint report nested in the test envelope."""
    if not isinstance(document, dict):
        raise SystemExit("lint_json is not a JSON object")
    if document.get("schema_version") != 1:
        raise SystemExit("lint_json schema_version is not 1")
    if document.get("ok") is not True:
        raise SystemExit("lint_json ok is not true")
    if document.get("warning_count") != 1:
        raise SystemExit("lint_json warning_count is not 1")
    if document.get("error_count") != 0:
        raise SystemExit("lint_json error_count is not 0")
    findings = document.get("findings")
    if not isinstance(findings, list) or len(findings) != 1:
        raise SystemExit("lint_json findings is not a single-item array")
    finding = findings[0]
    expected = {
        "rule": "unused-local",
        "severity": "warning",
        "path": "module0/0.wz",
        "line": 3,
        "column": 9,
    }
    for key, value in expected.items():
        if finding.get(key) != value:
            raise SystemExit(
                f"lint_json finding {key} is {finding.get(key)!r}, expected {value!r}"
            )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--opt", choices=("0", "2"), action="append",
                        help="optimization level(s) to run (default: 0 and 2)")
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 4))
    parser.add_argument("--libxml")
    args = parser.parse_args()

    compiler = args.compiler.resolve()
    manifest = (HERE / "lang.toml").resolve()
    opts = args.opt or ["0", "2"]

    env = dict(os.environ)
    if args.libxml and Path(args.libxml).is_dir():
        env["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, (
            str(Path(args.libxml).resolve()), env.get("LD_LIBRARY_PATH"),
        )))
    with tempfile.TemporaryDirectory(prefix="woozy-project-lint-") as temporary:
        temp = Path(temporary)
        for opt in opts:
            out_dir = temp / f"out-o{opt}"
            cache_dir = temp / f"cache-o{opt}"
            build_cmd = [
                str(compiler), "build",
                "--project", str(manifest),
                "--backend", "native",
                "--opt", opt,
                "--source-make", "--jobs", str(max(1, args.jobs)),
                "--cache-dir", str(cache_dir),
                "--out-dir", str(out_dir),
                "--format", "json",
            ]
            subprocess.run(build_cmd, cwd=temporary, env=env, check=True,
                           timeout=240, capture_output=True, text=True)
            program = out_dir / "program"
            result = subprocess.run([str(program)], cwd=out_dir, env=env,
                                    text=True, capture_output=True, timeout=60)
            if result.returncode != 0:
                raise SystemExit(
                    f"project_lint O{opt} failed (exit={result.returncode})\n"
                    f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}"
                )
            try:
                report = json.loads(result.stdout)
            except json.JSONDecodeError as error:
                raise SystemExit(
                    f"project_lint O{opt} printed invalid JSON: {error}\n"
                    f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}"
                )
            if report.get("failures") != 0:
                raise SystemExit(
                    f"project_lint O{opt} reported failures: "
                    f"{report.get('failed')}"
                )
            if not isinstance(report.get("checks"), int) or report["checks"] <= 0:
                raise SystemExit(
                    f"project_lint O{opt} missing checks\n"
                    f"stdout:\n{result.stdout}"
                )
            validate_lint_json(report.get("lint_json"))
            print(f"PASS: project_lint O{opt}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
