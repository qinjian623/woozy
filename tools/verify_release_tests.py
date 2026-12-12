#!/usr/bin/env python3
"""Require named CTests to be registered and run against the freshly built compiler."""

import argparse
import json
from pathlib import Path
import re
import subprocess
import xml.etree.ElementTree as ET


TOOL_TESTS = {
    "tooling.release_archive", "tooling.release_installer", "tooling.editor_setup", "tooling.stage0_lock",
}
COMPILER_TESTS = {
    "tooling.editor_cli", "tooling.native_only_cli", "native.source_make_private_trait",
    "native.cases.check", "native.differential", "native.resource_limits",
    "native.async_shared_fd.native-o0", "native.async_shared_fd.native-o2",
    "native.async_invalid_fd.native-o0", "native.async_invalid_fd.native-o2",
    "stdlib.websocket.native-o0", "stdlib.websocket.native-o2",
    "tooling.stdlib_api", "tooling.lock_cli",
    "tooling.vendor", "selfhost.project_test_runner.cli", "native.source_make_extended",
    "native.package_incremental_scalar", "native.package_incremental_fixtures",
    "selfhost.project_pack.cli", "stdlib.algo.native-o0", "stdlib.regex.native-o0",
}


def select_tests(tests, compiler, stdlib):
    required = TOOL_TESTS | COMPILER_TESTS
    selected = set()
    for test in tests:
        name = test["name"]
        if name not in required and not (stdlib and name.startswith("stdlib.")):
            continue
        if name in selected:
            raise ValueError(f"Duplicate CTest: {name}")
        if any(p["name"] == "DISABLED" and p["value"] for p in test.get("properties", [])):
            raise ValueError(f"Disabled CTest: {name}")
        command = test.get("command", [])
        if not command or (name not in TOOL_TESTS and str(compiler) not in command):
            raise ValueError(f"Expected {compiler} in CTest {name}: {command}")
        selected.add(name)
    if missing := required - selected:
        raise ValueError(f"Missing required CTests: {sorted(missing)}")
    return selected


def verify_results(report, expected):
    passed = set()
    for case in ET.parse(report).iter("testcase"):
        name = case.attrib["name"]
        if (case.get("status") != "run" or name in passed or
                any(case.find(tag) is not None for tag in ("skipped", "error", "failure"))):
            raise ValueError(f"CTest did not pass exactly once: {name}")
        passed.add(name)
    if passed != expected:
        raise ValueError(f"Unexpected CTest results: missing {sorted(expected - passed)}, "
                         f"extra {sorted(passed - expected)}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--test-dir", required=True, type=Path)
    parser.add_argument("--compiler", required=True, type=Path)
    parser.add_argument("--stdlib", action="store_true", help="also run the complete stdlib.* group")
    args = parser.parse_args()
    compiler = args.compiler.resolve(strict=True)
    version = subprocess.check_output([compiler, "--version"], text=True, timeout=30)
    if not re.fullmatch(r"woozyc \S+-selfhost \(.+\)", version.strip()):
        raise ValueError(f"Expected a selfhost compiler, got {version!r}")
    ctest = ["ctest", "--test-dir", str(args.test_dir.resolve(strict=True))]
    tests = json.loads(subprocess.check_output([*ctest, "--show-only=json-v1"]))["tests"]
    selected = select_tests(tests, compiler, args.stdlib)
    pattern = "^(" + "|".join(re.escape(name) for name in sorted(selected)) + ")$"
    report = args.test_dir.resolve() / "release-tests.xml"
    report.unlink(missing_ok=True)
    print(f"Testing {compiler} ({version.strip()}) with {len(selected)} required tests", flush=True)
    subprocess.run([*ctest, "-R", pattern, "--output-on-failure", "--no-tests=error",
                    "--parallel", "2", "--output-junit", report], check=True)
    verify_results(report, selected)


if __name__ == "__main__":
    main()
