#!/usr/bin/env python3
"""Measure Woozy DWARF line coverage by running a native -g program in GDB."""

import argparse
import json
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import tomllib


PROBE = Path(__file__).resolve().parent / "gdb" / "coverage.py"


def harness_aliases(manifest, program, dependencies):
    # The retained harness has exactly one project dependency. Use its
    # actual name, including the runner's aliases for reserved package names.
    generated = program.parent.parent / "project" / "lang.toml"
    harness = tomllib.loads(generated.read_text(encoding="utf-8"))
    aliases = [name for name, item in harness["dependencies"].items()
               if item["kind"] == "source" and
               (generated.parent / item["path"]).resolve() == manifest.parent]
    if len(aliases) != 1:
        raise ValueError("retained test program does not target this project")
    # app/foo is relative to the importing package. With additional source
    # packages, DWARF alone cannot prove which package owns such a path.
    if not any(item.get("kind") == "source" for item in dependencies.values()):
        aliases.append("app")
    return aliases


def sources(manifest, selected, harness, program):
    config = tomllib.loads(manifest.read_text(encoding="utf-8"))
    package = config["package"]
    aliases = harness_aliases(manifest, program, config.get("dependencies", {})) if harness else []
    root = manifest.parent
    base = (root / package["source_root"]).resolve(strict=True)
    if not base.is_relative_to(root):
        raise ValueError("source_root must be inside the project")
    files = {}
    built = program.stat().st_mtime_ns
    for name in selected:
        path = (root / name).resolve(strict=True)
        if not path.is_relative_to(base):
            raise ValueError(f"outside project source_root: {name}")
        for source in path.rglob("*.wz") if path.is_dir() else [path]:
            if source.is_symlink() or not source.is_file() or source.suffix != ".wz":
                raise ValueError(f"expected a regular .wz file: {source}")
            if source.stat().st_mtime_ns > built:
                raise ValueError(f"source newer than program, rebuild with -g: {source}")
            relative = source.relative_to(root).as_posix()
            key = source.relative_to(base).as_posix() if harness else relative
            files[key] = (relative, len(source.read_bytes().splitlines()))
    if not files:
        raise ValueError("no .wz sources selected")
    return {"sources": files, "aliases": aliases}


def measure(args, request, test):
    with tempfile.TemporaryDirectory(prefix="woozy-coverage-") as tmp:
        config = Path(tmp) / "request.json"
        config.write_text(json.dumps(request))
        command = [args.gdb, "-nx", "-q", "-batch",
                   "-iex", "set auto-load off", "-iex", "set debuginfod enabled off",
                   "-iex", "set disable-randomization off", "-iex", "set startup-with-shell off",
                   "-ex", f"python coverage_config = {str(config)!r}", "-x", PROBE,
                   "--args", args.program]
        if test is not None:
            command.append(test)
        with subprocess.Popen(command, cwd=args.project.parent, stdin=subprocess.DEVNULL,
                              stdout=sys.stderr, start_new_session=True) as debugger:
            try:
                status = debugger.wait(timeout=args.timeout)
            except subprocess.TimeoutExpired:
                debugger.send_signal(signal.SIGINT)
                try:
                    debugger.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    debugger.kill()
                raise ValueError(f"debug run exceeded {args.timeout} seconds") from None
        output = config.with_suffix(".result")
        if status or not output.is_file():
            raise ValueError(f"no coverage collected for {test or args.program}")
        result = json.loads(output.read_text())
        return set(map(tuple, result["measured"])), set(map(tuple, result["hits"]))


def collect(args):
    request = sources(args.project, args.source, bool(args.test), args.program)
    measured, hits = None, set()
    for test in args.test or [None]:
        points, executed = measure(args, request, test)
        if measured is not None and measured != points:
            raise ValueError("debug line table changed between tests")
        measured = points
        hits.update(executed)
    rows = {}
    by_file = {}
    for path, line in measured:
        by_file.setdefault(path, set()).add(line)
    for path, length in sorted(request["sources"].values()):
        mapped = by_file.get(path, set())
        seen = {line for line in mapped if (path, line) in hits}
        rows[path] = {"hit": sorted(seen), "missed": sorted(mapped - seen),
                      "unmapped": sorted(set(range(1, length + 1)) - mapped)}
    return {"program": str(args.program), "tests": args.test, "files": rows,
            "covered": len(hits), "measured": len(measured)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--program", required=True, type=Path)
    parser.add_argument("--project", required=True, type=Path, help="original lang.toml")
    parser.add_argument("--source", required=True, type=Path, action="append",
                        help="project-relative .wz file or directory (repeatable)")
    parser.add_argument("--test", action="append", default=[],
                        help="exact function name for a test -g harness (repeatable)")
    parser.add_argument("--gdb", default="gdb")
    parser.add_argument("--timeout", type=int, default=120, help="seconds per run")
    parser.add_argument("--format", choices=("text", "json"), default="text")
    args = parser.parse_args()
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    try:
        args.project = args.project.resolve(strict=True)
        args.program = args.program.resolve(strict=True)
        report = collect(args)
    except (OSError, ValueError, KeyError) as error:
        print(f"coverage: {error}", file=sys.stderr)
        return 2
    if args.format == "json":
        print(json.dumps(report, indent=2))
    else:
        for path, values in report["files"].items():
            count = len(values["hit"])
            print(f'{path}  {count}/{count + len(values["missed"])}  '
                  f'missed={values["missed"]}  unmapped={len(values["unmapped"])}')
        covered, measured = report["covered"], report["measured"]
        print(f"DWARF lines  {covered}/{measured} ({100 * covered / measured:.1f}%)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
