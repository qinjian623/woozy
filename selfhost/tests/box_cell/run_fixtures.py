#!/usr/bin/env python3
"""End-to-end Wz-compiler tests for the private Box cell port.

This harness builds one stage-1 compiler from the modified selfhost sources with
the stage-0 seed, then uses that Wz binary to check, build and execute real Wz
fixture modules against a bundle with the production standard library.
The frozen candidate runtime archive supplies the shared box_cell ABI.

The harness does not run a multi-stage bootstrap and does not compare stage-2
and stage-3 binaries; those remain not_run/optional. It records each command,
exit status, object symbol/relocation evidence and program output under the
work directory.
"""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import shutil
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parents[2]
DEFAULT_STAGE0 = ROOT / "build" / "woozy-stdlib-native" / "woozyc"
DEFAULT_WORK = ROOT / "build" / "box-cell-wz-fixtures"
DEFAULT_TIMEOUT = 7200.0
POSITIVE = ("compact_values", "indexed_update", "managed_fallback", "recursive_gc",
            "weak_lifecycle", "empty_payload", "threaded", "foreign_fallback")
NEGATIVE = {
    "private_type": "E_PRIVATE_ACCESS",
    "private_field": "E_PRIVATE_ACCESS",
    "private_constructor": "E_PRIVATE_ACCESS",
    "no_extra_api": "E_NAME_NOT_FOUND",
}
# Static symbol expectations for the compact/fallback split.
SYMBOLS = {
    "compact_values": {"present": ("lang_box_cell_new_v1",),
                       "absent": ("lang_vec_at_v1", "lang_vec_set_v1")},
    "indexed_update": {"present": ("lang_box_cell_new_v1",), "absent": ()},
    "managed_fallback": {"present": ("lang_box_cell_new_v1",
                                     "lang_vec_at_v1", "lang_vec_set_v1"),
                         "absent": ()},
    "recursive_gc": {"present": ("lang_vec_new_v1", "lang_vec_set_v1"),
                     "absent": ("lang_box_cell_new_v1",)},
    "weak_lifecycle": {"present": ("lang_vec_at_v1", "lang_vec_set_v1"),
                       "absent": ("lang_box_cell_new_v1",)},
    "empty_payload": {"present": ("lang_vec_new_v1",),
                      "absent": ("lang_box_cell_new_v1",)},
    "threaded": {"present": ("lang_box_cell_new_v1", "lang_thread_spawn_v1"),
                 "absent": ()},
    "foreign_fallback": {"present": ("lang_vec_new_v1", "lang_vec_at_v1", "lang_vec_set_v1"),
                         "absent": ("lang_box_cell_new_v1",)},
}
MARKER = "lang_box_cell_single_thread_inline_v1"


def fail(message: str) -> None:
    print(f"FAIL: {message}", file=sys.stderr)
    raise SystemExit(1)


def parse_args(argv: list[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--woozyc", default=str(DEFAULT_STAGE0),
                        help="stage-0 seed compiler")
    parser.add_argument("--runtime-lib", required=True,
                        help="directory with candidate liblang_native_runtime.a")
    parser.add_argument("--stdlib", default=str(ROOT / "stdlib"),
                        help="stdlib source tree copied into the stage-1 bundle")
    parser.add_argument("--work-dir", default=str(DEFAULT_WORK))
    parser.add_argument("--toolchain-root", default=os.environ.get(
        "WOOZY_TOOLCHAIN_ROOT", str(ROOT.parent / "toolchains")))
    parser.add_argument("--timeout", type=float, default=DEFAULT_TIMEOUT)
    parser.add_argument("--skip-stage1-build", action="store_true",
                        help="reuse an existing bundle/woozyc")
    return parser.parse_args(argv)


def environment(args: argparse.Namespace) -> dict[str, str]:
    env = dict(os.environ)
    parts: list[str] = []
    root = args.toolchain_root.strip()
    if root:
        parts.append(f"{root}/llvm-22.1.8/lib")
        parts.append(f"{root}/libxml2-legacy-2.13.9/usr/lib")
        env.setdefault("WOOZY_LLVM_BIN", f"{root}/llvm-22.1.8/bin")
    previous = env.get("LD_LIBRARY_PATH")
    if previous:
        parts.append(previous)
    if parts:
        env["LD_LIBRARY_PATH"] = ":".join(parts)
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


def prepare_bundle(args: argparse.Namespace, work: pathlib.Path,
                   bundle: pathlib.Path) -> pathlib.Path:
    build = work / "stage1-build"
    if build.exists():
        shutil.rmtree(build)
    build.mkdir(parents=True)
    stage0_check = run([args.woozyc, "check", "--project",
                        str(ROOT / "selfhost" / "lang.toml"),
                        "--backend", "native"], "stage0 check selfhost",
                       work, args.timeout, environment(args))
    expect_ok(stage0_check, "stage0 check selfhost")
    stage0_build = run([args.woozyc, "build", "--project",
                        str(ROOT / "selfhost" / "lang.toml"),
                        "--backend", "native", "--opt", "0", "--package-objects",
                        "--out-dir", str(build)], "stage0 build stage1",
                       work, args.timeout, environment(args))
    expect_ok(stage0_build, "stage0 build stage1")
    binary = build / "program"
    if not binary.is_file():
        fail(f"stage1 build did not produce {binary}")
    bundle.mkdir(parents=True, exist_ok=True)
    compiler = bundle / "woozyc"
    shutil.copy2(binary, compiler)
    compiler.chmod(0o755)

    stdlib = bundle / "stdlib"
    if stdlib.exists():
        shutil.rmtree(stdlib)
    shutil.copytree(args.stdlib, stdlib)

    runtime = bundle / "runtime"
    runtime.mkdir(exist_ok=True)
    for name in ("liblang_native_runtime.a", "liblang_hosted_runtime.a"):
        source = pathlib.Path(args.runtime_lib) / name
        if not source.is_file():
            fail(f"candidate runtime archive missing: {source}")
        shutil.copy2(source, runtime / name)
    return compiler


def object_symbols(path: pathlib.Path) -> str:
    result = subprocess.run(["nm", str(path)], text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            check=False)
    if result.returncode != 0:
        fail(f"nm failed for {path}: {result.stdout}")
    return result.stdout


def prepare_foreign_fixture(fixture: pathlib.Path, work: pathlib.Path,
                            timeout: float, env: dict[str, str]) -> pathlib.Path:
    shared = ROOT / "tests" / "native" / "c_ffi"
    staged = work / "foreign-fixture"
    project = staged / "projects" / fixture.name
    shutil.copytree(fixture, project, dirs_exist_ok=True)
    bindings = staged / "bindings"
    bindings.mkdir(exist_ok=True)
    shutil.copy2(shared / "bindings" / "fixture.json", bindings)
    build = staged / ".build"
    build.mkdir(exist_ok=True)
    obj = build / "ffi_fixture.o"
    archive = build / "libffi_fixture.a"
    llvm_bin = env.get("WOOZY_LLVM_BIN")
    clang = str(pathlib.Path(llvm_bin) / "clang") if llvm_bin else "clang"
    compiled = run([clang, "-O2", "-fPIC", "-c", str(shared / "fixture" / "ffi_fixture.c"),
                    "-o", str(obj)], "compile C fixture", work, timeout, env)
    expect_ok(compiled, "compile C fixture")
    archive.unlink(missing_ok=True)
    archived = run(["ar", "rcs", str(archive), str(obj)], "archive C fixture",
                   work, timeout, env)
    expect_ok(archived, "archive C fixture")
    return project


def object_relocations(path: pathlib.Path) -> str:
    result = subprocess.run(["readelf", "-rW", str(path)], text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            check=False)
    if result.returncode != 0:
        fail(f"readelf failed for {path}: {result.stdout}")
    return result.stdout


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    if args.timeout <= 0:
        fail("--timeout must be positive")
    stage0 = pathlib.Path(args.woozyc).expanduser().resolve()
    if not stage0.is_file():
        fail(f"stage0 compiler missing: {stage0}")
    work = pathlib.Path(args.work_dir).expanduser().resolve()
    work.mkdir(parents=True, exist_ok=True)
    bundle = work / "bundle"
    logs = work / "logs"
    logs.mkdir(exist_ok=True)
    env = environment(args)
    report: dict[str, object] = {"protocol": "woozy-selfhost-box-cell-fixtures/1",
                                 "stage0": str(stage0),
                                 "runtime_lib": str(args.runtime_lib),
                                 "cases": {}}
    print(f"stage0: {stage0}")
    print(f"work-dir: {work}")

    if args.skip_stage1_build:
        compiler = bundle / "woozyc"
        if not compiler.is_file():
            fail(f"--skip-stage1-build requires {compiler}")
    else:
        compiler = prepare_bundle(args, work, bundle)
    (logs / "stage1-woozyc").write_bytes(compiler.read_bytes())
    (logs / "stage1-version.txt").write_text(
        run([str(compiler), "--version"], "stage1 version", work,
            args.timeout, env).stdout)

    for name in POSITIVE:
        fixture = HERE / "fixtures" / name
        if name == "foreign_fallback":
            fixture = prepare_foreign_fixture(fixture, work, args.timeout, env)
        manifest = fixture / "lang.toml"
        case: dict[str, object] = {"kind": "positive"}
        checked = run([str(compiler), "check", "--project", str(manifest),
                       "--backend", "native"], f"{name} check", work,
                      args.timeout, env)
        expect_ok(checked, f"{name} check")
        (logs / f"{name}-check.out").write_text(checked.stdout + checked.stderr)
        for opt in ("0", "2"):
            out = work / f"{name}-O{opt}"
            if out.exists():
                shutil.rmtree(out)
            built = run([str(compiler), "build", "--project", str(manifest),
                         "--backend", "native", "--opt", opt,
                         "--out-dir", str(out)], f"{name} build O{opt}",
                        work, args.timeout, env)
            expect_ok(built, f"{name} build O{opt}")
            program = out / "program"
            if not program.is_file():
                fail(f"{name} O{opt}: missing program")
            actual = run([str(program)], f"{name} run O{opt}", work,
                         args.timeout, env)
            expect_ok(actual, f"{name} run O{opt}")
            (logs / f"{name}-O{opt}.out").write_text(actual.stdout)
            (logs / f"{name}-O{opt}.err").write_text(actual.stderr)
            if actual.stderr.strip():
                fail(f"{name} O{opt}: program wrote to stderr:\n{actual.stderr}")
            case[f"O{opt}_exit"] = actual.returncode
            case[f"O{opt}_stdout"] = actual.stdout

            obj = out / "program.o"
            if not obj.is_file():
                fail(f"{name} O{opt}: missing program.o")
            symbols = object_symbols(obj)
            relocations = object_relocations(obj)
            (logs / f"{name}-O{opt}.nm").write_text(symbols)
            (logs / f"{name}-O{opt}.readelf").write_text(relocations)
            expectation = SYMBOLS[name]
            for symbol in expectation["present"]:
                if symbol not in symbols:
                    fail(f"{name} O{opt}: expected symbol {symbol} missing")
            for symbol in expectation["absent"]:
                if symbol in symbols:
                    fail(f"{name} O{opt}: unexpected symbol {symbol} present")
            case[f"O{opt}_marker_relocation"] = MARKER in relocations
        if name == "compact_values":
            if not case.get("O2_marker_relocation"):
                fail("compact_values O2: missing single-thread Box marker")
            if case.get("O0_marker_relocation"):
                fail("compact_values O0: inline Box RC must stay disabled")
        if name == "threaded":
            if case.get("O2_marker_relocation"):
                fail("threaded O2: inline Box RC must stay disabled")
        report["cases"][name] = case

    for name, code in NEGATIVE.items():
        fixture = HERE / "fixtures" / name
        manifest = fixture / "lang.toml"
        checked = run([str(compiler), "check", "--project", str(manifest),
                       "--backend", "native"], f"{name} check", work,
                      args.timeout, env)
        (logs / f"{name}-check.out").write_text(checked.stdout + checked.stderr)
        combined = checked.stdout + checked.stderr
        if checked.returncode == 0:
            fail(f"{name}: expected rejection, check succeeded")
        if code not in combined:
            fail(f"{name}: expected diagnostic {code}\n{combined}")
        print(f"PASS: {name} rejected with {code}")
        report["cases"][name] = {"kind": "negative", "diagnostic": code,
                                 "exit": checked.returncode}

    (work / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print("PASS: Box cell Wz stage-1 fixtures (check, O0, O2)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
