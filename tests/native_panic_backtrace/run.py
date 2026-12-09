#!/usr/bin/env python3
"""End-to-end check for the opt-in Native Panic backtrace.

The compiler bundle is never modified. This runner stages a copy in a
temporary directory, rebuilds liblang_native_runtime.a from the repository's
runtime/native sources with the exact freestanding flags used by
runtime/native/archives.cmake, and then builds the fixture at --opt 0 and
--opt 2 against that archive.

Checks:
  * panic.o/start.o have no libc undefined symbols (raw syscalls only);
  * WOOZY_BACKTRACE unset/empty/0 keeps the historical panic line byte for
    byte and prints no backtrace;
  * WOOZY_BACKTRACE=1/full prints the panic line, the v1 header and 16-digit
    lowercase hex frames, with at least two frames at O0 and one at O2;
  * a standalone harness linking only panic.o (no start.o) still reads the
    environment through /proc/self/environ and survives an unmapped frame
    pointer.
"""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
FIXTURE = HERE / "fixture" / "lang.toml"

PANIC_LINE = re.compile(
    rb"LANG_NATIVE_PANIC:v1:vec-index:[0-9]+:[0-9]+:[0-9]+\n")
BACKTRACE_HEADER = b"LANG_NATIVE_BACKTRACE:v1:\n"
FRAME_LINE = re.compile(rb"  #([0-9]+) 0x([0-9a-f]{16})\n")

LIBC_SYMBOLS = {
    "getenv", "secure_getenv", "environ", "backtrace", "backtrace_symbols",
    "dladdr", "dl_iterate_phdr", "malloc", "calloc", "realloc", "free",
    "printf", "fprintf", "snprintf", "sprintf", "strlen", "strcmp",
    "strncmp", "strcpy", "strcat", "abort", "exit", "_exit", "puts",
    "fputs", "fwrite", "fopen", "open", "openat", "read", "write", "close",
    "msync", "mincore", "sysconf", "pipe2", "process_vm_readv",
    "vm_read_overwrite",
}
RESOLVED_ELSEWHERE = {"main", "_GLOBAL_OFFSET_TABLE_"}

RUNTIME_FLAGS = [
    "-std=c++20",
    "-O2",
    "-fPIC",
    "-ffreestanding",
    "-fno-builtin",
    "-fno-exceptions",
    "-fno-rtti",
    "-fno-sanitize=all",
    "-fno-builtin-memcpy",
    "-fno-builtin-memset",
    "-fno-builtin-memmove",
]


class Failure(Exception):
    pass


def require(condition, message):
    if not condition:
        raise Failure(message)


def run(command, *, cwd, env, timeout, label):
    try:
        completed = subprocess.run(command, cwd=cwd, env=env,
                                   capture_output=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        raise Failure(f"{label}: timed out after {timeout}s")
    except OSError as error:
        raise Failure(f"{label}: cannot execute {command[0]}: {error}")
    return completed


def run_checked(command, *, cwd, env, timeout, label):
    completed = run(command, cwd=cwd, env=env, timeout=timeout, label=label)
    if completed.returncode != 0:
        raise Failure(
            f"{label}: exit {completed.returncode}\n"
            f"stdout:\n{completed.stdout.decode(errors='replace')}"
            f"stderr:\n{completed.stderr.decode(errors='replace')}")
    return completed


def link_or_copy(source, destination):
    try:
        os.symlink(source.resolve(), destination,
                   target_is_directory=source.is_dir())
    except OSError:
        if source.is_dir():
            shutil.copytree(source, destination)
        else:
            shutil.copy2(source, destination)


def stage_bundle(compiler, work):
    source = compiler.parent
    bundle = work / "bundle"
    bundle.mkdir()
    shutil.copy2(compiler, bundle / "woozyc")
    for name in ("toolchain", "stdlib", "release-metadata"):
        entry = source / name
        if entry.exists() or entry.is_symlink():
            link_or_copy(entry, bundle / name)
    runtime_source = source / "runtime"
    runtime_target = bundle / "runtime"
    runtime_target.mkdir()
    if runtime_source.is_dir():
        for entry in runtime_source.iterdir():
            if entry.name == "liblang_native_runtime.a":
                continue
            link_or_copy(entry, runtime_target / entry.name)
    return bundle


def compiler_environment(bundle):
    environment = os.environ.copy()
    library = bundle / "toolchain" / "lib"
    if library.is_dir():
        parts = [str(library)]
        if environment.get("LD_LIBRARY_PATH"):
            parts.append(environment["LD_LIBRARY_PATH"])
        environment["LD_LIBRARY_PATH"] = os.pathsep.join(parts)
    return environment


def runtime_sources():
    manifest = (ROOT / "runtime/native/archives.cmake").read_text()
    block = re.search(
        r"add_library\(lang_native_runtime STATIC(.*?)\)",
        manifest, re.S)
    require(block is not None,
            "runtime/native/archives.cmake: cannot find the native archive")
    sources = re.findall(
        r"\$\{_LANG_RUNTIME_ROOT\}/([^)\s]+\.cpp)", block.group(1))
    require(sources, "runtime/native/archives.cmake: no native sources found")
    return sources


def choose_compiler(explicit):
    candidates = []
    if explicit:
        candidates.append(explicit)
    if os.environ.get("CXX"):
        candidates.append(os.environ["CXX"])
    candidates.extend(["clang++", "g++", "c++"])
    for candidate in candidates:
        resolved = shutil.which(candidate) if not os.path.isabs(candidate) else candidate
        if resolved and Path(resolved).is_file():
            return str(Path(resolved).resolve())
    raise Failure("no C++ compiler found; pass --cxx or set CXX")


def compile_runtime(work, bundle, cxx):
    objects = work / "objects"
    objects.mkdir()
    flags = list(RUNTIME_FLAGS)
    if "clang" not in Path(cxx).name:
        flags.append("-fno-tree-loop-distribute-patterns")
    flags.extend(["-I", str(ROOT / "runtime/native")])
    object_paths = []
    for relative in runtime_sources():
        source = ROOT / relative
        require(source.is_file(), f"missing runtime source: {source}")
        target = objects / (source.name + ".o")
        run_checked([cxx, *flags, "-c", str(source), "-o", str(target)],
                    cwd=work, env=os.environ, timeout=180,
                    label=f"compile {relative}")
        object_paths.append(str(target))
    ar = shutil.which("ar") or shutil.which("llvm-ar")
    require(ar is not None, "no ar/llvm-ar tool found")
    archive = bundle / "runtime" / "liblang_native_runtime.a"
    run_checked([ar, "rcs", str(archive), *object_paths], cwd=work,
                env=os.environ, timeout=120, label="archive runtime")
    return objects, archive


def nm_symbols(nm, path, *, defined):
    command = [nm, "--format=posix"]
    command.append("--defined-only" if defined else "--undefined-only")
    command.append(str(path))
    completed = run_checked(command, cwd=path.parent, env=os.environ,
                            timeout=60, label=f"nm {path.name}")
    symbols = []
    for line in completed.stdout.decode(errors="replace").splitlines():
        parts = line.split()
        if len(parts) < 2:
            continue
        symbols.append((parts[0], parts[1]))
    return symbols


def check_no_libc(objects, archive):
    nm = shutil.which("nm") or shutil.which("llvm-nm")
    require(nm is not None, "no nm/llvm-nm tool found")
    panic_object = objects / "panic.cpp.o"
    start_object = objects / "start.cpp.o"
    require(panic_object.is_file(), f"missing {panic_object}")
    require(start_object.is_file(), f"missing {start_object}")

    defined = {name for name, _kind in nm_symbols(nm, archive, defined=True)}
    for label, path in (("panic.o", panic_object), ("start.o", start_object)):
        undefined = nm_symbols(nm, path, defined=False)
        for name, kind in undefined:
            require(name not in LIBC_SYMBOLS,
                    f"{label}: libc symbol {name!r} is undefined")
            if kind in ("w", "v"):
                continue
            require(name in defined or name in RESOLVED_ELSEWHERE,
                    f"{label}: unresolved non-weak symbol {name!r}")

    panic_undefined = dict(nm_symbols(nm, panic_object, defined=False))
    require(panic_undefined.get("lang_native_startup_envp") in ("w", "v"),
            "panic.o must reference lang_native_startup_envp weakly")
    require("lang_native_startup_envp" in defined,
            "start.o must define lang_native_startup_envp")
    print("PASS: panic.o/start.o have no libc undefined symbols", flush=True)


def build_fixture(bundle, work, environment, opt):
    out = work / f"native-o{opt}"
    run_checked([str(bundle / "woozyc"), "build", "--project", str(FIXTURE),
                 "--backend", "native", "--opt", str(opt),
                 "--out-dir", str(out)],
                cwd=work, env=environment, timeout=240,
                label=f"build O{opt}")
    program = out / "program"
    require(program.is_file(), f"build O{opt}: missing {program}")
    print(f"PASS: built fixture at O{opt}", flush=True)
    return program


def check_panic_only(result, label):
    require(result.returncode == 101,
            f"{label}: exit {result.returncode}, want 101")
    require(result.stdout == b"", f"{label}: unexpected stdout {result.stdout!r}")
    require(PANIC_LINE.fullmatch(result.stderr) is not None,
            f"{label}: stderr is not exactly the panic record:\n"
            f"{result.stderr!r}")
    require(b"LANG_NATIVE_BACKTRACE" not in result.stderr,
            f"{label}: backtrace emitted without an opt-in value")


def check_backtrace(result, label, minimum_frames):
    require(result.returncode == 101,
            f"{label}: exit {result.returncode}, want 101")
    require(result.stdout == b"",
            f"{label}: unexpected stdout {result.stdout!r}")
    lines = result.stderr.splitlines(keepends=True)
    require(len(lines) >= 2, f"{label}: missing backtrace header")
    require(PANIC_LINE.fullmatch(lines[0]) is not None,
            f"{label}: first line is not the panic record:\n{lines[0]!r}")
    require(lines[1] == BACKTRACE_HEADER,
            f"{label}: second line is not the v1 header:\n{lines[1]!r}")
    frames = []
    for line in lines[2:]:
        match = FRAME_LINE.fullmatch(line)
        require(match is not None,
                f"{label}: malformed frame line {line!r}")
        frames.append((int(match.group(1)), int(match.group(2), 16)))
    for expected, (index, pc) in enumerate(frames):
        require(index == expected,
                f"{label}: frame index {index}, want {expected}")
        require(pc != 0, f"{label}: frame #{index} is zero")
    require(len(frames) >= minimum_frames,
            f"{label}: {len(frames)} frame(s), want at least {minimum_frames}")
    print(f"PASS: {label}: {len(frames)} backtrace frame(s)", flush=True)


def run_fixture_scenarios(program, work, base_environment, opt, timeout):
    minimum = 2 if opt == 0 else 1
    scenarios = [
        ("unset", None, False),
        ("empty", "", False),
        ("zero", "0", False),
        ("one", "1", True),
        ("full", "full", True),
    ]
    for name, value, enabled in scenarios:
        environment = base_environment.copy()
        environment.pop("WOOZY_BACKTRACE", None)
        if value is not None:
            environment["WOOZY_BACKTRACE"] = value
        label = f"O{opt} WOOZY_BACKTRACE={name}"
        result = run([str(program)], cwd=work, env=environment,
                     timeout=timeout, label=label)
        if enabled:
            check_backtrace(result, label, minimum)
        else:
            check_panic_only(result, label)


def compile_standalone(work, cxx):
    out = work / "standalone"
    out.mkdir()
    flags = list(RUNTIME_FLAGS)
    if "clang" not in Path(cxx).name:
        flags.append("-fno-tree-loop-distribute-patterns")
    flags.extend(["-I", str(ROOT / "runtime/native")])
    panic_object = out / "panic.o"
    run_checked([cxx, *flags, "-DLANG_NATIVE_PANIC_TESTING", "-c",
                 str(ROOT / "runtime/native/panic.cpp"), "-o",
                 str(panic_object)],
                cwd=out, env=os.environ, timeout=180,
                label="compile standalone panic.o")
    executable = out / "standalone_test"
    run_checked([cxx, "-std=c++20", "-O0", "-fno-omit-frame-pointer",
                 str(HERE / "standalone_test.cpp"), str(panic_object),
                 "-o", str(executable)],
                cwd=out, env=os.environ, timeout=180,
                label="link standalone panic harness")
    return executable


def check_standalone(exe, work, base_environment, timeout):
    # No start.o in this link, so the environment must come from
    # /proc/self/environ.
    for name, value, enabled in (
            ("unset", None, False),
            ("empty", "", False),
            ("zero", "0", False),
            ("one", "1", True),
            ("full", "full", True)):
        environment = base_environment.copy()
        environment.pop("WOOZY_BACKTRACE", None)
        if value is not None:
            environment["WOOZY_BACKTRACE"] = value
        label = f"standalone nested WOOZY_BACKTRACE={name}"
        result = run([str(exe), "nested"], cwd=work, env=environment,
                     timeout=timeout, label=label)
        if enabled:
            check_backtrace(result, label, 2)
        else:
            check_panic_only(result, label)

    for name, value in (("unset", None), ("one", "1")):
        environment = base_environment.copy()
        environment.pop("WOOZY_BACKTRACE", None)
        if value is not None:
            environment["WOOZY_BACKTRACE"] = value
        label = f"standalone bogus-frame WOOZY_BACKTRACE={name}"
        result = run([str(exe), "bogus"], cwd=work, env=environment,
                     timeout=timeout, label=label)
        if value is None:
            check_panic_only(result, label)
        else:
            check_backtrace(result, label, 1)

    # A >512-byte earlier environment entry forces the /proc/self/environ
    # reader to find WOOZY_BACKTRACE in a later read chunk.
    environment = base_environment.copy()
    environment.pop("WOOZY_BACKTRACE", None)
    environment["PBT_PADDING"] = "A" * 600
    environment["WOOZY_BACKTRACE"] = "1"
    label = "standalone nested with >512-byte earlier environ entry"
    result = run([str(exe), "nested"], cwd=work, env=environment,
                 timeout=timeout, label=label)
    check_backtrace(result, label, 2)

    label = "standalone environ scanner cases"
    result = run([str(exe), "scanner"], cwd=work, env=base_environment,
                 timeout=timeout, label=label)
    require(result.returncode == 0,
            f"{label}: exit {result.returncode}: "
            f"{result.stderr.decode(errors='replace')}")
    print("PASS: environ scanner handles partial prefixes and chunk boundaries",
          flush=True)

    if sys.platform.startswith("linux"):
        for name, value in (("unset", None), ("one", "1")):
            environment = base_environment.copy()
            environment.pop("WOOZY_BACKTRACE", None)
            if value is not None:
                environment["WOOZY_BACKTRACE"] = value
            label = f"standalone PROT_NONE guard-frame WOOZY_BACKTRACE={name}"
            result = run([str(exe), "guard"], cwd=work, env=environment,
                         timeout=timeout, label=label)
            if value is None:
                check_panic_only(result, label)
            else:
                check_backtrace(result, label, 1)

    label = "standalone frame/page/safe-read probe (including PROT_NONE)"
    result = run([str(exe), "probe"], cwd=work, env=base_environment,
                 timeout=timeout, label=label)
    require(result.returncode == 0,
            f"{label}: exit {result.returncode}: "
            f"{result.stderr.decode(errors='replace')}")
    print("PASS: standalone panic.o harness (no start.o) survived every check",
          flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, required=True,
                        help="woozyc selfhost compiler bundle entry point")
    parser.add_argument("--cxx", help="C++ compiler for the runtime archive")
    parser.add_argument("--out", type=Path,
                        help="empty persistent workspace instead of a temp dir")
    parser.add_argument("--timeout", type=float, default=15.0,
                        help="per-program execution timeout (seconds)")
    args = parser.parse_args()

    compiler = args.compiler.resolve()
    require(compiler.is_file(), f"missing compiler: {compiler}")
    cxx = choose_compiler(args.cxx)

    temporary = None
    if args.out is not None:
        work = args.out.resolve()
        work.mkdir(parents=True, exist_ok=True)
        require(not any(work.iterdir()), f"work directory is not empty: {work}")
    else:
        temporary = tempfile.TemporaryDirectory(
            prefix="woozy-native-panic-backtrace-")
        work = Path(temporary.name)

    try:
        bundle = stage_bundle(compiler, work)
        environment = compiler_environment(bundle)
        objects, archive = compile_runtime(work, bundle, cxx)
        check_no_libc(objects, archive)
        base_environment = os.environ.copy()
        base_environment.pop("WOOZY_BACKTRACE", None)
        for opt in (0, 2):
            program = build_fixture(bundle, work, environment, opt)
            run_fixture_scenarios(program, work, base_environment, opt,
                                  args.timeout)
        standalone = compile_standalone(work, cxx)
        check_standalone(standalone, work, base_environment, args.timeout)
    except Failure as error:
        print(f"FAIL: {error}", file=sys.stderr)
        if args.out is not None:
            print(f"workspace kept at {work}", file=sys.stderr)
        return 1
    finally:
        if temporary is not None:
            temporary.cleanup()

    print("native_panic_backtrace: passed O0/O2 and standalone scenarios",
          flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
