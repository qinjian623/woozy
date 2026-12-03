#!/usr/bin/env python3
"""Verify graph-sensitive GC activation without running the full suites.

A module with no possible GC graph node needs no registration. A closed O2
executable whose concrete Vec/struct/enum ownership graph is acyclic needs no
collector. Relinkable output and programs that can create cycles retain the
full lifecycle.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from gc_ir_contract import (ContractError, check_gc_poll_contract,
                            selftest as contract_selftest)

CASES = {
    # Graph registration, generated field-store guards, runtime Vec setter.
    "no-graph-string-vec": (False, 0, 0),
    "graph-self-cycle": (True, 1, 0),
    "graph-thread-cycle": (True, 0, 1),
}
POP_CASES = {"no-graph-string-vec", "graph-self-cycle", "graph-acyclic-vec",
             "graph-acyclic-nominal", "graph-enum-cycle-pressure",
             "no-graph-debug", "no-graph-hosted"}
NO_GRAPH_TIMEZONE = "tests/native/timezone/project.toml"
NO_GRAPH_THREAD = "tests/native/concurrency/docs-thread/lang.toml"
RUNTIME_RELOCATIONS = re.compile(
    r"\bR_X86_64_\w+\s+[0-9a-fA-F]+\s+"
    r"(lang_gc_(?:safepoint_word|runtime_poll|program_init)_v1|lang_vec_pop_v1)(?=\s|$)"
)


def run(argv, timeout=240, env=None):
    argv = list(map(str, argv))
    completed = subprocess.run(argv, capture_output=True, text=True,
                               timeout=timeout, env=env)
    return {"argv": argv, "exit": completed.returncode,
            "stdout": completed.stdout, "stderr": completed.stderr}


def ok(row, what):
    if row["exit"] != 0:
        raise RuntimeError(f"{what}: {row}")


def calls(llvm: str, symbol: str) -> int:
    return len(re.findall(r"call[^\n]*@" + re.escape(symbol) + r"\b", llvm))


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--helper", type=Path, required=True)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--readelf", default="readelf")
    parser.add_argument("--libxml2-lib", type=Path)
    args = parser.parse_args()
    for name in ("cli", "helper", "root", "out"):
        setattr(args, name, getattr(args, name).resolve())
    args.out.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()
    if args.libxml2_lib:
        previous = env.get("LD_LIBRARY_PATH")
        env["LD_LIBRARY_PATH"] = str(args.libxml2_lib) + (
            ":" + previous if previous else "")
    report = {"status": "failed", "cases": {}, "timezone_no_graph": {}}
    # The contract's own mutation checks run before any real module is judged.
    report["contract_selftest"] = contract_selftest()

    def inspect_object(path: Path, expect_polls: bool, expect_init: bool,
                       row: dict, opt: int, expect_runtime_pop: bool):
        relocations = run([args.readelf, "-rW", path], env=env)
        ok(relocations, f"{path} readelf")
        symbols = set(RUNTIME_RELOCATIONS.findall(relocations["stdout"]))
        row["runs"].append({"kind": "runtime_relocations", "opt": opt,
                            "object": str(path), "symbols": sorted(symbols)})
        expected = {"lang_gc_safepoint_word_v1", "lang_gc_runtime_poll_v1"} if expect_polls else set()
        if expect_init:
            expected.add("lang_gc_program_init_v1")
        if expect_runtime_pop:
            expected.add("lang_vec_pop_v1")
        assert symbols == expected, (path, sorted(symbols), sorted(expected))

    def inspect(manifest: Path, label: str, graph: bool,
                guard_count: int, vec_set_count: int, *,
                build_flags=(), levels=(0, 2), retain_polls=False,
                acyclic=False):
        row = {"graph": graph, "status": "failed", "runs": []}
        report["cases"][label] = row
        for opt in levels:
            out = args.out / label / f"O{opt}"
            shutil.rmtree(out, ignore_errors=True)
            out.mkdir(parents=True)
            build = run([args.cli, "build", "--project", manifest,
                         "--backend", "native", "--opt", opt,
                         "--out-dir", out / "cli", "--format", "json",
                         *build_flags],
                        env=env)
            row["runs"].append({"kind": "build", "opt": opt, "result": build})
            ok(build, f"{label} O{opt} build")
            assert json.loads(build["stdout"])["status"] == "ok", build
            execute = run([out / "cli" / "program"], env=env)
            row["runs"].append({"kind": "execute", "opt": opt, "result": execute})
            ok(execute, f"{label} O{opt} execute")
            assert not execute["stdout"] and not execute["stderr"], execute
            active = graph and (opt == 0 or not acyclic)
            runtime_pop = label in POP_CASES and (opt == 0 or active or retain_polls)
            inspect_object(out / "cli" / "program.o",
                           opt == 0 or active or retain_polls, active, row, opt, runtime_pop)
            ir = out / "ir"
            ir.mkdir()
            emit = run([args.helper, "--project", manifest, "--opt", opt,
                        "--out-object", ir / "program.o",
                        "--out-llvm", ir / "after.ll",
                        "--out-llvm-before", ir / "before.ll",
                        "--format", "json"], env=env)
            row["runs"].append({"kind": "emit", "opt": opt, "result": emit})
            ok(emit, f"{label} O{opt} emit")
            assert json.loads(emit["stdout"])["status"] == "passed", emit
            inspect_object(ir / "program.o", True, graph, row, opt, label in POP_CASES)
            llvm = (ir / "before.ll").read_text(encoding="utf-8")
            try:
                poll = check_gc_poll_contract(llvm)
            except ContractError as error:
                raise RuntimeError(f"{label} O{opt}: {error}") from error
            facts = {
                "init_calls": calls(llvm, "lang_gc_program_init_v1"),
                "register_calls": calls(llvm, "lang_gc_program_register_v1"),
                "world_register_calls": calls(
                    llvm, "lang_gc_world_register_v1"),
                "finish_calls": calls(llvm, "lang_gc_program_finish_v1"),
                "poll_sites": poll["sites"],
                "poll_functions": poll["functions"],
                "poll_positions_exact": poll["positions_exact"],
                "controller_poll_calls": poll["controller_calls"],
                "direct_poll_calls": (poll["direct_world_calls"] +
                                      poll["direct_pressure_calls"] +
                                      poll["inline_word_loads"]),
                "critical_calls": calls(
                    llvm, "lang_gc_program_enter_critical_v1"),
                "vec_set_calls": calls(llvm, "lang_vec_set_v1"),
            }
            row.setdefault("llvm", {})[f"O{opt}"] = facts
            if graph:
                assert facts["init_calls"] > 0, (label, opt, facts)
                assert facts["register_calls"] > 0, (label, opt, facts)
            else:
                assert facts["init_calls"] == 0, (label, opt, facts)
                assert facts["register_calls"] == 0, (label, opt, facts)
                assert facts["world_register_calls"] == 0, (label, opt, facts)
            # The controller poll placement stays the same. The guard count
            # covers graph field writes. The setter count also includes any
            # runtime fallback for a typed Vec element replacement.
            assert facts["finish_calls"] > 0, (label, opt, facts)
            assert facts["poll_sites"] > 0, (label, opt, facts)
            assert facts["poll_positions_exact"], (label, opt, facts)
            assert facts["controller_poll_calls"] == facts["poll_sites"], (
                label, opt, facts)
            assert facts["direct_poll_calls"] == 0, (label, opt, facts)
            assert facts["critical_calls"] == guard_count, (label, opt, facts)
            assert facts["vec_set_calls"] == vec_set_count, (label, opt, facts)
        row["status"] = "passed"

    fixtures = args.root / "tests/native/gc_activation"
    for label, expected in CASES.items():
        inspect(fixtures / label / "lang.toml", label, *expected)
    inspect(fixtures / "graph-acyclic-vec" / "lang.toml",
            "graph-acyclic-vec", True, 0, 0, acyclic=True)
    inspect(fixtures / "graph-acyclic-nominal" / "lang.toml",
            "graph-acyclic-nominal", True, 0, 0, acyclic=True)
    inspect(fixtures / "graph-acyclic-closure" / "lang.toml",
            "graph-acyclic-closure", True, 0, 0, acyclic=True)
    inspect(fixtures / "graph-mixed-closure" / "lang.toml",
            "graph-mixed-closure", True, 0, 0)
    inspect(fixtures / "graph-mixed-pressure" / "lang.toml",
            "graph-mixed-pressure", True, 0, 1)
    inspect(fixtures / "graph-enum-cycle-pressure" / "lang.toml",
            "graph-enum-cycle-pressure", True, 0, 2)
    inspect(args.root / NO_GRAPH_THREAD, "no-graph-thread", False, 0, 0)
    scalar_fixture = fixtures / "no-graph-string-vec"
    inspect(scalar_fixture / "lang.toml", "no-graph-debug", False, 0, 0,
            build_flags=("-g",), levels=(2,), retain_polls=True)

    hosted_fixture = args.out / "hosted-project"
    shutil.rmtree(hosted_fixture, ignore_errors=True)
    shutil.copytree(scalar_fixture, hosted_fixture)
    hosted_manifest = hosted_fixture / "lang.toml"
    with hosted_manifest.open("a", encoding="utf-8") as manifest:
        manifest.write('\n[build.native]\nruntime = "hosted"\n')
    inspect(hosted_manifest, "no-graph-hosted", False, 0, 0,
            levels=(2,), retain_polls=True)

    # The real timezone source is the performance motivation: Vec[u8] and
    # string-only containers cannot create GC graph nodes. Inspect LLVM only;
    # do not rerun the long timezone suite here.
    tz_manifest = args.root / NO_GRAPH_TIMEZONE
    tz_out = args.out / "timezone-no-graph"
    shutil.rmtree(tz_out, ignore_errors=True)
    tz_out.mkdir(parents=True)
    emit = run([args.helper, "--project", tz_manifest, "--opt", 2,
                "--out-object", tz_out / "program.o",
                "--out-llvm", tz_out / "after.ll",
                "--out-llvm-before", tz_out / "before.ll",
                "--format", "json"], env=env)
    report["timezone_no_graph"]["emit"] = emit
    ok(emit, "timezone LLVM emit")
    assert json.loads(emit["stdout"])["status"] == "passed", emit
    llvm = (tz_out / "before.ll").read_text(encoding="utf-8")
    try:
        poll = check_gc_poll_contract(llvm)
    except ContractError as error:
        raise RuntimeError(f"timezone-no-graph O2: {error}") from error
    facts = {
        "init_calls": calls(llvm, "lang_gc_program_init_v1"),
        "register_calls": calls(llvm, "lang_gc_program_register_v1"),
        "world_register_calls": calls(llvm, "lang_gc_world_register_v1"),
        "finish_calls": calls(llvm, "lang_gc_program_finish_v1"),
        "poll_sites": poll["sites"],
        "poll_functions": poll["functions"],
        "poll_positions_exact": poll["positions_exact"],
        "controller_poll_calls": poll["controller_calls"],
        "direct_poll_calls": (poll["direct_world_calls"] +
                              poll["direct_pressure_calls"] +
                              poll["inline_word_loads"]),
        "critical_calls": calls(llvm, "lang_gc_program_enter_critical_v1"),
    }
    report["timezone_no_graph"]["llvm"] = facts
    assert facts["init_calls"] == 0, facts
    assert facts["register_calls"] == 0, facts
    assert facts["world_register_calls"] == 0, facts
    assert facts["finish_calls"] > 0, facts
    assert facts["poll_sites"] > 0, facts
    assert facts["poll_positions_exact"], facts
    assert facts["controller_poll_calls"] == facts["poll_sites"], facts
    assert facts["direct_poll_calls"] == 0, facts
    report["timezone_no_graph"]["status"] = "passed"
    report["status"] = "passed"
    (args.out / "summary.json").write_text(
        json.dumps(report, ensure_ascii=False, indent=2) + "\n")
    print(json.dumps({"status": report["status"], "cases": list(report["cases"]),
                      "timezone_no_graph": report["timezone_no_graph"]["status"]}))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
