#!/usr/bin/env python3
"""Regression tests for the selfhost driver's test and benchmark commands."""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile


def exercise(compiler: Path, root: Path) -> None:
    def invoke(*args, status=0):
        result = subprocess.run([compiler, *args], cwd=root, text=True,
                                capture_output=True, timeout=120)
        if result.returncode != status:
            raise AssertionError(result)
        return result

    def report(verb, *args, status=0):
        result = invoke(verb, "--project", "sample/lang.toml", "--format", "json",
                        *args, status=status)
        return json.loads(result.stdout)

    invoke("init", "demo", "--lib")
    invoke("init", "sample")
    with (root / "sample/lang.toml").open("a") as manifest:
        manifest.write('\n[dependencies.demo]\nkind = "source"\npath = "../demo"\n')
    (root / "sample/src/main.wz").write_text(
        'package app;\nimport "demo" as demo;\nfunc main() {}\n'
        'pub func test_use() { let name = demo.greet("Woozy"); }\n'
        'pub func bench_use() { let name = demo.greet("Woozy"); }\n')
    invoke("lock", "--project", "sample/lang.toml")
    for verb in ("test", "bench"):
        listed = report(verb, "--list", "--fail-if-no-tests")
        if (listed["matched"], listed["executed"]) != (1, 0):
            raise AssertionError(listed)
        for strict in (False, True):
            flags = ["--fail-if-no-tests"] if strict else []
            empty = report(verb, "--filter", "missing", *flags, status=2 if strict else 0)
            if (empty["matched"], empty["executed"], bool(empty["error"])) != (0, 0, strict):
                raise AssertionError(empty)

    # The retained debug harness must still be runnable after the driver exits.
    result = report("test", "-g", "--out-dir", "debug output", "--fail-if-no-tests")
    if (result["matched"], result["executed"]) != (1, 1):
        raise AssertionError(result)
    program, = map(Path, result["debug_programs"])
    if not program.is_file() or not program.is_relative_to(root / "debug output"):
        raise AssertionError(result)
    subprocess.run([program, "sample::test_use"], check=True, timeout=15)
    invoke("test", "--project", "sample/lang.toml", "--out-dir", "bad", status=2)
    invoke("test", "--project", "sample/lang.toml", "-g", "--list", status=2)

    with (root / "demo/src/lib.wz").open("a") as dependency:
        dependency.write("// changed after locking\n")
    for verb in ("check", "test", "bench"):
        stale = invoke(verb, "--project", "sample/lang.toml", status=1)
        if "E_DEPENDENCY_LOCK" not in stale.stderr:
            raise AssertionError(stale)
    invoke("lock", "--project", "sample/lang.toml")
    for verb in ("test", "bench"):
        report(verb, "--list", "--fail-if-no-tests")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", required=True, type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="woozy-test-cli-") as directory:
        exercise(args.compiler.resolve(), Path(directory).resolve())
    print("PASS: test and benchmark CLI")


if __name__ == "__main__":
    main()
