#!/usr/bin/env python3
"""Differential tests for app/wzcc/foreign and app/wzcc/signature.

The C++ oracle is built from the stage-0 tree first and run; the real Wz
modules are then checked and built by stage0 at O0 and O2 in a copied project
and their output must be byte-identical to the oracle.  Production modules are
copied from the repository at run time; this directory stores no module copy.

Defaults are relative to the repository root.  A verifier can pass an absolute
--woozyc, --cxx, --lib-dir, --include-dir, --src-dir or --work-dir.  Stage-0
runtime libraries are taken from WOOZY_TOOLCHAIN_ROOT when it is set, or from
--ld-path.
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
DEFAULT_WORK = ROOT / "build" / "foreign-signature-tests"
DEFAULT_TIMEOUT = 1800.0
MODULES = ("model", "types", "hir", "system", "foreign", "signature")
ORACLE_LIBS = ("liblang_hir.a", "liblang_modules.a", "liblang_frontend.a",
               "liblang_driver_process.a")
# The operations added after the original 426 cases also get explicit
# signature checks in the C++ and Wz registries. ID 230 was retired.
EXPECTED_OPERATION_IDS = tuple(range(230)) + tuple(range(231, 263)) + (266, 267) + tuple(range(270, 283))
EXPECTED_OPERATIONS = len(EXPECTED_OPERATION_IDS)
NEW_OPERATIONS = tuple(operation for operation in EXPECTED_OPERATION_IDS
                       if operation >= 213)
# Signatures made only of compiler builtins need no standard type module.
NO_MODULE_OPERATIONS = frozenset({215, 220, 222, 223, 224, 225, 226,
                                  227, 228, 229, 231, 232, 233, 234,
                                  235, 236, 237, 238, 239, 240, 241,
                                  242, 243, 244, 245, 247, 248, 250, 251, 252, 253, 255, 256, 258, 259, 270, 271, 272, 273, 274, 276, 277, 278, 279, 280, 281})
EXPECTED_OWNER_ARITY = {
    213: ("std/os", 0), 214: ("std/os", 0), 215: ("std/os", 0),
    216: ("std/os", 0), 217: ("std/os", 0), 218: ("std/os", 0),
    219: ("std/os", 0), 220: ("std/os", 0), 221: ("std/os", 0),
    222: ("std/async", 2), 223: ("std/async", 4), 224: ("std/async", 2),
    225: ("std/async", 0), 226: ("std/async", 2),
    258: ("std/heap", 1), 259: ("std/hash", 0),
    260: ("std/net", 0), 261: ("std/net", 0), 262: ("std/net", 0),
    266: ("std/text", 0), 267: ("std/vec", 1),
    270: ("std/text", 0), 271: ("std/text", 0),
    272: ("std/text", 0), 273: ("std/time", 0),
    274: ("std/vec", 1), 275: ("std/vec", 1),
    276: ("std/tls", 0), 277: ("std/tls", 0),
    278: ("std/http", 0), 279: ("std/http", 0), 280: ("std/text", 0), 281: ("std/deque", 1), 282: ("std/net", 0),
}


def fail(message: str) -> None:
    print(f"FAIL: {message}", file=sys.stderr)
    raise SystemExit(1)


def parse_args(argv: list[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--woozyc", default=str(DEFAULT_STAGE0),
                        help=f"stage0 compiler (default: {DEFAULT_STAGE0})")
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"),
                        help="C++ compiler for the oracle (default: $CXX or c++)")
    parser.add_argument("--lib-dir", default=None,
                        help="directory with stage-0 static libraries "
                             "(default: the directory containing --woozyc)")
    parser.add_argument("--include-dir", default=str(ROOT / "include"),
                        help=f"C++ include directory (default: {ROOT / 'include'})")
    parser.add_argument("--src-dir", default=str(ROOT / "src"),
                        help=f"C++ source header directory (default: {ROOT / 'src'})")
    parser.add_argument("--work-dir", default=str(DEFAULT_WORK),
                        help=f"output/copy directory (default: {DEFAULT_WORK})")
    parser.add_argument("--toolchain-root", default=os.environ.get(
        "WOOZY_TOOLCHAIN_ROOT", str(ROOT.parent / "toolchains")),
        help="toolchain root with llvm-*/lib and libxml2-*/usr/lib "
             "(default: $WOOZY_TOOLCHAIN_ROOT or ../toolchains)")
    parser.add_argument("--ld-path", default="",
                        help="extra colon-separated stage0 runtime library "
                             "directories")
    parser.add_argument("--timeout", type=float, default=DEFAULT_TIMEOUT,
                        help=f"timeout per command (default: {DEFAULT_TIMEOUT:g}s)")
    return parser.parse_args(argv)


def environment(args: argparse.Namespace) -> dict[str, str]:
    env = dict(os.environ)
    parts: list[str] = []
    root = args.toolchain_root.strip()
    if root:
        parts.append(f"{root}/llvm-22.1.8/lib")
        parts.append(f"{root}/libxml2-legacy-2.13.9/usr/lib")
    if args.ld_path.strip():
        parts.extend(part for part in args.ld_path.split(":") if part)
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


def check_pure_sources() -> None:
    """The ported modules may import only app/wzcc and std modules."""
    for name in MODULES:
        directory = ROOT / "selfhost" / "src" / "wzcc" / name
        for source in sorted(directory.glob("*.wz")):
            text_value = source.read_text(encoding="utf-8")
            for line in text_value.splitlines():
                stripped = line.strip()
                if not stripped.startswith("import "):
                    continue
                path = stripped[len("import "):].split(" as ")[0].strip()
                path = path.strip('"')
                if not (path.startswith("app/wzcc/") or path.startswith("std/")):
                    fail(f"{source}: forbidden import {path!r}")
            for marker in ("woozyc", "lang_native_helper", "dlopen", "dlsym"):
                if marker in text_value:
                    fail(f"{source}: forbidden host/frontend marker {marker!r}")


def build_oracle(args: argparse.Namespace, work: pathlib.Path,
                 env: dict[str, str]) -> pathlib.Path:
    lib_dir = pathlib.Path(args.lib_dir).expanduser().resolve() \
        if args.lib_dir else pathlib.Path(args.woozyc).expanduser().resolve().parent
    include_dir = pathlib.Path(args.include_dir).expanduser().resolve()
    src_dir = pathlib.Path(args.src_dir).expanduser().resolve()
    source = HERE / "oracle.cpp"
    for required in (include_dir / "lang" / "hir" / "hir.hpp",
                     src_dir / "hir" / "foreign.hpp",
                     source):
        if not required.is_file():
            fail(f"missing oracle input: {required}")
    missing = [name for name in ORACLE_LIBS if not (lib_dir / name).is_file()]
    if missing:
        fail(f"oracle libraries not found in {lib_dir}: {', '.join(missing)} "
             "(pass --lib-dir)")
    binary = work / "bin" / "oracle"
    binary.parent.mkdir(parents=True, exist_ok=True)
    command = [args.cxx, "-std=c++20", "-O2", "-I", str(include_dir), "-I",
               str(src_dir), str(source)]
    command += [str(lib_dir / name) for name in ORACLE_LIBS]
    command += ["-ljson-c", "-ltomlplusplus", "-lgmpxx", "-lgmp", "-lm",
                "-o", str(binary)]
    result = run(command, "oracle build", work, args.timeout, env)
    (work / "logs").mkdir(parents=True, exist_ok=True)
    (work / "logs" / "oracle-build.stdout").write_text(result.stdout)
    (work / "logs" / "oracle-build.stderr").write_text(result.stderr)
    expect_ok(result, "oracle build")
    return binary


def validate_registry_entries() -> None:
    """Check both registries carry the expected new signatures and identities."""
    header = (ROOT / "include/lang/hir/system_operation.hpp").read_text(
        encoding="utf-8")
    system = (ROOT / "selfhost/src/wzcc/system/system.wz").read_text(
        encoding="utf-8")
    expected_header = {
        213: ('{SystemOperation::fs_stat_bytes, "__woozy_os_stat_bytes", '
              '"Result[std/os.FileInfo,i32]", {"Vec[u8]"}, 1},'),
        214: ('{SystemOperation::fs_flock, "__woozy_os_flock", '
              '"Result[Unit,i32]", {"i32", "i32"}, 2},'),
        215: ('{SystemOperation::fs_executable_path, "__woozy_os_executable_path", '
              '"i64", {"Vec[u8]", "usize"}, 2},'),
        216: ('{SystemOperation::fs_openat, "__woozy_os_openat", '
              '"Result[i32,i32]", {"i32", "Vec[u8]", "i32", "u32"}, 4},'),
        217: ('{SystemOperation::fs_mkdirat, "__woozy_os_mkdirat", '
              '"Result[Unit,i32]", {"i32", "Vec[u8]", "u32"}, 3},'),
        218: ('{SystemOperation::fs_unlinkat, "__woozy_os_unlinkat", '
              '"Result[Unit,i32]", {"i32", "Vec[u8]", "i32"}, 3},'),
        219: ('{SystemOperation::fs_fstatat, "__woozy_os_fstatat", '
              '"Result[std/os.FileInfo,i32]", {"i32", "Vec[u8]", "i32"}, 3},'),
        220: ('{SystemOperation::fs_readlinkat, "__woozy_os_readlinkat_bytes", '
              '"i64", {"i32", "Vec[u8]", "Vec[u8]"}, 3},'),
        221: ('{SystemOperation::fs_symlinkat, "__woozy_os_symlinkat_bytes", '
              '"Result[Unit,i32]", {"i32", "Vec[u8]", "Vec[u8]"}, 3},'),
        222: ('{SystemOperation::async_scope_begin, '
              '"__woozy_async_scope_begin", "Unit",\n'
              '   {"Task[A,B]", "", "", ""}, 1, "std/async", 2},'),
        223: ('{SystemOperation::async_scope_add, "__woozy_async_scope_add", '
              '"Unit",\n'
              '   {"Task[A,B]", "Task[C,D]", "", ""}, 2, "std/async", 4},'),
        224: ('{SystemOperation::async_scope_activate, '
              '"__woozy_async_scope_activate",\n'
              '   "Unit", {"Task[A,B]", "", "", ""}, 1, "std/async", 2},'),
        225: ('{SystemOperation::async_scope_wait, '
              '"__woozy_async_scope_wait",\n'
              '   "Task[Unit,Unit]", {"", "", "", ""}, 0, "std/async"},'),
        226: ('{SystemOperation::async_task_status, '
              '"__woozy_async_task_status", "i32",\n'
              '   {"Task[A,B]", "", "", ""}, 1, "std/async", 2},'),
        227: ('{SystemOperation::io_vec_append_bytes, "__woozy_io_vec_append_bytes",\n'
              '   "Unit", {"Vec[u8]", "Vec[u8]", "usize", "usize"}, 4, "std/io"},'),
        228: ('{SystemOperation::unicode_text_take, "__woozy_unicode_text_take", '
              '"string", {"string", "Vec[u64]", "usize"}, 3, "std/unicode"},'),
        229: ('{SystemOperation::vec_try_move_trivial, "__woozy_vec_try_move_trivial", '
              '"bool", {"Vec[A]", "usize", "usize", "usize"}, 4, "std/vec", 1},'),
        231: ('{SystemOperation::vec_pin_begin, "__woozy_vec_pin_begin", '
              '"Unit", {"Vec[A]"}, 1, "std/vec", 1},'),
        232: ('{SystemOperation::vec_pin_end, "__woozy_vec_pin_end", '
              '"Unit", {"Vec[A]"}, 1, "std/vec", 1},'),
        233: ('{SystemOperation::text_cursor_at, "__woozy_text_cursor_at", '
              '"u64", {"string", "usize"}, 2, "std/text"},'),
        234: ('{SystemOperation::text_cursor_read, "__woozy_text_cursor_read", '
              '"u64", {"string", "u64"}, 2, "std/text"},'),
        235: ('{SystemOperation::text_cursor_slice, "__woozy_text_cursor_slice", '
              '"string", {"string", "u64", "u64"}, 3, "std/text"},'),
        236: ('{SystemOperation::text_count_rune, "__woozy_text_count_rune", '
              '"usize", {"string", "u32"}, 2, "std/text"},'),
        237: ('{SystemOperation::vec_extend_trivial, "__woozy_vec_extend_trivial", '
              '"bool", {"Vec[A]", "Vec[A]"}, 2, "std/vec", 1},'),
        238: ('{SystemOperation::vec_rotate_right_one, "__woozy_vec_rotate_right_one", '
              '"bool", {"Vec[A]", "usize", "usize"}, 3, "std/vec", 1},'),
        239: ('{SystemOperation::map_probe_requires_copy, "__woozy_map_probe_requires_copy", '
              '"bool", {"Vec[A]"}, 1, "std/map", 1},'),
        240: ('{SystemOperation::text_cursor_read_back, "__woozy_text_cursor_read_back", '
              '"u64", {"string", "u64"}, 2, "std/text"},'),
        241: ('{SystemOperation::text_compact, "__woozy_text_compact", '
              '"string", {"string"}, 1, "std/text"},'),
        242: ('{SystemOperation::num_f32_bits, "__woozy_num_f32_bits", '
              '"u32", {"f32"}, 1, "std/strconv"},'),
        243: ('{SystemOperation::num_f64_bits, "__woozy_num_f64_bits", '
              '"u64", {"f64"}, 1, "std/strconv"},'),
        244: ('{SystemOperation::math_f64_from_bits, '
              '"__woozy_math_f64_from_bits", "f64", {"u64"}, 1, "std/math"},'),
        245: ('{SystemOperation::text_cursor_compact, "__woozy_text_cursor_compact", '
              '"string", {"string", "u64", "u64"}, 3, "std/text"},'),
        246: ('{SystemOperation::text_from_bytes_range, "__woozy_text_from_bytes_range", '
              '"Result[string,i32]", {"Vec[u8]", "usize", "usize"}, 3, "std/text"},'),
        247: ('{SystemOperation::text_find_rune, "__woozy_text_find_rune", '
              '"usize", {"string", "usize", "u32"}, 3, "std/text"},'),
        248: ('{SystemOperation::text_append_utf8_range, "__woozy_text_append_utf8_range", '
              '"Unit", {"Vec[u8]", "string", "usize", "usize"}, 4, "std/text"},'),
        249: ('{SystemOperation::vec_try_clone_reserved_trivial, '
              '"__woozy_vec_try_clone_reserved_trivial", '
              '"Option[Vec[A]]", {"Vec[A]"}, 1, "std/vec", 1},'),
        250: ('{SystemOperation::text_find_byte, "__woozy_text_find_byte", '
              '"usize", {"Vec[u8]", "usize", "u8"}, 3, "std/text"},'),
        251: ('{SystemOperation::text_append_cursor_range, "__woozy_text_append_cursor_range", '
              '"Unit", {"Vec[u8]", "string", "u64", "u64"}, 4, "std/text"},'),
    }
    expected_header[252] = (
        '{SystemOperation::text_join_ranges, "__woozy_text_join_ranges", '
        '"string", {"string", "Vec[u64]", "string"}, 3, "std/text"},')
    expected_header[253] = (
        '{SystemOperation::map_swap_take, "__woozy_map_swap_take", '
        '"A", {"Vec[A]", "usize"}, 2, "std/map", 1},')
    expected_header[254] = (
        '{SystemOperation::text_classify_ascii, "__woozy_text_classify_ascii", '
        '"Option[u64]", {"string", "u32"}, 2, "std/text"},')
    expected_header[255] = (
        '{SystemOperation::text_append_doubled_ascii, "__woozy_text_append_doubled_ascii", '
        '"Unit", {"Vec[u8]", "string", "usize", "u8"}, 4, "std/text"},')
    expected_header[256] = (
        '{SystemOperation::vec_new_reserved, "__woozy_vec_new_reserved", '
        '"Vec[A]", {"usize"}, 1, "std/vec", 1},')
    expected_header[257] = (
        '{SystemOperation::text_append_unmarked_ascii, "__woozy_text_append_unmarked_ascii", '
        '"Option[u64]", {"Vec[u8]", "string", "u32"}, 3, "std/text"},')
    expected_header[258] = (
        '{SystemOperation::vec_empty_reserved_exact, "__woozy_vec_empty_reserved_exact", '
        '"Vec[A]", {"usize"}, 1, "std/heap", 1},')
    expected_header[259] = (
        '{SystemOperation::text_byte_at, "__woozy_text_byte_at", '
        '"u8", {"string", "usize"}, 2, "std/hash"},')
    expected_header[260] = (
        '{SystemOperation::net_prepare_lookup, "__woozy_net_prepare_lookup", '
        '"Result[std/net.DnsLookupPlan,i32]", {"string", "u16", "i32"}, 3, "std/net"},')
    expected_header[261] = (
        '{SystemOperation::net_dns_buffer, "__woozy_net_dns_buffer", '
        '"Result[Vec[u8],i32]", {}, 0, "std/net"},')
    expected_header[262] = (
        '{SystemOperation::net_dns_transfer, "__woozy_net_dns_transfer", '
        '"Result[usize,i32]", {"std/net.Address", "Vec[u8]", "Vec[u8]", "i64", "i32"}, 5, "std/net"},')
    expected_header[266] = (
        '{SystemOperation::text_take_bytes, "__woozy_text_take_bytes",\n'
        '   "Result[string,i64]", {"move Vec[u8]"}, 1, "std/text"},')
    expected_header[267] = (
        '{SystemOperation::vec_try_erase_trivial, "__woozy_vec_try_erase_trivial",\n'
        '   "Option[A]", {"Vec[A]", "usize"}, 2, "std/vec", 1},')
    expected_header[272] = (
        '{SystemOperation::text_find_ascii_markers, "__woozy_text_find_ascii_markers", '
        '"usize", {"string", "usize", "usize", "u32"}, 4, "std/text"},')
    expected_header[273] = (
        '{SystemOperation::text_from_packed_ascii, "__woozy_text_from_packed_ascii",\n'
        '   "string", {"u64", "u64", "u64", "u64"}, 4, "std/time"},')
    expected_header[270] = (
        '{SystemOperation::text_match_at, "__woozy_text_match_at", '
        '"bool", {"string", "usize", "string"}, 3, "std/text"},')
    expected_header[271] = (
        '{SystemOperation::text_find_byte_in_string, "__woozy_text_find_byte_in_string", '
        '"usize", {"string", "usize", "u8"}, 3, "std/text"},')
    expected_system = {
        213: ('OperationSpec(operation: 213, name: "__woozy_os_stat_bytes", '
              'result: "Result[std/os.FileInfo,i32]", parameters: ["Vec[u8]"], '
              'owner: "std/os", type_arity: 0)'),
        214: ('OperationSpec(operation: 214, name: "__woozy_os_flock", '
              'result: "Result[Unit,i32]", parameters: ["i32", "i32"], '
              'owner: "std/os", type_arity: 0)'),
        215: ('OperationSpec(operation: 215, name: "__woozy_os_executable_path", '
              'result: "i64", parameters: ["Vec[u8]", "usize"], '
              'owner: "std/os", type_arity: 0)'),
        216: ('OperationSpec(operation: 216, name: "__woozy_os_openat", '
              'result: "Result[i32,i32]", parameters: ["i32", "Vec[u8]", '
              '"i32", "u32"], owner: "std/os", type_arity: 0)'),
        217: ('OperationSpec(operation: 217, name: "__woozy_os_mkdirat", '
              'result: "Result[Unit,i32]", parameters: ["i32", "Vec[u8]", '
              '"u32"], owner: "std/os", type_arity: 0)'),
        218: ('OperationSpec(operation: 218, name: "__woozy_os_unlinkat", '
              'result: "Result[Unit,i32]", parameters: ["i32", "Vec[u8]", '
              '"i32"], owner: "std/os", type_arity: 0)'),
        219: ('OperationSpec(operation: 219, name: "__woozy_os_fstatat", '
              'result: "Result[std/os.FileInfo,i32]", parameters: ["i32", '
              '"Vec[u8]", "i32"], owner: "std/os", type_arity: 0)'),
        220: ('OperationSpec(operation: 220, name: "__woozy_os_readlinkat_bytes", '
              'result: "i64", parameters: ["i32", "Vec[u8]", "Vec[u8]"], '
              'owner: "std/os", type_arity: 0)'),
        221: ('OperationSpec(operation: 221, name: "__woozy_os_symlinkat_bytes", '
              'result: "Result[Unit,i32]", parameters: ["i32", "Vec[u8]", "Vec[u8]"], '
              'owner: "std/os", type_arity: 0)'),
        222: ('OperationSpec(operation: 222, name: "__woozy_async_scope_begin", '
              'result: "Unit", parameters: ["Task[A,B]"], owner: "std/async", '
              'type_arity: 2)'),
        223: ('OperationSpec(operation: 223, name: "__woozy_async_scope_add", '
              'result: "Unit", parameters: ["Task[A,B]", "Task[C,D]"], '
              'owner: "std/async", type_arity: 4)'),
        224: ('OperationSpec(operation: 224, name: "__woozy_async_scope_activate", '
              'result: "Unit", parameters: ["Task[A,B]"], owner: "std/async", '
              'type_arity: 2)'),
        225: ('OperationSpec(operation: 225, name: "__woozy_async_scope_wait", '
              'result: "Task[Unit,Unit]", parameters: [], owner: "std/async", '
              'type_arity: 0)'),
        226: ('OperationSpec(operation: 226, name: "__woozy_async_task_status", '
              'result: "i32", parameters: ["Task[A,B]"], owner: "std/async", '
              'type_arity: 2)'),
        227: ('OperationSpec(operation: 227, name: "__woozy_io_vec_append_bytes", '
              'result: "Unit", parameters: ["Vec[u8]", "Vec[u8]", "usize", "usize"], '
              'owner: "std/io", type_arity: 0)'),
        228: ('OperationSpec(operation: 228, name: "__woozy_unicode_text_take", '
              'result: "string", parameters: ["string", "Vec[u64]", "usize"], '
              'owner: "std/unicode", type_arity: 0)'),
        229: ('OperationSpec(operation: 229, name: "__woozy_vec_try_move_trivial", '
              'result: "bool", parameters: ["Vec[A]", "usize", "usize", "usize"], '
              'owner: "std/vec", type_arity: 1)'),
        231: ('OperationSpec(operation: 231, name: "__woozy_vec_pin_begin", '
              'result: "Unit", parameters: ["Vec[A]"], '
              'owner: "std/vec", type_arity: 1)'),
        232: ('OperationSpec(operation: 232, name: "__woozy_vec_pin_end", '
              'result: "Unit", parameters: ["Vec[A]"], '
              'owner: "std/vec", type_arity: 1)'),
        233: ('OperationSpec(operation: 233, name: "__woozy_text_cursor_at", '
              'result: "u64", parameters: ["string", "usize"], '
              'owner: "std/text", type_arity: 0)'),
        234: ('OperationSpec(operation: 234, name: "__woozy_text_cursor_read", '
              'result: "u64", parameters: ["string", "u64"], '
              'owner: "std/text", type_arity: 0)'),
        235: ('OperationSpec(operation: 235, name: "__woozy_text_cursor_slice", '
              'result: "string", parameters: ["string", "u64", "u64"], '
              'owner: "std/text", type_arity: 0)'),
        236: ('OperationSpec(operation: 236, name: "__woozy_text_count_rune", '
              'result: "usize", parameters: ["string", "u32"], '
              'owner: "std/text", type_arity: 0)'),
        237: ('OperationSpec(operation: 237, name: "__woozy_vec_extend_trivial", '
              'result: "bool", parameters: ["Vec[A]", "Vec[A]"], '
              'owner: "std/vec", type_arity: 1)'),
        238: ('OperationSpec(operation: 238, name: "__woozy_vec_rotate_right_one", '
              'result: "bool", parameters: ["Vec[A]", "usize", "usize"], '
              'owner: "std/vec", type_arity: 1)'),
        239: ('OperationSpec(operation: 239, name: "__woozy_map_probe_requires_copy", '
              'result: "bool", parameters: ["Vec[A]"], '
              'owner: "std/map", type_arity: 1)'),
        240: ('OperationSpec(operation: 240, name: "__woozy_text_cursor_read_back", '
              'result: "u64", parameters: ["string", "u64"], '
              'owner: "std/text", type_arity: 0)'),
        241: ('OperationSpec(operation: 241, name: "__woozy_text_compact", '
              'result: "string", parameters: ["string"], '
              'owner: "std/text", type_arity: 0)'),
        242: ('OperationSpec(operation: 242, name: "__woozy_num_f32_bits", '
              'result: "u32", parameters: ["f32"], '
              'owner: "std/strconv", type_arity: 0)'),
        243: ('OperationSpec(operation: 243, name: "__woozy_num_f64_bits", '
              'result: "u64", parameters: ["f64"], '
              'owner: "std/strconv", type_arity: 0)'),
        244: ('OperationSpec(operation: 244, name: "__woozy_math_f64_from_bits", '
              'result: "f64", parameters: ["u64"], '
              'owner: "std/math", type_arity: 0)'),
        245: ('OperationSpec(operation: 245, name: "__woozy_text_cursor_compact", '
              'result: "string", parameters: ["string", "u64", "u64"], '
              'owner: "std/text", type_arity: 0)'),
        246: ('OperationSpec(operation: 246, name: "__woozy_text_from_bytes_range", '
              'result: "Result[string,i32]", parameters: ["Vec[u8]", "usize", '
              '"usize"], owner: "std/text", type_arity: 0)'),
        247: ('OperationSpec(operation: 247, name: "__woozy_text_find_rune", '
              'result: "usize", parameters: ["string", "usize", "u32"], owner: "std/text", type_arity: 0)'),
        248: ('OperationSpec(operation: 248, name: "__woozy_text_append_utf8_range", '
              'result: "Unit", parameters: ["Vec[u8]", "string", "usize", "usize"], '
              'owner: "std/text", type_arity: 0)'),
        249: ('OperationSpec(operation: 249, name: "__woozy_vec_try_clone_reserved_trivial", '
              'result: "Option[Vec[A]]", parameters: ["Vec[A]"], owner: "std/vec", type_arity: 1)'),
        250: ('OperationSpec(operation: 250, name: "__woozy_text_find_byte", '
              'result: "usize", parameters: ["Vec[u8]", "usize", "u8"], owner: "std/text", type_arity: 0)'),
        251: ('OperationSpec(operation: 251, name: "__woozy_text_append_cursor_range", '
              'result: "Unit", parameters: ["Vec[u8]", "string", "u64", "u64"], '
              'owner: "std/text", type_arity: 0)'),
    }
    expected_system[252] = (
        'OperationSpec(operation: 252, name: "__woozy_text_join_ranges", '
        'result: "string", parameters: ["string", "Vec[u64]", "string"], '
        'owner: "std/text", type_arity: 0)')
    expected_system[253] = (
        'OperationSpec(operation: 253, name: "__woozy_map_swap_take", '
        'result: "A", parameters: ["Vec[A]", "usize"], owner: "std/map", type_arity: 1)')
    expected_system[254] = (
        'OperationSpec(operation: 254, name: "__woozy_text_classify_ascii", '
        'result: "Option[u64]", parameters: ["string", "u32"], '
        'owner: "std/text", type_arity: 0)')
    expected_system[255] = (
        'OperationSpec(operation: 255, name: "__woozy_text_append_doubled_ascii", '
        'result: "Unit", parameters: ["Vec[u8]", "string", "usize", "u8"], '
        'owner: "std/text", type_arity: 0)')
    expected_system[256] = (
        'OperationSpec(operation: 256, name: "__woozy_vec_new_reserved", '
        'result: "Vec[A]", parameters: ["usize"], owner: "std/vec", type_arity: 1)')
    expected_system[257] = (
        'OperationSpec(operation: 257, name: "__woozy_text_append_unmarked_ascii", '
        'result: "Option[u64]", parameters: ["Vec[u8]", "string", "u32"], '
        'owner: "std/text", type_arity: 0)')
    expected_system[258] = (
        'OperationSpec(operation: 258, name: "__woozy_vec_empty_reserved_exact", '
        'result: "Vec[A]", parameters: ["usize"], owner: "std/heap", type_arity: 1)')
    expected_system[259] = (
        'OperationSpec(operation: 259, name: "__woozy_text_byte_at", '
        'result: "u8", parameters: ["string", "usize"], '
        'owner: "std/hash", type_arity: 0)')
    expected_system[260] = (
        'OperationSpec(operation: 260, name: "__woozy_net_prepare_lookup", '
        'result: "Result[std/net.DnsLookupPlan,i32]", parameters: ["string", "u16", "i32"], '
        'owner: "std/net", type_arity: 0)')
    expected_system[261] = (
        'OperationSpec(operation: 261, name: "__woozy_net_dns_buffer", '
        'result: "Result[Vec[u8],i32]", parameters: [], owner: "std/net", type_arity: 0)')
    expected_system[262] = (
        'OperationSpec(operation: 262, name: "__woozy_net_dns_transfer", '
        'result: "Result[usize,i32]", parameters: ["std/net.Address", "Vec[u8]", '
        '"Vec[u8]", "i64", "i32"], owner: "std/net", type_arity: 0)')
    expected_system[266] = (
        'OperationSpec(operation: 266, name: "__woozy_text_take_bytes", '
        'result: "Result[string,i64]", parameters: ["move Vec[u8]"], '
        'owner: "std/text", type_arity: 0)')
    expected_system[267] = (
        'OperationSpec(operation: 267, name: "__woozy_vec_try_erase_trivial", '
        'result: "Option[A]", parameters: ["Vec[A]", "usize"], owner: "std/vec", type_arity: 1)')
    expected_system[272] = (
        'OperationSpec(operation: 272, name: "__woozy_text_find_ascii_markers", '
        'result: "usize", parameters: ["string", "usize", "usize", "u32"], owner: "std/text", type_arity: 0)')
    expected_system[273] = (
        'OperationSpec(operation: 273, name: "__woozy_text_from_packed_ascii", '
        'result: "string", parameters: ["u64", "u64", "u64", "u64"], owner: "std/time", type_arity: 0)')
    expected_system[270] = (
        'OperationSpec(operation: 270, name: "__woozy_text_match_at", '
        'result: "bool", parameters: ["string", "usize", "string"], '
        'owner: "std/text", type_arity: 0)')
    expected_system[271] = (
        'OperationSpec(operation: 271, name: "__woozy_text_find_byte_in_string", '
        'result: "usize", parameters: ["string", "usize", "u8"], '
        'owner: "std/text", type_arity: 0)')
    expected_header[274] = (
        '{SystemOperation::vec_keep_copy_effects, "__woozy_vec_keep_copy_effects",\n'
        '   "bool", {}, 0, "std/vec", 1},')
    expected_header[275] = (
        '{SystemOperation::vec_try_swap_take, "__woozy_vec_try_swap_take",\n'
        '   "Option[A]", {"Vec[A]", "usize"}, 2, "std/vec", 1},')
    expected_system[274] = (
        'OperationSpec(operation: 274, name: "__woozy_vec_keep_copy_effects", '
        'result: "bool", parameters: [], owner: "std/vec", type_arity: 1)')
    expected_system[275] = (
        'OperationSpec(operation: 275, name: "__woozy_vec_try_swap_take", '
        'result: "Option[A]", parameters: ["Vec[A]", "usize"], owner: "std/vec", type_arity: 1)')
    expected_header[276] = (
        '{SystemOperation::tls_copy_into_vec, "__woozy_tls_copy_into_vec",\n'
        '   "Unit", {"Vec[u8]", "PtrMut[u8]", "usize"}, 3, "std/tls"},')
    expected_header[277] = (
        '{SystemOperation::tls_copy_from_vec, "__woozy_tls_copy_from_vec",\n'
        '   "Unit", {"PtrMut[u8]", "Vec[u8]", "usize", "usize"}, 4, "std/tls"},')
    expected_system[276] = (
        'OperationSpec(operation: 276, name: "__woozy_tls_copy_into_vec", '
        'result: "Unit", parameters: ["Vec[u8]", "PtrMut[u8]", "usize"], owner: "std/tls", type_arity: 0)')
    expected_system[277] = (
        'OperationSpec(operation: 277, name: "__woozy_tls_copy_from_vec", '
        'result: "Unit", parameters: ["PtrMut[u8]", "Vec[u8]", "usize", "usize"], owner: "std/tls", type_arity: 0)')
    expected_header[278] = (
        '{SystemOperation::http_try_append_prefix, "__woozy_http_try_append_prefix",\n'
        '   "bool", {"Vec[u8]", "Vec[u8]", "usize"}, 3, "std/http"},')
    expected_system[278] = (
        'OperationSpec(operation: 278, name: "__woozy_http_try_append_prefix", '
        'result: "bool", parameters: ["Vec[u8]", "Vec[u8]", "usize"], owner: "std/http", type_arity: 0)')
    expected_header[279] = (
        '{SystemOperation::http_try_append_range, "__woozy_http_try_append_range",\n'
        '   "bool", {"Vec[u8]", "Vec[u8]", "usize", "usize"}, 4, "std/http"},')
    expected_system[279] = (
        'OperationSpec(operation: 279, name: "__woozy_http_try_append_range", '
        'result: "bool", parameters: ["Vec[u8]", "Vec[u8]", "usize", "usize"], owner: "std/http", type_arity: 0)')
    expected_header[280] = (
        '{SystemOperation::text_find_byte_before, "__woozy_text_find_byte_before", '
        '"usize", {"string", "usize", "u8"}, 3, "std/text"},')
    expected_system[280] = (
        'OperationSpec(operation: 280, name: "__woozy_text_find_byte_before", '
        'result: "usize", parameters: ["string", "usize", "u8"], owner: "std/text", type_arity: 0)')
    expected_header[281] = (
        '{SystemOperation::vec_can_discard_trivial, "__woozy_vec_can_discard_trivial", '
        '"bool", {"Vec[A]"}, 1, "std/deque", 1},')
    expected_system[281] = (
        'OperationSpec(operation: 281, name: "__woozy_vec_can_discard_trivial", '
        'result: "bool", parameters: ["Vec[A]"], owner: "std/deque", type_arity: 1)')
    expected_header[282] = (
        '{SystemOperation::net_prepare_resolver, "__woozy_net_prepare_resolver", '
        '"Result[std/net.DnsResolverPlan,i32]", {"string", "u16", "i32"}, 3, "std/net"},')
    expected_system[282] = (
        'OperationSpec(operation: 282, name: "__woozy_net_prepare_resolver", '
        'result: "Result[std/net.DnsResolverPlan,i32]", parameters: ["string", "u16", "i32"], owner: "std/net", type_arity: 0)')
    header_lines = {line.strip().rstrip(",") for line in header.splitlines()}
    for operation, name in {
        258: "vec_empty_reserved_exact", 259: "text_byte_at",
        260: "net_prepare_lookup", 261: "net_dns_buffer", 262: "net_dns_transfer",
        266: "text_take_bytes", 267: "vec_try_erase_trivial", 270: "text_match_at",
        271: "text_find_byte_in_string", 272: "text_find_ascii_markers",
        273: "text_from_packed_ascii", 274: "vec_keep_copy_effects",
        275: "vec_try_swap_take",
        276: "tls_copy_into_vec", 277: "tls_copy_from_vec",
        278: "http_try_append_prefix", 279: "http_try_append_range",
        280: "text_find_byte_before", 281: "vec_can_discard_trivial", 282: "net_prepare_resolver",
    }.items():
        if f"{name} = {operation}" not in header_lines:
            fail(f"oracle: C++ enum ID for {name} changed")
    for operation in NEW_OPERATIONS:
        if expected_header[operation] not in header:
            fail(f"oracle: C++ registry entry for op.{operation} changed")
        if expected_system[operation] not in system:
            fail(f"oracle: Wz registry entry for op.{operation} changed")


def validate_oracle(output: str) -> None:
    lines = output.splitlines()
    if "operation_id woozy-SH06f-foreign-signature-20261113" not in lines:
        fail("oracle output is missing the operation_id line")
    if "protocol woozy-selfhost-foreign-signature/1" not in lines:
        fail("oracle output is missing the protocol line")
    operation_cases = [line for line in lines
                       if line.startswith("case op.")
                       and (line.split()[1].endswith(".module")
                            or line.split()[1].endswith(".none"))]
    if len(operation_cases) != EXPECTED_OPERATIONS * 2:
        fail(f"oracle: {len(operation_cases)} operation cases, "
             f"want {EXPECTED_OPERATIONS * 2}")
    operation_ids = sorted({int(line.split()[1].split(".")[1])
                            for line in operation_cases})
    if operation_ids != list(EXPECTED_OPERATION_IDS):
        fail(f"oracle: operation ids differ from the frozen set: "
             f"{operation_ids}")
    if f"operations {EXPECTED_OPERATIONS}" not in lines:
        fail(f"oracle: missing 'operations {EXPECTED_OPERATIONS}' line")
    for operation in NEW_OPERATIONS:
        module_line = next((line for line in operation_cases
                            if line.split()[1] == f"op.{operation}.module"),
                           "")
        none_line = next((line for line in operation_cases
                          if line.split()[1] == f"op.{operation}.none"), "")
        if not module_line.startswith(f"case op.{operation}.module ok "):
            fail(f"oracle: missing successful module case for op.{operation}")
        if operation in NO_MODULE_OPERATIONS:
            # Built-in-only signatures must not require a standard type module.
            if none_line != module_line.replace(".module ", ".none ", 1):
                fail(f"oracle: signature changed without a module for op.{operation}")
            continue
        if not none_line.startswith(f"case op.{operation}.none invalid "):
            fail(f"oracle: missing module-boundary rejection for op.{operation}")
        if "invalid system operation requires its standard type module" not in none_line:
            fail(f"oracle: wrong module-boundary rejection for op.{operation}")
    registry: dict[int, tuple[str, int]] = {}
    for line in lines:
        if not line.startswith("registry op."):
            continue
        pieces = line.split()
        if (len(pieces) != 4 or not pieces[2].startswith("owner=")
                or not pieces[3].startswith("arity=")):
            fail(f"oracle: malformed registry line: {line}")
        operation = int(pieces[1].split(".")[1])
        registry[operation] = (pieces[2][len("owner="):],
                               int(pieces[3][len("arity="):]))
    if registry != EXPECTED_OWNER_ARITY:
        missing = sorted(set(EXPECTED_OWNER_ARITY) - set(registry))
        extra = sorted(set(registry) - set(EXPECTED_OWNER_ARITY))
        changed = [f"op.{operation}: want {EXPECTED_OWNER_ARITY[operation]}, "
                   f"got {registry[operation]}"
                   for operation in sorted(set(registry) & set(EXPECTED_OWNER_ARITY))
                   if registry[operation] != EXPECTED_OWNER_ARITY[operation]]
        fail("oracle: registry owner/type-arity mismatch"
             f" missing={missing} extra={extra} changed={changed}")
    for label in ("op.scope-add-none",):
        if not any(line.startswith(f"case {label} ok ") for line in lines):
            fail(f"oracle: missing successful no-module case {label}")
    for label in ("op.scope-add-missing", "op.scope-add-wrong-arity",
                  "op.scope-add-extra-type-args", "op.scope-begin-missing",
                  "op.scope-activate-missing",
                  "op.scope-wait-extra-type-arg", "op.task-status-missing"):
        prefix = (f"case {label} invalid "
                  "unknown system operation or type argument count")
        if not any(line.startswith(prefix) for line in lines):
            fail(f"oracle: missing type-arity rejection {label}")
    validate_registry_entries()
    for label in ("c", "private", "system"):
        if not any(line.startswith(f"table {label} ") for line in lines):
            fail(f"oracle: missing table {label}")
    invalid = [line for line in lines if " invalid " in line]
    if len(invalid) < 40:
        fail(f"oracle: only {len(invalid)} invalid cases; the comparison "
             "does not cover rejection paths")
    if not any(" requires its standard type module" in line for line in lines):
        fail("oracle: no missing-module rejection case")
    if "case c_type.named-outside invalid C type index" not in lines:
        fail("oracle: no out-of-range C type reference case")
    if not any("C registering callback is not named" in line for line in lines):
        fail("oracle: no registering callback boundary case")


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    if args.timeout <= 0:
        fail(f"--timeout must be positive, got {args.timeout:g}")
    stage0 = pathlib.Path(args.woozyc).expanduser().resolve()
    if not stage0.is_file():
        fail(f"stage0 compiler missing: {stage0}")
    work = pathlib.Path(args.work_dir).expanduser().resolve()
    work.mkdir(parents=True, exist_ok=True)
    env = environment(args)
    print(f"stage0: {stage0}")
    print(f"work-dir: {work}")

    check_pure_sources()
    print("PASS: production modules import only app/wzcc and std")
    oracle = build_oracle(args, work, env)
    oracle_run = run([str(oracle)], "oracle run", work, args.timeout, env)
    expect_ok(oracle_run, "oracle run")
    if oracle_run.stderr.strip():
        fail(f"oracle wrote to stderr:\n{oracle_run.stderr}")
    validate_oracle(oracle_run.stdout)
    expected = oracle_run.stdout
    (work / "logs" / "oracle.out").write_text(expected)

    project = work / "project"
    if project.exists():
        shutil.rmtree(project)
    copy_modules(project)
    manifest = str(project / "lang.toml")

    checked = run([str(stage0), "check", "--project", manifest,
                   "--backend", "native"], "check", work, args.timeout, env)
    expect_ok(checked, "stage0 check")

    for opt in ("0", "2"):
        out = work / f"opt{opt}"
        if out.exists():
            shutil.rmtree(out)
        built = run([str(stage0), "build", "--project", manifest,
                     "--backend", "native", "--opt", opt, "--out-dir", str(out)],
                    f"build O{opt}", work, args.timeout, env)
        expect_ok(built, f"stage0 build O{opt}")
        program = out / "program"
        if not program.is_file():
            fail(f"O{opt}: missing {program}")
        program_env = dict(env)
        program_env["PATH"] = "/nonexistent-foreign-signature"
        actual_run = run([str(program)], f"run O{opt}", work, args.timeout,
                         program_env)
        expect_ok(actual_run, f"run O{opt}")
        if actual_run.stderr.strip():
            fail(f"O{opt}: program wrote to stderr:\n{actual_run.stderr}")
        actual = actual_run.stdout
        (work / "logs" / f"wz-O{opt}.out").write_text(actual)
        if actual != expected:
            expected_lines = expected.splitlines()
            actual_lines = actual.splitlines()
            for index in range(min(len(expected_lines), len(actual_lines))):
                if expected_lines[index] != actual_lines[index]:
                    fail(f"O{opt}: first difference at line {index + 1}\n"
                         f"oracle: {expected_lines[index]}\n"
                         f"wz:     {actual_lines[index]}")
            fail(f"O{opt}: output length differs: oracle "
                 f"{len(expected_lines)} lines, wz {len(actual_lines)} lines")
        print(f"PASS: O{opt} output matches the C++ oracle byte for byte "
              f"({len(actual.splitlines())} lines, "
              f"{EXPECTED_OPERATIONS} operations x 2 module modes)")

    print("PASS: foreign/signature differential acceptance "
          "(oracle, check, O0, O2)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
