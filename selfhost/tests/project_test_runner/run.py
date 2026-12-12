#!/usr/bin/env python3
"""Build and run the isolated app/wzcc/projecttest tests at O0 and O2.

The project imports only compiler/wzcc/projecttest plus std/*, so the runner's
own dependency closure stays lightweight. Each opt level builds a fresh binary
and runs it with the stage0 compiler path; the binary creates real projects in
/tmp, discovers and filters tests, and builds one generated harness per call.
The captured output is checked for the expected per-test and per-suite lines so
a passing exit code cannot hide a silently skipped case.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
DEFAULT_STAGE0 = Path(
    "/home/qin/Work/language-dev-20261103/build/stage0-bundle/woozyc")
DEFAULT_TIMEOUT = 600.0


def fail(message: str) -> None:
    print(f"FAIL: {message}", file=sys.stderr)
    raise SystemExit(1)


def run(command: list[str], label: str, timeout: float,
        cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
    print("+", " ".join(command), flush=True)
    started = time.monotonic()
    try:
        result = subprocess.run(
            command, cwd=cwd, text=True, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, check=False, timeout=timeout)
    except subprocess.TimeoutExpired:
        fail(f"{label}: timed out after {timeout:g}s")
    except OSError as error:
        fail(f"{label}: {error}")
    elapsed = time.monotonic() - started
    print(f"  {label}: exit {result.returncode} in {elapsed:.1f}s", flush=True)
    return result


def expect_ok(result: subprocess.CompletedProcess[str], label: str) -> None:
    if result.returncode != 0:
        fail(f"{label}: exit {result.returncode}\nstdout:\n{result.stdout}"
             f"stderr:\n{result.stderr}")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--woozyc", default=os.environ.get("WOOZYC", str(DEFAULT_STAGE0)),
        help="stage0 compiler (default: $WOOZYC or the local bundle)")
    parser.add_argument(
        "--work-dir", default=None,
        help="output directory (default: a fresh temporary directory)")
    parser.add_argument(
        "--source-make", action="store_true",
        help="build the test program with the selfhost package compiler")
    parser.add_argument(
        "--timeout", type=float, default=DEFAULT_TIMEOUT,
        help=f"timeout in seconds for each command (default: {DEFAULT_TIMEOUT:g})")
    args = parser.parse_args(argv)
    compiler = Path(args.woozyc).expanduser().resolve()
    if not compiler.is_file():
        fail(f"woozyc compiler missing: {compiler}")
    if args.timeout <= 0:
        fail(f"--timeout must be positive, got {args.timeout:g}")
    work = (Path(args.work_dir).expanduser().resolve()
            if args.work_dir else Path(tempfile.mkdtemp(prefix="wz-project-test-")))
    work.mkdir(parents=True, exist_ok=True)
    print(f"woozyc: {compiler}")
    print(f"work-dir: {work}")
    if args.source_make:
        with tempfile.TemporaryDirectory(prefix="cache-", dir=work) as cache:
            flags = ["--source-make", "--jobs", "2", "--cache-dir", cache]
            return build_and_run(work, compiler, args.timeout, flags)
    return build_and_run(work, compiler, args.timeout, [])


def build_and_run(work: Path, compiler: Path, timeout: float,
                  build_args: list[str]) -> int:
    manifest = str(HERE / "lang.toml")

    for opt in ("0", "2"):
        out = work / f"opt{opt}"
        built = run([str(compiler), "build", "--project", manifest,
                     "--out-dir", str(out), "--opt", opt, *build_args],
                    f"build O{opt}", timeout)
        expect_ok(built, f"build O{opt}")
        program = out / "program"
        if not program.is_file():
            fail(f"O{opt}: missing {program}")
        tested = run([str(program), str(compiler)], f"tests O{opt}",
                     timeout, cwd=work)
        expect_ok(tested, f"tests O{opt}")
        stdout = tested.stdout
        stderr = tested.stderr
        if "PROJECT_TEST_RUNNER passed=" not in stdout or " failed=0" not in stdout:
            fail(f"O{opt}: missing passing summary\nstdout:\n{stdout}")
        for needle in (
                "test discovery_probe/nested::test_deep",
                "test discovery_probe::test_boom",
                '{"suites":[],"tests":["discovery_probe/nested::test_deep",'
                '"discovery_probe::test_boom","discovery_probe::test_ok",'
                '"discovery_probe::test_unit"],"matched":4,"executed":0,"error":""}',
                '{"suites":[],"tests":["discovery_probe::test_ok"],"matched":1,"executed":0,"error":""}',
                '{"suites":[],"tests":[],"matched":0,"executed":0,"error":""}',
                "test: 4 matched, 4 executed",
                "test: 0 matched, 0 executed",
                "alpha: passed",
                "beta: passed",
                "gamma: passed",
                '{"suites":[{"suite":"beta","status":"passed","exit_code":0,'
                '"output":""}],"matched":1,"executed":1,"error":""}',
                "exec_probe::test_boom: run_failed",
                "exec_probe::test_throw: run_failed",
                "exec_probe::test_control: run_failed",
                "exec_probe::test_ok: passed"):
            if needle not in stdout:
                fail(f"O{opt}: missing output {needle!r}\nstdout:\n{stdout}")
        if "SKIP" in stdout:
            fail(f"O{opt}: execution checks were skipped\nstdout:\n{stdout}")
        if stdout.count("alpha: passed") != 1:
            fail(f"O{opt}: suite filtering did not select only beta\n{stdout}")
        if stdout.count("beta: passed") != 1:
            fail(f"O{opt}: filtered suite was not run exactly once\n{stdout}")
        if stdout.count("exec_probe::test_boom: run_failed") != 1:
            fail(f"O{opt}: panic test was not reported once\n{stdout}")
        if stdout.count("exec_probe::test_throw: run_failed") != 1:
            fail(f"O{opt}: throwing test was not reported once\n{stdout}")
        if stdout.count("exec_probe::test_control: run_failed") != 1:
            fail(f"O{opt}: control-output test was not reported once\n{stdout}")
        if stdout.count("exec_probe::test_ok: passed") != 1:
            fail(f"O{opt}: passing test was not reported by the text run\n{stdout}")
        documents = []
        for line in stdout.splitlines():
            if not line.startswith("{"):
                continue
            raw_controls = [ch for ch in line if ord(ch) < 0x20]
            if raw_controls:
                fail(f"O{opt}: raw control character in JSON line\n{line!r}")
            try:
                documents.append(json.loads(line))
            except json.JSONDecodeError as error:
                fail(f"O{opt}: invalid JSON line {error}\n{line!r}")
        if not documents:
            fail(f"O{opt}: no JSON documents in test output\nstdout:\n{stdout}")
        control_row = None
        for document in documents:
            rows = document.get("tests")
            if not isinstance(rows, list):
                continue
            for row in rows:
                if (isinstance(row, dict) and
                        str(row.get("test", "")).endswith("::test_control")):
                    control_row = row
        if control_row is None:
            fail(f"O{opt}: missing test_control JSON row\nstdout:\n{stdout}")
        if control_row.get("status") != "run_failed":
            fail(f"O{opt}: test_control status {control_row.get('status')!r}")
        expected_noise = "\x1b\x07\x08\x0c\x00\x01\x1f"
        if expected_noise not in control_row.get("output", ""):
            fail(f"O{opt}: test_control JSON output lost control bytes: "
                 f"{control_row.get('output')!r}")
        if "no test projects found under tests/<suite>/lang.toml" not in stderr:
            fail(f"O{opt}: missing no-tests error\nstderr:\n{stderr}")
        if "LANG_NATIVE_PANIC:v1:vec-index:" not in stderr:
            fail(f"O{opt}: panic record was not captured\nstderr:\n{stderr}")
        print(f"PASS: project test runner O{opt}")
    print("PASS: project test runner discovery, listing, suites and "
          "panic-isolated execution at O0 and O2")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
