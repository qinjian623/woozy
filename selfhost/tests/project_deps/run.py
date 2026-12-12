#!/usr/bin/env python3
"""Build and run the isolated app/wzcc/projectdeps tests.

The test project imports compiler/wzcc/projectdeps (which brings in the real
project loader, manifest loader and dependencylock) plus std/*, so the fixture
workspaces are loaded with production code. Each selected opt level builds a
fresh binary; the binary creates real workspaces under /tmp and covers:

* the diamond tree (root, transitive children, deterministic order, `(*)` on
  the repeated expansion),
* --depth 0/1/2, --duplicates, --stdlib and --format json,
* --check-lock for the missing, in-sync and stale states,
* regression cases: manifests of declared-but-unimported dependencies are
  loaded recursively, distinct directories declaring the same package.name are
  both reported as duplicates, and a node first seen at a --depth frontier can
  still expand later at a shallower depth.

Captured DEPS_JSON documents are parsed with the standard library and checked
for the documented schema, package graph, duplicate referrers and lock status;
DEPS_SECTION blocks are compared exactly, so a passing exit code cannot hide a
wrong ordering, a missing diamond marker or a silently stale lock.

The binary looks for std/* at `<executable dir>/stdlib` (the installed layout),
so this runner links the selected compiler's stdlib beside the built program.
The default build also works with the C++ seed. Selfhost CTest builds the
compiler dependencies separately with --source-make.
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
# Two native builds of a project that pulls in the real project loader; the
# stage0 self-hosted compiler needs several minutes per build at O0 and O2.
DEFAULT_TIMEOUT = 3600.0

LOCK_STATUSES = {"in-sync", "missing", "stale", "unsupported", "error"}

MAIN_TREE = """\
root_probe (lang.toml)
├── dep_a (deps/dep_a/lang.toml)
│   └── dep_shared (deps/dep_shared/lang.toml)
└── dep_b (deps/dep_b/lang.toml)
    └── dep_shared (deps/dep_shared/lang.toml) (*)
summary: packages 4, duplicates 1, lockfile: missing
"""

DECLARED_TREE = """\
declared_root (lang.toml)
└── dep_a (deps/a/lang.toml)
    └── dep_b (deps/b/lang.toml)
summary: packages 3, duplicates 0, lockfile: missing
"""

NAMES_TREE = """\
names_root (lang.toml)
├── dep_a (deps/a/lang.toml)
│   └── shared_v1 -> shared (deps/shared_v1/lang.toml)
└── dep_b (deps/b/lang.toml)
    └── shared_v2 -> shared (deps/shared_v2/lang.toml)
summary: packages 5, duplicates 2, lockfile: missing
"""

NAMES_DUPLICATES = """\
names_root (lang.toml)
duplicate shared (deps/shared_v1/lang.toml) referenced by dep_a
duplicate shared (deps/shared_v2/lang.toml) referenced by dep_b
summary: packages 5, duplicates 2, lockfile: missing
"""

DEPTH_TRUNCATED_TREE = """\
depth_root (lang.toml)
├── dep_a (deps/a/lang.toml)
│   └── shared (deps/shared/lang.toml)
└── shared (deps/shared/lang.toml)
    └── leaf (deps/leaf/lang.toml)
summary: packages 4, duplicates 1, lockfile: missing
"""

DEPTH_FULL_TREE = """\
depth_root (lang.toml)
├── dep_a (deps/a/lang.toml)
│   └── shared (deps/shared/lang.toml)
│       └── leaf (deps/leaf/lang.toml)
└── shared (deps/shared/lang.toml) (*)
summary: packages 4, duplicates 1, lockfile: missing
"""

EXPECTED_SECTIONS = {
    "main": MAIN_TREE,
    "declared": DECLARED_TREE,
    "names": NAMES_TREE,
    "names_duplicates": NAMES_DUPLICATES,
    "depth_truncated": DEPTH_TRUNCATED_TREE,
    "depth_full": DEPTH_FULL_TREE,
}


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


def string_list(value: object, label: str, owner: str) -> list[str]:
    if not isinstance(value, list) or not all(isinstance(x, str) for x in value):
        fail(f"{label}: {owner} is not a string array: {value!r}")
    return value


def require_string(mapping: dict, key: str, label: str) -> str:
    value = mapping.get(key)
    if not isinstance(value, str):
        fail(f"{label}: missing string field {key!r} in {mapping!r}")
    return value


def check_document(doc: dict, label: str) -> None:
    if doc.get("schema_version") != 1:
        fail(f"{label}: schema_version is not 1\n{doc}")
    root = doc.get("root")
    if not isinstance(root, str):
        fail(f"{label}: root is not a string\n{doc}")
    lock = doc.get("lock_status")
    if lock not in LOCK_STATUSES:
        fail(f"{label}: lock_status {lock!r} is not documented\n{doc}")
    if not isinstance(doc.get("ok"), bool):
        fail(f"{label}: ok is not a bool\n{doc}")
    packages = doc.get("packages")
    duplicates = doc.get("duplicates")
    if not isinstance(packages, list) or not isinstance(duplicates, list):
        fail(f"{label}: packages/duplicates are not arrays\n{doc}")

    names: set[tuple[str, str]] = set()
    roots: list[str] = []
    for package in packages:
        if not isinstance(package, dict):
            fail(f"{label}: package entry is not an object\n{package!r}")
        name = require_string(package, "name", label)
        manifest = require_string(package, "manifest", label)
        is_root = package.get("is_root")
        if not isinstance(is_root, bool):
            fail(f"{label}: is_root is not a bool\n{package!r}")
        dependencies = package.get("dependencies")
        if not isinstance(dependencies, list):
            fail(f"{label}: dependencies is not an array\n{package!r}")
        edges = []
        for dependency in dependencies:
            if not isinstance(dependency, dict):
                fail(f"{label}: dependency is not an object\n{dependency!r}")
            edges.append((
                require_string(dependency, "name", label),
                require_string(dependency, "kind", label),
                require_string(dependency, "path", label)))
        if edges != sorted(edges):
            fail(f"{label}: dependencies of {name} are not sorted\n{edges!r}")
        stdlib = string_list(package.get("stdlib_imports"), label,
                             "stdlib_imports")
        if stdlib != sorted(stdlib):
            fail(f"{label}: stdlib imports of {name} are not sorted\n{stdlib!r}")
        # Two distinct directories may legitimately declare the same
        # package.name; identity is the (name, manifest) pair.
        identity = (name, manifest)
        if identity in names:
            fail(f"{label}: package {name!r} at {manifest!r} is listed twice")
        names.add(identity)
        if is_root:
            roots.append(name)
            if root != name:
                fail(f"{label}: root {root!r} disagrees with package {name!r}")
            if manifest != "lang.toml":
                fail(f"{label}: root manifest {manifest!r} is not lang.toml")
    if packages and len(roots) != 1:
        fail(f"{label}: expected exactly one root package, got {roots!r}")
    if not packages and root != "":
        fail(f"{label}: empty package list must keep an empty root\n{doc}")

    for duplicate in duplicates:
        if not isinstance(duplicate, dict):
            fail(f"{label}: duplicate entry is not an object\n{duplicate!r}")
        name = require_string(duplicate, "name", label)
        require_string(duplicate, "path", label)
        referrers = string_list(duplicate.get("referrers"), label, "referrers")
        if not referrers or referrers != sorted(referrers):
            fail(f"{label}: duplicate {name} referrers are not sorted\n"
                 f"{referrers!r}")


def packages_by_name(doc: dict) -> dict[str, dict]:
    return {package["name"]: package for package in doc["packages"]}


def dependency_tuples(package: dict) -> list[tuple[str, str, str]]:
    return [(d["name"], d["kind"], d["path"])
            for d in package["dependencies"]]


def check_inspect(doc: dict, label: str) -> None:
    if doc.get("root") != "root_probe":
        fail(f"{label}: root is {doc.get('root')!r}\n{doc}")
    if doc.get("lock_status") != "missing" or doc.get("ok") is not True:
        fail(f"{label}: unexpected status for the missing lock\n{doc}")
    packages = packages_by_name(doc)
    expected = {"root_probe", "dep_a", "dep_b", "dep_shared"}
    if set(packages) != expected:
        fail(f"{label}: package set {sorted(packages)} != {sorted(expected)}")
    names = [package["name"] for package in doc["packages"]]
    if names != sorted(names):
        fail(f"{label}: packages are not sorted by name\n{names!r}")

    root = packages["root_probe"]
    if root["manifest"] != "lang.toml" or not root["is_root"]:
        fail(f"{label}: bad root package\n{root}")
    if dependency_tuples(root) != [
            ("dep_a", "source", "deps/dep_a"),
            ("dep_b", "source", "deps/dep_b")]:
        fail(f"{label}: bad root dependencies\n{root}")
    if root["stdlib_imports"] != ["std/io"]:
        fail(f"{label}: bad root stdlib imports\n{root}")

    for name in ("dep_a", "dep_b"):
        package = packages[name]
        if package["manifest"] != f"deps/{name}/lang.toml" or package["is_root"]:
            fail(f"{label}: bad {name} package\n{package}")
        if dependency_tuples(package) != [
                ("dep_shared", "source", "deps/dep_shared")]:
            fail(f"{label}: bad {name} dependencies\n{package}")
    if packages["dep_a"]["stdlib_imports"] != ["std/vec"]:
        fail(f"{label}: bad dep_a stdlib imports\n{packages['dep_a']}")
    if packages["dep_b"]["stdlib_imports"] != ["std/io", "std/vec"]:
        fail(f"{label}: bad dep_b stdlib imports\n{packages['dep_b']}")

    shared = packages["dep_shared"]
    if shared["manifest"] != "deps/dep_shared/lang.toml" or shared["is_root"]:
        fail(f"{label}: bad dep_shared package\n{shared}")
    if shared["dependencies"]:
        fail(f"{label}: dep_shared must have no package dependencies\n{shared}")
    if shared["stdlib_imports"] != ["std/io", "std/vec"]:
        fail(f"{label}: bad dep_shared stdlib imports\n{shared}")

    if len(doc["duplicates"]) != 1:
        fail(f"{label}: expected exactly one duplicate\n{doc['duplicates']}")
    duplicate = doc["duplicates"][0]
    if (duplicate["name"], duplicate["path"], duplicate["referrers"]) != (
            "dep_shared", "deps/dep_shared/lang.toml", ["dep_a", "dep_b"]):
        fail(f"{label}: bad duplicate entry\n{duplicate}")


def check_declared(doc: dict, label: str) -> None:
    packages = packages_by_name(doc)
    if set(packages) != {"declared_root", "dep_a", "dep_b"}:
        fail(f"{label}: unimported dependency graph is incomplete\n{doc}")
    if doc["root"] != "declared_root" or doc["ok"] is not True:
        fail(f"{label}: bad declared root document\n{doc}")
    if dependency_tuples(packages["dep_a"]) != [
            ("dep_b", "source", "deps/b")]:
        fail(f"{label}: dep_a lost its declared dependency\n"
             f"{packages['dep_a']}")
    if packages["dep_b"]["dependencies"]:
        fail(f"{label}: dep_b must be a leaf\n{packages['dep_b']}")
    if doc["duplicates"]:
        fail(f"{label}: declared graph has no duplicates\n{doc['duplicates']}")


def check_names(doc: dict, label: str) -> None:
    identities = {(package["name"], package["manifest"])
                  for package in doc["packages"]}
    expected_packages = {
        ("names_root", "lang.toml"),
        ("dep_a", "deps/a/lang.toml"),
        ("dep_b", "deps/b/lang.toml"),
        ("shared", "deps/shared_v1/lang.toml"),
        ("shared", "deps/shared_v2/lang.toml"),
    }
    if identities != expected_packages:
        fail(f"{label}: unexpected same-name packages\n{identities!r}")
    if doc["root"] != "names_root" or doc["ok"] is not True:
        fail(f"{label}: bad names root document\n{doc}")
    duplicates = doc["duplicates"]
    if len(duplicates) != 2:
        fail(f"{label}: expected both same-name paths as duplicates\n"
             f"{duplicates}")
    got = {(d["name"], d["path"], tuple(d["referrers"])) for d in duplicates}
    expected = {
        ("shared", "deps/shared_v1/lang.toml", ("dep_a",)),
        ("shared", "deps/shared_v2/lang.toml", ("dep_b",)),
    }
    if got != expected:
        fail(f"{label}: wrong same-name duplicates\n{got!r}")


def check_depth(doc: dict, label: str) -> None:
    packages = packages_by_name(doc)
    if set(packages) != {"depth_root", "dep_a", "shared", "leaf"}:
        fail(f"{label}: bad depth fixture packages\n{doc}")
    if len(doc["duplicates"]) != 1 or \
            doc["duplicates"][0]["name"] != "shared":
        fail(f"{label}: depth fixture duplicates are wrong\n"
             f"{doc['duplicates']}")


def check_broken(doc: dict, label: str) -> None:
    if doc["ok"] is not False or doc["packages"] or doc["duplicates"]:
        fail(f"{label}: broken manifest document is wrong\n{doc}")
    message = doc.get("error")
    if not isinstance(message, str) or \
            "cannot load dependency manifest deps/broken/lang.toml" not in message:
        fail(f"{label}: broken manifest message is wrong\n{doc}")


def parse_documents(stdout: str, label: str) -> dict[str, dict]:
    documents: dict[str, dict] = {}
    for line in stdout.splitlines():
        if not line.startswith("DEPS_JSON\t"):
            continue
        fields = line.split("\t", 2)
        if len(fields) != 3:
            fail(f"{label}: malformed DEPS_JSON line {line!r}")
        name, payload = fields[1], fields[2]
        if [ch for ch in payload if ord(ch) < 0x20]:
            fail(f"{label}: raw control character in {name} JSON\n{payload!r}")
        try:
            documents[name] = json.loads(payload)
        except json.JSONDecodeError as error:
            fail(f"{label}: invalid {name} JSON {error}\n{payload!r}")
    return documents


def parse_sections(stdout: str, label: str) -> dict[str, str]:
    sections: dict[str, str] = {}
    current: str | None = None
    lines: list[str] = []
    for line in stdout.splitlines():
        if line.startswith("DEPS_SECTION\t"):
            fields = line.split("\t")
            if len(fields) != 3:
                fail(f"{label}: malformed DEPS_SECTION line {line!r}")
            name, marker = fields[1], fields[2]
            if marker == "BEGIN":
                if current is not None:
                    fail(f"{label}: nested DEPS_SECTION {name!r}")
                current = name
                lines = []
                continue
            if marker == "END":
                if current != name:
                    fail(f"{label}: mismatched DEPS_SECTION end {line!r}")
                sections[name] = "\n".join(lines) + "\n"
                current = None
                continue
            fail(f"{label}: unknown DEPS_SECTION marker {line!r}")
            continue
        if current is not None:
            lines.append(line)
    if current is not None:
        fail(f"{label}: unterminated DEPS_SECTION {current!r}")
    return sections


def check_sections(stdout: str, label: str) -> None:
    sections = parse_sections(stdout, label)
    for name, expected in EXPECTED_SECTIONS.items():
        if name not in sections:
            fail(f"{label}: missing text section {name!r}\nstdout:\n{stdout}")
        if sections[name] != expected:
            fail(f"{label}: {name} text mismatch\nexpected:\n{expected!r}\n"
                 f"actual:\n{sections[name]!r}")


def check_run(result: subprocess.CompletedProcess[str], opt: str) -> None:
    label = f"O{opt}"
    expect_ok(result, label)
    stdout = result.stdout
    stderr = result.stderr
    if "PROJECT_DEPS passed=" not in stdout or " failed=0" not in stdout:
        fail(f"{label}: missing passing summary\nstdout:\n{stdout}")
    if "FAIL\t" in stdout:
        fail(f"{label}: reported a failing case\nstdout:\n{stdout}")
    if stderr.strip():
        fail(f"{label}: unexpected stderr\nstderr:\n{stderr}")
    check_sections(stdout, label)

    documents = parse_documents(stdout, label)
    for name in ("inspect", "check_missing", "check_sync", "check_stale",
                 "load_error", "declared", "names", "depth", "broken"):
        if name not in documents:
            fail(f"{label}: missing {name} JSON document\nstdout:\n{stdout}")
    for name, document in documents.items():
        check_document(document, f"{label} {name}")

    check_inspect(documents["inspect"], f"{label} inspect")
    check_declared(documents["declared"], f"{label} declared")
    check_names(documents["names"], f"{label} names")
    check_depth(documents["depth"], f"{label} depth")
    check_broken(documents["broken"], f"{label} broken")

    if documents["check_missing"]["lock_status"] != "missing" or \
            documents["check_missing"]["ok"] is not False:
        fail(f"{label}: check_missing document is wrong\n"
             f"{documents['check_missing']}")
    if documents["check_sync"]["lock_status"] != "in-sync" or \
            documents["check_sync"]["ok"] is not True:
        fail(f"{label}: check_sync document is wrong\n"
             f"{documents['check_sync']}")
    if documents["check_stale"]["lock_status"] != "stale" or \
            documents["check_stale"]["ok"] is not False:
        fail(f"{label}: check_stale document is wrong\n"
             f"{documents['check_stale']}")
    error = documents["load_error"]
    if error["ok"] is not False or error["packages"] or error["duplicates"]:
        fail(f"{label}: load_error document is wrong\n{error}")
    if not isinstance(error.get("error"), str) or not error["error"]:
        fail(f"{label}: load_error lost the message\n{error}")


def build_and_run(work: Path, compiler: Path, stdlib: Path,
                  opts: list[str], timeout: float, source_make: bool) -> int:
    manifest = str(HERE / "lang.toml")
    build_args = ["--source-make", "--jobs", str(min(8, os.cpu_count() or 4))] if source_make else []
    for opt in opts:
        out = work / f"opt{opt}"
        built = run([str(compiler), "build", "--project", manifest,
                     "--backend", "native", "--opt", opt,
                     "--out-dir", str(out), *build_args],
                    f"build O{opt}", timeout)
        expect_ok(built, f"build O{opt}")
        program = out / "program"
        if not program.is_file():
            fail(f"O{opt}: missing {program}")
        # The front end resolves std/* relative to the running executable, the
        # same layout an installed compiler uses.
        link = out / "stdlib"
        if link.is_symlink() or link.exists():
            link.unlink()
        os.symlink(stdlib, link, target_is_directory=True)
        tested = run([str(program)], f"tests O{opt}", timeout, cwd=work)
        check_run(tested, opt)
        print(f"PASS: project deps inspector O{opt}", flush=True)
    print("PASS: project dependency graph, recursive declared manifests, "
          "duplicate names, stdlib imports, depth limiting and lockfile "
          f"auditing at {', '.join('O' + opt for opt in opts)}")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--woozyc", default=os.environ.get("WOOZYC", str(DEFAULT_STAGE0)),
        help="stage0 compiler (default: $WOOZYC or the local bundle)")
    parser.add_argument(
        "--work-dir", default=None,
        help="keep build output in this directory (default: a fresh temporary "
             "directory that is removed afterwards)")
    parser.add_argument(
        "--opt", choices=("0", "2"), action="append", default=None,
        help="optimization level(s) to run (default: 0 and 2)")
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
    opts = args.opt or ["0", "2"]

    stdlib = compiler.parent / "stdlib"
    if not stdlib.is_dir():
        stdlib = ROOT / "stdlib"
    if not stdlib.is_dir():
        fail(f"stdlib directory missing next to {compiler} and at {ROOT / 'stdlib'}")

    print(f"woozyc: {compiler}")
    print(f"stdlib: {stdlib.resolve()}")
    if args.work_dir:
        work = Path(args.work_dir).expanduser().resolve()
        work.mkdir(parents=True, exist_ok=True)
        print(f"work-dir (kept): {work}")
        return build_and_run(work, compiler, stdlib.resolve(), opts,
                             args.timeout, args.source_make)
    with tempfile.TemporaryDirectory(prefix="wz-project-deps-") as temporary:
        work = Path(temporary)
        print(f"work-dir (temporary): {work}")
        return build_and_run(work, compiler, stdlib.resolve(), opts,
                             args.timeout, args.source_make)


if __name__ == "__main__":
    raise SystemExit(main())
