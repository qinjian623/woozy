#!/usr/bin/env python3
"""Measure native Woozy builds on Linux. Never run the generated executable."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import time


MODES = ("normal", "package-objects", "source-make")
METRICS = ("wall_ns", "user_cpu_seconds", "system_cpu_seconds", "peak_rss_kib")


def fingerprint(path):
    with path.open("rb") as stream:
        return {"path": str(path), "sha256": hashlib.file_digest(stream, "sha256").hexdigest()}


def tool_phase(executable, arguments):
    # Recognize only the commands used by nativebuild and sourcemake. Clang's
    # final link includes its ld.lld child, so count ld.lld separately only for -r.
    name = Path(executable).name
    if name == "opt" and '"-passes=' in arguments:
        return "opt"
    if name == "llc" and '"-filetype=obj"' in arguments:
        return "llc"
    if name == "ld.lld" and '"-r"' in arguments:
        return "ld_lld_combine"
    if name == "clang" and '"--ld-path=' in arguments:
        return "clang_link"
    if name == "clang" and '"-c"' in arguments:
        return "clang_compile"
    return None


def trace_tools(directory):
    """Sum observed exec-to-exit intervals, one per successful tool process."""
    phases = {}
    for trace in directory.glob("exec.*"):
        phase = None
        with trace.open(errors="replace") as stream:
            for line in stream:
                timestamp, _, event = line.partition(" ")
                if phase is None:
                    match = re.match(r'execve\("([^"]+)", \[(.*)\], .*\)\s+= 0$', event)
                    if match:
                        phase = tool_phase(*match.groups())
                        if phase:
                            # strace -ttt prints epoch seconds with six decimal places.
                            start = int(timestamp.replace(".", ""))
                elif event.strip() == "+++ exited with 0 +++":
                    elapsed = int(timestamp.replace(".", "")) - start
                    if elapsed < 0:
                        raise ValueError("strace clock went backwards during a tool invocation")
                    row = phases.setdefault(phase, {"count": 0, "sum_wall_us": 0})
                    row["count"] += 1
                    row["sum_wall_us"] += elapsed
                    break
    return phases


def measure(command, directory):
    """Use one wait4 result per build. RUSAGE_CHILDREN would mix multiple builds."""
    with tempfile.TemporaryFile(dir=directory) as log:
        start = time.monotonic_ns()
        with subprocess.Popen(command, cwd=directory, stdin=subprocess.DEVNULL, stdout=log,
                              stderr=subprocess.STDOUT, start_new_session=True) as child:
            try:
                _, status, usage = os.wait4(child.pid, 0)
            except BaseException:
                if child.poll() is None:
                    os.killpg(child.pid, signal.SIGKILL)
                raise
            child.returncode = os.waitstatus_to_exitcode(status)
        metrics = {"exit_code": child.returncode, "wall_ns": time.monotonic_ns() - start,
                   "user_cpu_seconds": usage.ru_utime, "system_cpu_seconds": usage.ru_stime,
                   "peak_rss_kib": usage.ru_maxrss}
        if child.returncode:
            log.seek(max(0, log.tell() - 4096))
            metrics["error"] = log.read().decode(errors="replace")
        return metrics


def build(args, root, mode, sample, cache):
    # Always start with no program. Only --cache-dir is shared by a cold/warm pair.
    directory = root / cache
    directory.mkdir()
    output = directory / "out"
    command = [str(args.compiler), "build", "--project", str(args.project), "--out-dir",
               str(output), "--backend", "native", "--opt", str(args.opt)]
    if mode != "normal":
        command += ["--" + mode, "--cache-dir", str(root / "cache")]
    if mode == "source-make":
        command += ["--jobs", str(args.jobs)]
    row = {"mode": mode, "sample": sample, "cache": cache, "command": command}
    if args.trace_tools:
        command = ["strace", "--seccomp-bpf", "-ff", "-q", "-ttt", "-s", "512",
                   "-e", "trace=execve", "-o", str(directory / "exec"), *command]
    row.update(measure(command, directory))
    if row["exit_code"]:
        return row
    try:
        program = output / "program"
        if not program.is_file() or not os.access(program, os.X_OK):
            raise ValueError("build succeeded without an executable program")
        stats = {}
        if mode != "normal":
            stats = json.loads((output / "cache-statistics.json").read_text())
            if (not isinstance(stats, dict) or type(stats.get("object_hits")) is not int
                    or stats["object_hits"] < 0 or not isinstance(stats.get("build_fingerprint"), str)
                    or not stats["build_fingerprint"]):
                raise ValueError("missing or invalid cache statistics")
            row["cache_statistics"] = stats
        if args.trace_tools:
            phases = row["tool_processes"] = trace_tools(directory)
            if "clang_link" not in phases:
                raise ValueError("strace did not record a complete clang link")
            for key, phase in (("opt_jobs", "opt"), ("llc_jobs", "llc"), ("link_jobs", "clang_link")):
                if key in stats and stats[key] != phases.get(phase, {}).get("count", 0):
                    raise ValueError(f"strace process count disagrees with {key}")
    except (ValueError, OSError) as exc:
        row["error"] = str(exc)
    return row


def benchmark(args):
    compiler = fingerprint(args.compiler)
    compiler["version"] = subprocess.check_output(
        [args.compiler, "--version"], stdin=subprocess.DEVNULL, text=True, timeout=30).strip()
    report = {"schema_version": 1, "system": platform.system(),
              "machine": platform.machine(), "kernel": platform.release(),
              "compiler": compiler, "manifest": fingerprint(args.project),
              "opt": args.opt, "samples": args.samples, "modes": args.mode,
              "source_make_jobs": args.jobs if "source-make" in args.mode else None,
              "trace_tools": args.trace_tools, "runs": [], "status": "failed"}
    for mode in args.mode:
        for sample in range(1, args.samples + 1):
            with tempfile.TemporaryDirectory(prefix="woozy-build-benchmark-") as temporary:
                for cache in (("disabled",) if mode == "normal" else ("cold", "warm")):
                    row = build(args, Path(temporary), mode, sample, cache)
                    report["runs"].append(row)
                    print(f"{mode} {sample} {cache}: {row['wall_ns']/1e9:.3f}s "
                          f"{row['peak_rss_kib']} KiB", file=sys.stderr, flush=True)
                    if "error" in row:
                        print(f"build exit={row['exit_code']}: {row['error']}", file=sys.stderr)
                        return report
    if (fingerprint(args.compiler)["sha256"] != compiler["sha256"] or
            fingerprint(args.project) != report["manifest"]):
        report["error"] = "compiler or project manifest changed during measurement"
        return report
    groups = {}
    for row in report["runs"]:
        groups.setdefault((row["mode"], row["cache"]), []).append(row)
    report["medians"] = [
        {"mode": mode, "cache": cache, **{
            key: statistics.median(row[key] for row in rows) for key in METRICS}}
        for (mode, cache), rows in groups.items()]
    report["status"] = "passed"
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", required=True, type=Path, help="trusted woozyc executable")
    parser.add_argument("--project", required=True, type=Path, help="project manifest")
    parser.add_argument("--mode", choices=MODES, action="append", help="repeatable, default: normal")
    parser.add_argument("--opt", choices=(0, 2), type=int, default=0)
    parser.add_argument("--jobs", type=int, help="parallel source-make jobs, default: 1")
    parser.add_argument("--samples", type=int, default=1, help="independent samples per mode")
    parser.add_argument("--trace-tools", action="store_true", help="measure LLVM subprocesses with strace")
    parser.add_argument("--report", type=Path, help="new JSON file outside the project, default: stdout")
    args = parser.parse_args()
    args.mode = args.mode or ["normal"]
    if sys.platform != "linux":
        parser.error("this benchmark requires Linux wait4 RSS accounting")
    if len(set(args.mode)) != len(args.mode) or args.samples < 1:
        parser.error("use distinct modes and a positive sample count")
    if args.jobs is not None and (args.jobs < 1 or "source-make" not in args.mode):
        parser.error("--jobs requires source-make and a positive value")
    args.jobs = args.jobs or 1
    if args.trace_tools and shutil.which("strace") is None:
        parser.error("--trace-tools requires strace")
    try:
        args.compiler = args.compiler.resolve(strict=True)
        args.project = args.project.resolve(strict=True)
        if not args.project.is_file():
            parser.error("--project must name a manifest file")
        if args.report:
            if args.report.resolve().is_relative_to(args.project.parent):
                parser.error("write --report outside the project directory")
            with args.report.open("x", encoding="utf-8") as output:
                report = benchmark(args)
                print(json.dumps(report, indent=2), file=output)
        else:
            report = benchmark(args)
            print(json.dumps(report, indent=2))
        return int(report["status"] != "passed")
    except (OSError, subprocess.SubprocessError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    raise SystemExit(main())
