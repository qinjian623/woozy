#!/usr/bin/env python3
"""Run project tests through woozyc and save checked JSON and JUnit results."""

import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import xml.etree.ElementTree as ET


EXECUTED = {"passed", "run_failed"}
ERRORS = {"build_failed", "io_failed"}


def unpack(data, *, listing=False):
    """Index suite and function results separately and verify the driver's counts."""
    if not isinstance(data, dict) or data.get("error") != "":
        raise ValueError(f"project test error: {data}")
    rows = {}
    executed = 0
    for kind in ("suite", "test"):
        group = data.get(kind + "s", [])
        if not isinstance(group, list):
            raise ValueError(f"invalid {kind} list")
        for item in group:
            name = item if listing else item[kind]
            if not isinstance(name, str) or not name or (kind, name) in rows:
                raise ValueError(f"invalid or duplicate {kind}: {name!r}")
            if not listing:
                status, code = item["status"], item["exit_code"]
                if (status not in EXECUTED | ERRORS or type(code) is not int
                        or (status == "passed") != (code == 0)
                        or not isinstance(item["output"], str)):
                    raise ValueError(f"invalid {kind} result: {name}")
                executed += status in EXECUTED
            rows[kind, name] = item
    # Older woozyc versions omit both counters. Still require an exact match
    # between --list, the execution rows and the process exit status.
    if "matched" in data or "executed" in data:
        if (type(data.get("matched")) is not int or type(data.get("executed")) is not int
                or data["matched"] != len(rows) or data["executed"] != executed):
            raise ValueError("matched/executed counts disagree with test results")
    return rows


def failures(rows):
    return {key for key, row in rows.items() if row["status"] != "passed"}


def invoke(command, *, listing=False, pattern=""):
    args = ["--list"] if listing else []
    if pattern:
        args += ["--filter", pattern]
    result = subprocess.run([*command, *args], capture_output=True, text=True)
    try:
        data = json.loads(result.stdout)
    except ValueError:
        detail = result.stderr or result.stdout
        raise ValueError(f"woozyc test exited {result.returncode} without JSON: {detail}") from None
    rows = unpack(data, listing=listing)
    if result.returncode != (0 if listing else int(bool(failures(rows)))):
        raise ValueError(f"unexpected woozyc test exit {result.returncode}: {result.stderr}")
    return rows


def plan(available, pattern, failed):
    """Resolve every substring before running anything. No accidental extra tests."""
    if failed is None:
        selected = {key for key in available if pattern in key[1]}
        if not selected:
            raise ValueError(f"no tests or suites match {pattern!r}")
        return [(pattern, selected)]
    if not failed:
        raise ValueError("no previous failures to rerun")
    missing = failed - available
    if missing:
        raise ValueError(f"previous failures no longer found: {sorted(missing)}")
    groups = []
    remaining = failed.copy()
    for key in sorted(failed, key=lambda k: (len(k[1]), k)):
        if key not in remaining:
            continue
        name = key[1]
        selected = {other for other in available if name in other[1]}
        if selected - remaining:
            raise ValueError(f"ambiguous --filter {name!r} also matches "
                             f"{sorted(selected - remaining)}. Run the full project instead.")
        groups.append((name, selected))
        remaining -= selected
    return groups


def xml_text(value):
    return re.sub(r"[^\x09\x0a\x0d\x20-\ud7ff\ue000-\ufffd\U00010000-\U0010ffff]", "\ufffd", value)


def write_reports(directory, project, opt, rows):
    ordered = sorted(rows.items())
    errors = sum(row["status"] in ERRORS for row in rows.values())
    report = {"schema_version": 1, "project": str(project), "opt": opt,
              "matched": len(rows), "executed": len(rows) - errors, "error": "",
              "suites": [], "tests": []}
    suite = ET.Element("testsuite", name=xml_text(project.parent.name),
                       tests=str(len(rows)), failures=str(len(failures(rows)) - errors),
                       errors=str(errors), skipped="0")
    for (kind, name), row in ordered:
        report[kind + "s"].append(row)
        case = ET.SubElement(suite, "testcase", classname=kind, name=xml_text(name))
        if row["status"] != "passed":
            tag = "error" if row["status"] in ERRORS else "failure"
            message = f"{row['status']} (exit {row['exit_code']})"
            ET.SubElement(case, tag, type=row["status"], message=message).text = xml_text(row["output"])
            print(f"{kind} {name}: {message}", file=sys.stderr)
            if row["output"]:
                print(row["output"], file=sys.stderr)
    directory.mkdir(parents=True)
    with (directory / "junit.xml").open("xb") as out:
        ET.ElementTree(suite).write(out, encoding="utf-8", xml_declaration=True)
    with (directory / "results.json").open("x", encoding="utf-8") as out:
        json.dump(report, out, indent=2, ensure_ascii=False)
        out.write("\n")
    print(f"{len(rows)} matched, {report['executed']} executed, {len(failures(rows))} failed. "
          f"Reports in {directory}")


def run(args):
    project = args.project.resolve(strict=True)
    if os.path.lexists(args.out_dir):
        raise ValueError(f"output directory already exists: {args.out_dir}")
    failed = None
    opt = args.opt
    if args.rerun_failed:
        previous = json.loads(args.rerun_failed.read_text(encoding="utf-8"))
        if (previous["schema_version"] != 1 or previous["project"] != str(project)
                or previous["opt"] not in ("0", "2")
                or "matched" not in previous or "executed" not in previous):
            raise ValueError("previous report is invalid or belongs to another project")
        failed = failures(unpack(previous))
        opt = opt or previous["opt"]
    opt = opt or "0"
    command = [args.compiler, "test", "--project", project, "--format", "json", "--opt", opt]
    available = set(invoke(command, listing=True))
    results = {}
    for pattern, selected in plan(available, args.filter, failed):
        batch = invoke(command, pattern=pattern)
        if batch.keys() != selected:
            raise ValueError(f"test results differ from discovery: {sorted(batch.keys() ^ selected)}")
        results.update(batch)
    write_reports(args.out_dir, project, opt, results)
    return int(bool(failures(results)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default="woozyc")
    parser.add_argument("--project", type=Path, default=Path("lang.toml"))
    parser.add_argument("--out-dir", required=True, type=Path, help="new report directory")
    parser.add_argument("--opt", choices=("0", "2"))
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--filter", default="", help="substring of suite name or full function name")
    mode.add_argument("--rerun-failed", type=Path, help="results.json from a previous run")
    try:
        return run(parser.parse_args())
    except (OSError, ValueError, KeyError, TypeError) as error:
        print(f"woozy_test: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
