#!/usr/bin/env python3
"""Build and run the isolated app/wzcc/projectbench tests at O0 and O2.

The project imports only compiler/wzcc/projectbench plus std/*, so this
project's own dependency closure stays lightweight. Each opt level builds a
fresh binary and runs it with the stage0 compiler path; the binary creates real
projects in /tmp, discovers and filters benchmarks, and builds one generated
harness per execution call.

The captured output is checked for the expected discovery/list/execution lines,
every JSON line is parsed with the standard library, and both the human table
and the JSON rows must carry real positive timings, so a passing exit code
cannot hide a silently skipped case, an unescaped control byte or a benchmark
that "passed" without measuring anything.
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
# Two harness builds plus two builds of this project per leg; the self-hosted
# compiler needs about a minute per project on a laptop.
DEFAULT_TIMEOUT = 1800.0

PASSING = ("exec_probe::bench_sum", "exec_probe/nested::bench_work")
FAILING = ("exec_probe::bench_panic", "exec_probe::bench_throw")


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


def parse_documents(stdout: str, label: str) -> list[dict]:
    documents = []
    for line in stdout.splitlines():
        if not line.startswith("{"):
            continue
        if [ch for ch in line if ord(ch) < 0x20]:
            fail(f"{label}: raw control character in JSON line\n{line!r}")
        try:
            documents.append(json.loads(line))
        except json.JSONDecodeError as error:
            fail(f"{label}: invalid JSON line {error}\n{line!r}")
    return documents


def positive(row: dict, key: str, label: str) -> int:
    value = row.get(key)
    if not isinstance(value, int) or isinstance(value, bool) or value <= 0:
        fail(f"{label}: {key} is not a positive integer: {value!r}\n{row}")
    return value


def json_rows(documents: list[dict]) -> dict[str, dict]:
    """Collect execution rows; the list shape carries plain strings."""
    rows: dict[str, dict] = {}
    for document in documents:
        benches = document.get("benches")
        if not isinstance(benches, list):
            continue
        for entry in benches:
            if isinstance(entry, dict) and "bench" in entry:
                rows[str(entry["bench"])] = entry
    return rows


def text_rows(stdout: str, label: str) -> dict[str, list[str]]:
    """Collect the human table rows: name, status, samples, iters, ns, ns, ns, ops."""
    rows: dict[str, list[str]] = {}
    for line in stdout.splitlines():
        fields = line.split()
        if len(fields) != 8 or "::bench_" not in fields[0]:
            continue
        rows[fields[0]] = fields[1:]
    return rows


def integer(field: str, label: str, owner: str, column: str) -> int:
    try:
        return int(field, 10)
    except ValueError:
        fail(f"{label}: {owner} column {column} is not an integer: {field!r}")


def check_text_rows(stdout: str, label: str) -> None:
    rows = text_rows(stdout, label)
    for name in PASSING:
        if name not in rows:
            fail(f"{label}: missing table row for {name}\n{stdout}")
        status, samples, iters, median, minimum, maximum, ops = rows[name]
        if status != "passed":
            fail(f"{label}: {name} table status {status!r}")
        if integer(samples, label, name, "samples") != 3:
            fail(f"{label}: {name} table samples {samples!r}")
        for column, value in (("iters", iters), ("median ns/op", median),
                              ("min ns", minimum), ("max ns", maximum),
                              ("ops/s", ops)):
            if integer(value, label, name, column) <= 0:
                fail(f"{label}: {name} table {column} is not positive: {value!r}")
        if integer(minimum, label, name, "min ns") > integer(
                median, label, name, "median ns/op"):
            fail(f"{label}: {name} table min exceeds median\n{rows[name]}")
        if integer(median, label, name, "median ns/op") > integer(
                maximum, label, name, "max ns"):
            fail(f"{label}: {name} table median exceeds max\n{rows[name]}")
    for name in FAILING:
        if name not in rows:
            fail(f"{label}: missing table row for {name}\n{stdout}")
        status, samples, iters, median, minimum, maximum, ops = rows[name]
        if status != "run_failed":
            fail(f"{label}: {name} table status {status!r}")
        if integer(iters, label, name, "iters") != 0:
            fail(f"{label}: {name} reported iters for a failed run")
        if integer(samples, label, name, "samples") != 3:
            fail(f"{label}: {name} table samples {samples!r}")


def check_json_rows(stdout: str, label: str) -> None:
    rows = json_rows(parse_documents(stdout, label))
    if not rows:
        fail(f"{label}: no JSON execution rows\n{stdout}")
    if "exec_probe::bench_sum" not in rows:
        fail(f"{label}: missing JSON row for exec_probe::bench_sum\n{stdout}")
    row = rows["exec_probe::bench_sum"]
    if row.get("status") != "passed" or row.get("exit_code") != 0:
        fail(f"{label}: bench_sum did not pass\n{row}")
    if row.get("samples") != 3:
        fail(f"{label}: bench_sum samples {row.get('samples')!r}")
    minimum = positive(row, "min_ns", label)
    median = positive(row, "median_ns", label)
    mean = positive(row, "mean_ns", label)
    p95 = positive(row, "p95_ns", label)
    maximum = positive(row, "max_ns", label)
    positive(row, "iters", label)
    positive(row, "ops_per_sec", label)
    if not minimum <= median <= maximum:
        fail(f"{label}: bench_sum min/median/max out of order\n{row}")
    if not minimum <= mean <= maximum or not minimum <= p95 <= maximum:
        fail(f"{label}: bench_sum mean/p95 outside min/max\n{row}")
    for name in FAILING:
        if name not in rows:
            fail(f"{label}: missing JSON row for {name}\n{stdout}")
        failed_row = rows[name]
        if failed_row.get("status") != "run_failed":
            fail(f"{label}: {name} status {failed_row.get('status')!r}")
        if failed_row.get("exit_code") == 0:
            fail(f"{label}: {name} reported a zero exit code\n{failed_row}")
        if not isinstance(failed_row.get("output"), str) or not failed_row["output"]:
            fail(f"{label}: {name} lost its subprocess output\n{failed_row}")
        if failed_row.get("median_ns") != 0 or failed_row.get("iters") != 0:
            fail(f"{label}: {name} reported timings for a failed run\n{failed_row}")
    if "exec_probe/nested::bench_work" in rows:
        fail(f"{label}: the filtered JSON run executed the nested benchmark")
    noise = rows["exec_probe::bench_throw"]["output"]
    if "\x1b\x07\x08\x0c\x00\x01\x1f" not in noise:
        fail(f"{label}: bench_throw JSON output lost control bytes: {noise!r}")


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
            if args.work_dir
            else Path(tempfile.mkdtemp(prefix="wz-project-bench-")))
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
        if "PROJECT_BENCH passed=" not in stdout or " failed=0" not in stdout:
            fail(f"O{opt}: missing passing summary\nstdout:\n{stdout}")
        for needle in (
                "bench discovery_probe/nested::bench_deep",
                "bench discovery_probe::bench_boom",
                "bench discovery_probe::bench_ok",
                "bench discovery_probe::bench_unit",
                '{"benches":["discovery_probe/nested::bench_deep",'
                '"discovery_probe::bench_boom","discovery_probe::bench_ok",'
                '"discovery_probe::bench_unit"],"matched":4,"executed":0,"error":""}',
                '{"benches":["discovery_probe::bench_ok"],"matched":1,"executed":0,"error":""}',
                '{"benches":[],"matched":0,"executed":0,"error":""}',
                "bench failed: 2 of 4 benchmarks"):
            if needle not in stdout:
                fail(f"O{opt}: missing output {needle!r}\nstdout:\n{stdout}")
        if "SKIP" in stdout:
            fail(f"O{opt}: execution checks were skipped\nstdout:\n{stdout}")
        if "no benchmarks found" not in stderr:
            fail(f"O{opt}: missing no-benchmark error\nstderr:\n{stderr}")
        for needle in ("bench error: --warmup-ms must be at most 86400000",
                       "bench error: --measure-ms must be at most 86400000",
                       "bench error: --samples must be between 1 and 1000"):
            if needle not in stderr:
                fail(f"O{opt}: missing rejection {needle!r}\nstderr:\n{stderr}")
        if "LANG_NATIVE_PANIC:v1:vec-index:" not in stderr:
            fail(f"O{opt}: panic record was not captured\nstderr:\n{stderr}")
        for name in FAILING:
            if name not in text_rows(stdout, f"O{opt} text"):
                fail(f"O{opt}: {name} did not report a table row\nstdout:\n{stdout}")
        if "\x1b\x07\x08\x0c\x00\x01\x1f" not in stderr:
            fail(f"O{opt}: failed benchmark output was not forwarded to stderr\n"
                 f"stderr:\n{stderr!r}")
        check_text_rows(stdout, f"O{opt} text")
        check_json_rows(stdout, f"O{opt} json")
        print(f"PASS: project bench runner O{opt}")
    print("PASS: project bench runner discovery, listing, filtering, "
          "escaping and panic-isolated execution at O0 and O2")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
