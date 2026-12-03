#!/usr/bin/env python3
"""Contract tests for the private Box cell Wz port.

The real production modules (model, types, hir, system, signature) are copied
from the worktree under test into a temporary project, checked with the stage-0
seed, built at O0 and O2 and executed. The program verifies operation 263/264/
265 registry identity, the appended TypeKind, intern arity and the signature
builder's acceptance and rejection paths.

This harness does not build a Wz compiler and does not claim self-hosting. The
stage-1 fixture suite is selfhost/tests/box_cell/run_fixtures.py.
"""

from __future__ import annotations

import argparse
import os
import pathlib
import shutil
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parents[2]
DEFAULT_STAGE0 = ROOT / "build" / "woozy-stdlib-native" / "woozyc"
DEFAULT_WORK = ROOT / "build" / "box-cell-contract-tests"
DEFAULT_TIMEOUT = 1800.0
MODULES = ("model", "types", "hir", "system", "signature", "valueops")
REQUIRED = (
    "type-kind BoxCell 31",
    "intern BoxCell[i32] ok",
    "reject BoxCell[]",
    "reject BoxCell[A,B]",
    "registry op.263 owner=std/box arity=1",
    "registry op.264 owner=std/box arity=1",
    "registry op.265 owner=std/box arity=1",
    "signature op.263 ok",
    "signature op.264 ok",
    "signature op.265 ok",
    "reject new without std/box module",
    "reject new without element type",
    "reject new with two element types",
    "weak Box[i32] target",
    "weak Box[Link] target",
    "classify BoxCell[i32] runtime-handle/drop",
    "classify BoxCell[Link] runtime-handle/drop",
    "PASS box-cell contract",
)


def fail(message: str) -> None:
    print(f"FAIL: {message}", file=sys.stderr)
    raise SystemExit(1)


def parse_args(argv: list[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--woozyc", default=str(DEFAULT_STAGE0),
                        help=f"stage0 compiler (default: {DEFAULT_STAGE0})")
    parser.add_argument("--work-dir", default=str(DEFAULT_WORK),
                        help=f"output/copy directory (default: {DEFAULT_WORK})")
    parser.add_argument("--toolchain-root", default=os.environ.get(
        "WOOZY_TOOLCHAIN_ROOT", str(ROOT.parent / "toolchains")))
    parser.add_argument("--timeout", type=float, default=DEFAULT_TIMEOUT)
    return parser.parse_args(argv)


def environment(args: argparse.Namespace) -> dict[str, str]:
    env = dict(os.environ)
    parts: list[str] = []
    root = args.toolchain_root.strip()
    if root:
        parts.append(f"{root}/llvm-22.1.8/lib")
        parts.append(f"{root}/libxml2-legacy-2.13.9/usr/lib")
    previous = env.get("LD_LIBRARY_PATH")
    if previous:
        parts.append(previous)
    if parts:
        env["LD_LIBRARY_PATH"] = ":".join(parts)
    if root:
        env.setdefault("WOOZY_LLVM_BIN", f"{root}/llvm-22.1.8/bin")
    return env


def run(command: list[str], label: str, cwd: pathlib.Path,
        timeout: float, env: dict[str, str]) -> subprocess.CompletedProcess[str]:
    print("+", " ".join(command), flush=True)
    try:
        return subprocess.run(command, cwd=cwd, env=env, text=True,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              check=False, timeout=timeout)
    except subprocess.TimeoutExpired:
        fail(f"{label}: timed out after {timeout:g}s")
    except OSError as error:
        fail(f"{label}: {error}")


def expect_ok(result: subprocess.CompletedProcess[str], label: str) -> None:
    if result.returncode != 0:
        fail(f"{label}: exit {result.returncode}\nstdout:\n{result.stdout}"
             f"stderr:\n{result.stderr}")
    print(f"PASS: {label}")


def copy_modules(project: pathlib.Path) -> None:
    for name in MODULES:
        source = ROOT / "selfhost" / "src" / "wzcc" / name
        if not source.is_dir():
            fail(f"missing production module directory: {source}")
        destination = project / "src" / "wzcc" / name
        destination.parent.mkdir(parents=True, exist_ok=True)
        if destination.exists():
            shutil.rmtree(destination)
        shutil.copytree(source, destination)
    (project / "src").mkdir(parents=True, exist_ok=True)
    shutil.copy2(HERE / "main.wz", project / "src" / "main.wz")
    shutil.copy2(HERE / "lang.toml", project / "lang.toml")


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    if args.timeout <= 0:
        fail("--timeout must be positive")
    stage0 = pathlib.Path(args.woozyc).expanduser().resolve()
    if not stage0.is_file():
        fail(f"stage0 compiler missing: {stage0}")
    work = pathlib.Path(args.work_dir).expanduser().resolve()
    project = work / "project"
    if project.exists():
        shutil.rmtree(project)
    project.mkdir(parents=True)
    env = environment(args)
    print(f"stage0: {stage0}")
    print(f"work-dir: {work}")

    copy_modules(project)
    manifest = str(project / "lang.toml")
    checked = run([str(stage0), "check", "--project", manifest,
                   "--backend", "native"], "stage0 check", work, args.timeout, env)
    expect_ok(checked, "stage0 check")

    logs = work / "logs"
    logs.mkdir(parents=True, exist_ok=True)
    for opt in ("0", "2"):
        out = work / f"opt{opt}"
        if out.exists():
            shutil.rmtree(out)
        built = run([str(stage0), "build", "--project", manifest,
                     "--backend", "native", "--opt", opt,
                     "--out-dir", str(out)], f"build O{opt}", work,
                    args.timeout, env)
        expect_ok(built, f"build O{opt}")
        program = out / "program"
        if not program.is_file():
            fail(f"O{opt}: missing {program}")
        actual = run([str(program)], f"run O{opt}", work, args.timeout, env)
        expect_ok(actual, f"run O{opt}")
        (logs / f"contract-O{opt}.out").write_text(actual.stdout)
        (logs / f"contract-O{opt}.err").write_text(actual.stderr)
        if actual.stderr.strip():
            fail(f"O{opt}: program wrote to stderr:\n{actual.stderr}")
        missing = [line for line in REQUIRED if line not in actual.stdout]
        if missing:
            fail(f"O{opt}: missing contract lines: {missing}")
        if "FAIL " in actual.stdout:
            fail(f"O{opt}: program reported a failed expectation")
        print(f"PASS: O{opt} contract output ({len(actual.stdout.splitlines())} lines)")

    print("PASS: box cell Wz contract (check, O0, O2)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
