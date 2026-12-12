#!/usr/bin/env python3
"""Run current native expectations against the unmodified compiler case inventories."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import sys
import tempfile

if __package__:
    from . import corpus
else:
    import corpus


ROOT = Path(__file__).resolve().parents[1]
# These T04 fixtures carry an explicit eventual expectation. The native
# compiler now checks generic calls, Vec initializers and throws.
IMPLEMENTED = {"generic-unavailable", "vec-unavailable", "throws-unavailable"}


def load_cases(group):
    cases = []
    if group == "check":
        frozen = json.loads((ROOT / "selfhost/corpus.json").read_text())["cases"]
        checks = [case for case in frozen if case["enabled"] and case["operation"] == "check"]
        if len(checks) != 95 or any(case["backend"] != "native" for case in checks):
            raise ValueError("Expected 95 enabled native corpus checks")
        cases.extend(dict(case, suite="corpus") for case in checks)
    for suite, count in (("sema", 22), ("generics", 27), ("ownership", 32)):
        entries = json.loads((ROOT / "tests" / suite / "cases.json").read_text())["cases"]
        if len(entries) != count:
            raise ValueError(f"Expected {count} cases in {suite}, got {len(entries)}")
        for entry in entries:
            expected = entry["expected"] if suite == "sema" else entry["expected_static"]
            status = expected["status"]
            if status == "unavailable" and suite == "sema" and entry["id"] in IMPLEMENTED:
                status = expected["eventual"]
            if status not in {"accept", "reject"}:
                raise ValueError(f"Unknown expectation for {suite}/{entry['id']}: {status}")
            case = dict(entry, suite=suite, operation="check",
                        expected=dict(expected, status=status, exit=int(status == "reject"), no_stderr=True))
            # An explicit JSON null in the ownership inventory leaves the code unspecified.
            if case["expected"].get("code") is None:
                case["expected"].pop("code", None)
            if group == "check":
                cases.append(case)
            elif (code := entry.get("runtime_expected", {}).get("main_return")) is not None:
                if status != "accept" or type(code) is not int:
                    raise ValueError(f"Invalid runtime expectation for {suite}/{entry['id']}")
                for opt in (0, 2):
                    cases.append(dict(case, operation="build_native", opt=opt, main_return=code))
    keys = {(case["suite"], case["id"], case.get("opt")) for case in cases}
    if len(keys) != len(cases) or len(cases) != {"check": 176, "runtime": 68}[group]:
        raise ValueError(f"Unexpected or duplicate {group} cases: {len(keys)} distinct runs")
    return cases


def run(command, cwd, timeout):
    result = corpus._run_process_impl(command, cwd, os.environ, timeout)
    if result["timed_out"] or not result["cleanup_complete"]:
        raise RuntimeError(f"Timeout or incomplete process cleanup: {command}")
    return result


def execute(cli, case):
    runtime = case["operation"] == "build_native"
    expected = case["expected"]
    record = {"suite": case["suite"], "id": case["id"], "manifest": case["manifest"],
              "expected": expected["status"], "failures": []}
    if runtime:
        record.update(opt=case["opt"], expected_exit=case["main_return"])
    if "code" in expected:
        record["expected_code"] = expected["code"]
    try:
        with tempfile.TemporaryDirectory(prefix="woozy-native-") as temp:
            root = Path(temp).resolve()
            generated = corpus._materialize_generated(case, root, "candidate")
            manifest = corpus._case_manifest(case, ROOT, generated)
            work = root / "work"
            work.mkdir()
            output = work / "out"
            command = [cli, "build" if runtime else "check", "--project", manifest,
                       "--backend", "native", "--format", "json"]
            if runtime:
                command.extend(["--opt", str(case["opt"]), "--out-dir", output])
            process = run(command, work, 180)
            record["compiler_exit"] = process["exit"]
            if process["stderr"]:
                record["stderr"] = process["stderr"].decode(errors="replace")[-2000:]
            document = corpus.parse_diagnostic_stdout(process["stdout"])
            document = corpus.normalize_json(document, work, [generated or ROOT])
            record.update(observed=document["status"], diagnostics=document["diagnostics"])
            artifacts = {"output_exists": output.exists(), "required": corpus.required_artifacts(case),
                         "published": [p.name for p in output.iterdir()] if output.is_dir() else []}
            record["failures"].extend(corpus.check_expected(
                case, document, process["exit"], process["stderr"], artifacts))
            if runtime and not record["failures"]:
                execution = run([output / "program"], work, 30)
                record["program_exit"] = execution["exit"]
                if execution["exit"] != case["main_return"]:
                    record["failures"].append(f"expected main return {case['main_return']}, got {execution['exit']}")
                    record["program_stderr"] = execution["stderr"].decode(errors="replace")[-2000:]
    except (OSError, RuntimeError, ValueError) as error:
        record["failures"].append(str(error))
    record["status"] = "failed" if record["failures"] else "passed"
    return record


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--group", choices=("check", "runtime"), required=True)
    parser.add_argument("--report", type=Path, required=True)
    parser.add_argument("--jobs", type=int, choices=(1, 2, 3), default=2)
    args = parser.parse_args()
    cli = args.cli.resolve(strict=True)
    digest = corpus.digest(cli)
    cases = load_cases(args.group)
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        results = list(pool.map(lambda case: execute(cli, case), cases))
    failed = [entry for entry in results if entry["failures"]]
    for entry in failed:
        label = f"{entry['suite']}/{entry['id']}"
        if "opt" in entry:
            label += f" O{entry['opt']}"
        print(f"{label}: {entry['failures']}", file=sys.stderr)
    changed = corpus.digest(cli) != digest
    report = {"group": args.group, "compiler": str(cli), "compiler_sha256": digest,
              "compiler_changed": changed, "total": len(results), "failed": len(failed),
              "status": "failed" if changed or failed else "passed", "results": results}
    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n")
    print(f"{args.group}: {len(results) - len(failed)}/{len(results)} passed, {args.report}")
    return int(report["status"] != "passed")


if __name__ == "__main__":
    raise SystemExit(main())
