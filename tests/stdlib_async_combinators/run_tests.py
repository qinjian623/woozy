#!/usr/bin/env python3
"""Build and run std/async combinator cases through an isolated compiler stage.

The released compiler is never modified. Its bundle is copied/symlinked into a
fresh temporary prefix, and that prefix's stdlib is replaced with this
checkout's stdlib. Native builds then resolve the staged stdlib because the
compiler derives its prefix from its own executable path.

Every positive case is built at --opt 0 and --opt 2 and each binary is executed
several times so a hang or a tick-dependent race shows up as a failure.

Usage:
  python3 tests/stdlib_async_combinators/run_tests.py \
    --compiler /path/to/woozyc \
    --out /tmp/stdlib_async_combinators-evidence \
    --stage-dir /tmp/stdlib_async_combinators-stage
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[1]
DEFAULT_COMPILER = os.environ.get("WOOZYC", "")
BUNDLE_LINKS = ("toolchain", "runtime", "tools")
CHECKED_SOURCES = ("stdlib/async/combinators.wz",)


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def tree_digest(directory: Path) -> dict[str, str]:
    result: dict[str, str] = {}
    for path in sorted(directory.rglob("*")):
        if path.is_file():
            result[str(path.relative_to(directory))] = sha256_file(path)
    return result


def stage_compiler(compiler: Path, stdlib: Path, stage: Path) -> Path:
    real = compiler.resolve(strict=True)
    bundle = real.parent
    if not (bundle / "toolchain").is_dir():
        raise SystemExit(f"not a Woozy install bundle (no toolchain/): {bundle}")
    if stage.exists() and any(stage.iterdir()):
        raise SystemExit(f"stage directory must be new or empty: {stage}")

    stage_bundle = stage / "opt" / bundle.name
    stage_bin = stage / "bin"
    stage_bundle.mkdir(parents=True, exist_ok=True)
    stage_bin.mkdir(parents=True, exist_ok=True)

    shutil.copy2(real, stage_bundle / "woozyc")
    for name in BUNDLE_LINKS:
        source = bundle / name
        if source.exists():
            os.symlink(source, stage_bundle / name)
    shutil.copytree(stdlib, stage_bundle / "stdlib")

    staged = stage_bin / "woozyc"
    os.symlink(stage_bundle / "woozyc", staged)
    return staged


def command_text(command: list[str]) -> str:
    return " ".join(command)


def run_command(
    command: list[str], timeout: float, cwd: Path
) -> tuple[int, bool, str, str]:
    process = subprocess.Popen(
        command,
        cwd=cwd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        start_new_session=True,
    )
    timed_out = False
    try:
        stdout, stderr = process.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        timed_out = True
        try:
            os.killpg(process.pid, 9)
        except ProcessLookupError:
            pass
        stdout, stderr = process.communicate()
    return process.returncode, timed_out, stdout, stderr


def check_stdout(case: dict, stdout: str) -> list[str]:
    problems: list[str] = []
    if "stdout" in case and stdout != case["stdout"]:
        problems.append(
            "stdout mismatch: expected %r, got %r" % (case["stdout"], stdout)
        )
    lines = stdout.splitlines()
    for expected in case.get("stdout_contains", []):
        if expected not in lines:
            problems.append(f"stdout missing line {expected!r}")
    for forbidden in case.get("stdout_absent", []):
        if forbidden in lines:
            problems.append(f"stdout contains forbidden line {forbidden!r}")
    return problems


def syntax_check(cli: Path, files: list[Path], root: Path) -> list[dict]:
    results = []
    for path in files:
        command = [str(cli), "check", "--syntax-only", str(path)]
        code, timed_out, stdout, stderr = run_command(command, 60.0, root)
        results.append(
            {
                "kind": "syntax",
                "file": str(path),
                "command": command_text(command),
                "exit": code,
                "timed_out": timed_out,
                "stdout": stdout,
                "stderr": stderr,
                "status": "passed" if code == 0 and not timed_out else "failed",
            }
        )
    return results


def run_case(
    cli: Path,
    fixture: Path,
    case: dict,
    opt: str,
    out_dir: Path,
    build_args: list[str],
    build_timeout: float,
    run_timeout: float,
    repeat: int,
) -> dict:
    name = case["name"]
    build_dir = out_dir / "builds" / f"{name}_O{opt}"
    build_command = [
        str(cli),
        "build",
        "--project",
        str(fixture / "lang.toml"),
        "--backend",
        "native",
        "--opt",
        opt,
        "--out-dir",
        str(build_dir),
        *build_args,
    ]
    result = {
        "kind": "positive",
        "case": name,
        "opt": opt,
        "build_command": command_text(build_command),
        "run_command": command_text([str(build_dir / "program")]),
        "status": "failed",
    }
    build_code, build_timeout_hit, build_stdout, build_stderr = run_command(
        build_command, build_timeout, REPO_ROOT
    )
    result.update(
        build_exit=build_code,
        build_timed_out=build_timeout_hit,
        build_stdout=build_stdout,
        build_stderr=build_stderr,
    )
    if build_timeout_hit or build_code != 0:
        result["failure"] = "build failed"
        return result

    runs = []
    problems: list[str] = []
    for attempt in range(repeat):
        run_code, run_timeout_hit, stdout, stderr = run_command(
            [str(build_dir / "program")], run_timeout, REPO_ROOT
        )
        run = {
            "attempt": attempt + 1,
            "exit": run_code,
            "timed_out": run_timeout_hit,
            "stdout": stdout,
            "stderr": stderr,
        }
        if run_timeout_hit:
            problems.append(f"run {attempt + 1} timed out")
        if run_code != 0:
            problems.append(f"run {attempt + 1} exit {run_code}, expected 0")
        for problem in check_stdout(case, stdout):
            problems.append(f"run {attempt + 1}: {problem}")
        runs.append(run)
    result["runs"] = runs
    result["repeat"] = repeat
    if problems:
        result["failure"] = "; ".join(problems)
        return result
    result["status"] = "passed"
    return result


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", default=DEFAULT_COMPILER)
    parser.add_argument("--stdlib", default=str(REPO_ROOT / "stdlib"))
    parser.add_argument("--libxml", default="")
    parser.add_argument("--fixtures", default=str(HERE / "fixtures"))
    parser.add_argument("--cases", default=str(HERE / "cases.json"))
    parser.add_argument("--out", default="")
    parser.add_argument("--stage-dir", default="")
    parser.add_argument(
        "--source-make", action="store_true",
        help="build with the self-hosted compiler and share a temporary package cache across cases",
    )
    parser.add_argument("--build-timeout", type=float, default=180.0)
    parser.add_argument("--run-timeout", type=float, default=15.0)
    parser.add_argument("--repeat", type=int, default=3)
    args = parser.parse_args()
    if not args.compiler:
        parser.error("--compiler is required (or set WOOZYC)")

    if args.source_make:
        with tempfile.TemporaryDirectory(prefix="woozy-async-combinators-cache.") as cache:
            return run_suite(args, ["--source-make", "--jobs", "2", "--cache-dir", cache])
    return run_suite(args, [])


def run_suite(args: argparse.Namespace, build_args: list[str]) -> int:
    if args.libxml:
        library_paths = [args.libxml]
        if os.environ.get("LD_LIBRARY_PATH"):
            library_paths.append(os.environ["LD_LIBRARY_PATH"])
        os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(library_paths)

    compiler = Path(args.compiler)
    stdlib = Path(args.stdlib).resolve()
    fixtures = Path(args.fixtures).resolve()
    cases = json.loads(Path(args.cases).read_text())
    out_dir = (
        Path(args.out).resolve()
        if args.out
        else Path(tempfile.mkdtemp(prefix="stdlib_async_combinators-evidence."))
    )
    stage = (
        Path(args.stage_dir).resolve()
        if args.stage_dir
        else Path(tempfile.mkdtemp(prefix="woozy-stdlib-combinators-stage."))
    )
    out_dir.mkdir(parents=True, exist_ok=True)

    installed_bundle = compiler.resolve(strict=True).parent
    compiler_sha = compiler.resolve(strict=True)
    compiler_before = sha256_file(compiler_sha)
    installed_stdlib_before = tree_digest(installed_bundle / "stdlib")

    cli = stage_compiler(compiler, stdlib, stage)
    version_code, version_timeout, version_stdout, version_stderr = run_command(
        [str(cli), "--version"], 30.0, REPO_ROOT
    )
    print(f"stage: {stage}")
    print(f"evidence: {out_dir}")
    print(f"command: {command_text([str(cli), '--version'])}")
    print(version_stdout.strip())
    if version_timeout or version_code != 0:
        print(version_stderr, file=sys.stderr)
        return 1

    checked = [REPO_ROOT / name for name in CHECKED_SOURCES]
    checked.extend(fixtures / case["name"] / "src" / "main.wz"
                   for case in cases.get("positive", []))
    results = syntax_check(cli, checked, REPO_ROOT)
    failures = 0
    for result in results:
        label = f"syntax {Path(result['file']).name}"
        if result["status"] == "passed":
            print(f"[PASS] {label}")
        else:
            failures += 1
            print(f"[FAIL] {label}: {result['stderr'].strip()}")

    for case in cases.get("positive", []):
        for opt in ("0", "2"):
            result = run_case(
                cli,
                fixtures / case["name"],
                case,
                opt,
                out_dir,
                build_args,
                args.build_timeout,
                args.run_timeout,
                args.repeat,
            )
            results.append(result)
            label = f"{case['name']} O{opt}"
            if result["status"] == "passed":
                print(f"[PASS] {label} x{args.repeat}")
            else:
                failures += 1
                print(f"[FAIL] {label}: {result['failure']}")

    compiler_after = sha256_file(compiler_sha)
    installed_stdlib_after = tree_digest(installed_bundle / "stdlib")
    preserved = (
        compiler_before == compiler_after
        and installed_stdlib_before == installed_stdlib_after
    )
    summary = {
        "schema_version": 1,
        "contract": "compiler-dev/1",
        "compiler": str(compiler),
        "compiler_sha256_before": compiler_before,
        "compiler_sha256_after": compiler_after,
        "installed_stdlib_files": len(installed_stdlib_before),
        "installed_package_preserved": preserved,
        "stage": str(stage),
        "out": str(out_dir),
        "repeat": args.repeat,
        "results": results,
        "passed": sum(1 for item in results if item["status"] == "passed"),
        "failed": failures,
    }
    (out_dir / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(
        f"summary: {summary['passed']} passed, {summary['failed']} failed, "
        f"installed package preserved={preserved}"
    )
    if not preserved:
        print("installed compiler package changed during the run", file=sys.stderr)
        return 1
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
