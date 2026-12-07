#!/usr/bin/env python3
"""Check this development package; this is not a language compiler.

Uses the Python standard library. The schema checker supports only the JSON
Schema keywords used by this package; unknown keywords fail explicitly.
It is not a general JSON Schema implementation or a binding conformance test.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
VCS_DIRECTORIES = {".git", ".hg", ".svn", ".bzr", "CVS", "_darcs"}
DOCUMENTATION_ALIASES = {"E_CAP": "E_CAPABILITY_UNAVAILABLE"}


def require(ok, message):
    if not ok:
        raise ValueError(message)


def is_generated_directory(path):
    # Root build/ and build-*/ are the package's reserved CMake output locations
    # (.gitignore); nested build trees are recognized by their CMake markers.
    if path.parent == ROOT and (path.name == "build" or
                                path.name.startswith(("build-", "build_"))):
        return True
    return (path / "CMakeCache.txt").is_file() or (path / "CMakeFiles").is_dir()


def package_files():
    """Return development-package files, excluding generated or VCS data."""
    files = []
    for current, directories, names in os.walk(ROOT):
        directory = Path(current)
        directories[:] = sorted(
            name for name in directories
            if name not in VCS_DIRECTORIES
            and not is_generated_directory(directory / name))
        files.extend(directory / name for name in sorted(names))
    return files


def read_json(path):
    return json.loads((ROOT / path).read_text(encoding="utf-8"))


def schema_check(value, schema, document, location="$", depth=0):
    require(depth < 100, f"schema nesting limit at {location}")
    supported = {"$schema", "$id", "$defs", "$ref", "title", "description",
                 "type", "const", "enum", "anyOf", "properties", "required",
                 "additionalProperties", "items", "pattern", "minimum", "minLength"}
    require(not (set(schema) - supported), f"unsupported schema keys: {set(schema)-supported}")
    if "$ref" in schema:
        ref = schema["$ref"]
        require(ref.startswith("#/$defs/"), "only local defs references supported")
        return schema_check(value, document["$defs"][ref.split("/")[-1]], document, location, depth+1)
    if "anyOf" in schema:
        for item in schema["anyOf"]:
            try:
                schema_check(value, item, document, location, depth+1)
                break
            except ValueError:
                continue
        else:
            raise ValueError(f"anyOf mismatch at {location}")
    if "type" in schema:
        matches = {"object": isinstance(value, dict), "array": isinstance(value, list),
                   "string": isinstance(value, str), "integer": type(value) is int,
                   "boolean": type(value) is bool, "null": value is None}
        require(matches.get(schema["type"], False), f"type mismatch at {location}")
    encode = lambda x: json.dumps(x, ensure_ascii=False, sort_keys=True)
    if "const" in schema:
        require(encode(value) == encode(schema["const"]), f"const mismatch at {location}")
    if "enum" in schema:
        require(any(encode(value) == encode(x) for x in schema["enum"]), f"enum mismatch at {location}")
    if isinstance(value, dict):
        require(set(schema.get("required", [])) <= set(value), f"missing keys at {location}")
        props = schema.get("properties", {})
        if schema.get("additionalProperties") is False:
            require(set(value) <= set(props), f"unexpected keys at {location}")
        for key, child in value.items():
            if key in props:
                schema_check(child, props[key], document, location+"."+key, depth+1)
    if isinstance(value, list) and "items" in schema:
        for i, child in enumerate(value):
            schema_check(child, schema["items"], document, f"{location}[{i}]", depth+1)
    if isinstance(value, str):
        if "pattern" in schema:
            require(re.search(schema["pattern"], value) is not None, f"pattern mismatch at {location}")
        if "minLength" in schema:
            require(len(value) >= schema["minLength"], f"short string at {location}")
    if "minimum" in schema:
        require(value >= schema["minimum"], f"minimum mismatch at {location}")


def check_markdown():
    count = 0
    for path in package_files():
        if path.suffix != ".md":
            continue
        text = path.read_text(encoding="utf-8")
        fence = None
        ordinary = []
        for line in text.splitlines():
            match = re.match(r"^\s*(`{3,}|~{3,})", line)
            if match:
                marker = match.group(1)
                if fence is None:
                    fence = marker
                elif marker[0] == fence[0] and len(marker) >= len(fence):
                    fence = None
                continue
            if fence is None:
                ordinary.append(line)
        require(fence is None, f"unclosed fence in {path.relative_to(ROOT)}")
        prose = re.sub(r"(`+)(.*?)\1", "", "\n".join(ordinary), flags=re.S)
        for target in re.findall(r"\[[^\]\n]*\]\(([^\s)]+)\)", prose):
            if re.match(r"^[A-Za-z][A-Za-z0-9+.-]*:", target) or target.startswith("#"):
                continue
            file_part = target.split("#", 1)[0]
            require((path.parent / file_part).exists(), f"broken link {target} in {path.relative_to(ROOT)}")
        count += 1
    return count


def check_tasks():
    tasks = read_json("contracts/tasks.json")["tasks"]
    by_id = {t["id"]: t for t in tasks}
    require(len(by_id) == len(tasks), "duplicate task ID")
    require({f"T{i:02d}" for i in range(13)} <= by_id.keys(), "missing baseline task")
    visited, active = set(), set()
    def visit(tid):
        require(tid in by_id, f"unknown task {tid}")
        require(tid not in active, f"cyclic task dependency at {tid}")
        if tid in visited:
            return
        active.add(tid)
        for dep in by_id[tid]["depends_on"]:
            visit(dep)
        active.remove(tid)
        visited.add(tid)
    for task in tasks:
        visit(task["id"])
        require(task["primary_role"] != task["backup_role"], "primary/backup role collision")
        for path in task["read"]:
            require((ROOT/path).is_file(), f"missing task input {path}")
    return by_id


def check_baseline():
    manifest = read_json("contracts/baseline.manifest.json")
    for file in manifest["files"]:
        path = ROOT/"baseline"/file["path"]
        require(path.is_file(), f"missing baseline {file['path']}")
        require(hashlib.sha256(path.read_bytes()).hexdigest() == file["sha256"], f"baseline modified {file['path']}")
    return len(manifest["files"])


def check_syntax_cases():
    historical = read_json("baseline/validation.json")
    cases = [("baseline/"+x["path"], x["expected_syntax"]) for x in historical["sample_results"]]
    cases += [(x["path"], x["syntax"]) for x in read_json("contracts/test-cases.json")["cases"]]
    checker = ROOT/"baseline/tools/check_syntax.py"
    run = subprocess.run([sys.executable, str(checker), "--json"] + [x[0] for x in cases],
                         cwd=ROOT, text=True, capture_output=True)
    require(run.returncode in (0, 1), f"checker failed: {run.stderr}")
    data = json.loads(run.stdout)
    actual = {f["path"]: "accept" if f["accepted"] else "reject" for f in data["files"]}
    details = []
    for path, expected in cases:
        require(actual.get(path) == expected, f"syntax mismatch for {path}: {actual.get(path)} != {expected}")
        details.append({"path": path, "expected": expected, "actual": actual[path]})
    selftest = subprocess.run([sys.executable, str(checker), "--self-test"], cwd=ROOT,
                              text=True, capture_output=True)
    require(selftest.returncode == 0, f"baseline self-test failed: {selftest.stdout}\n{selftest.stderr}")
    return {"case_count":len(cases),"matched":len(details),"details":details,
            "self_test_output":selftest.stdout.strip(),"self_test_exit_code":selftest.returncode}


def _strip_comments(text):
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def _split_top_level(text, sep=","):
    parts = []
    start = 0
    brace = 0
    bracket = 0
    paren = 0
    in_string = False
    escaped = False
    for index, ch in enumerate(text):
        if in_string:
            if escaped:
                escaped = False
            elif ch == "\\":
                escaped = True
            elif ch == '"':
                in_string = False
            continue
        if ch == '"':
            in_string = True
        elif ch == "{":
            brace += 1
        elif ch == "}":
            brace -= 1
        elif ch == "[":
            bracket += 1
        elif ch == "]":
            bracket -= 1
        elif ch == "(":
            paren += 1
        elif ch == ")":
            paren -= 1
        elif ch == sep and brace == 0 and bracket == 0 and paren == 0:
            parts.append(text[start:index])
            start = index + 1
    parts.append(text[start:])
    return parts


def _parse_wz_enum(text, enum_name):
    match = re.search(
        rf"\bpub\s+enum\s+{re.escape(enum_name)}\s*\{{(.*?)\}}",
        _strip_comments(text),
        flags=re.S,
    )
    require(match is not None, f"missing selfhost enum {enum_name}")
    members = [item.strip() for item in match.group(1).split(";") if item.strip()]
    return members


def _parse_wz_kind_id_func(text, func_name, enum_name):
    match = re.search(
        rf"\bpub\s+func\s+{re.escape(func_name)}\b[^{{]*\{{(.*?)\n\}}",
        _strip_comments(text),
        flags=re.S,
    )
    require(match is not None, f"missing selfhost function {func_name}")
    mapping = {}
    for name, value in re.findall(
        rf"case\s+{re.escape(enum_name)}\.([A-Za-z0-9_]+)\s*:\s*return\s+(\d+)\s*;",
        match.group(1),
    ):
        require(name not in mapping, f"duplicate case {enum_name}.{name} in {func_name}")
        mapping[name] = int(value)
    return mapping


def _extract_balanced_calls(text, name):
    results = []
    marker = name + "("
    pos = 0
    while True:
        start = text.find(marker, pos)
        if start < 0:
            break
        index = start + len(marker)
        depth = 1
        in_string = False
        escaped = False
        while index < len(text) and depth > 0:
            ch = text[index]
            if in_string:
                if escaped:
                    escaped = False
                elif ch == "\\":
                    escaped = True
                elif ch == '"':
                    in_string = False
            else:
                if ch == '"':
                    in_string = True
                elif ch == "(":
                    depth += 1
                elif ch == ")":
                    depth -= 1
            index += 1
        require(depth == 0, f"unterminated {name}(...) call")
        results.append(text[start + len(marker):index - 1])
        pos = index
    return results


def _parse_selfhost_system_operations(text):
    clean = _strip_comments(text)
    specs = {}
    for body in _extract_balanced_calls(clean, "OperationSpec"):
        fields = {}
        for part in _split_top_level(body):
            item = part.strip()
            if not item:
                continue
            key, value = item.split(":", 1)
            fields[key.strip()] = value.strip()
        op_id = int(fields["operation"], 0)
        name = json.loads(fields["name"])
        result = json.loads(fields["result"])
        param_text = fields["parameters"]
        require(param_text.startswith("[") and param_text.endswith("]"),
                f"malformed selfhost parameters for op {op_id}")
        params = tuple(json.loads(p.strip()) for p in _split_top_level(param_text[1:-1]) if p.strip())
        owner = json.loads(fields["owner"])
        type_arity = int(fields["type_arity"], 0)
        require(op_id not in specs, f"duplicate selfhost OperationSpec ordinal {op_id}")
        specs[op_id] = (name, result, params, owner, type_arity)
    return specs


def _extract_permission_grants(body, op_extractor):
    grants = set()
    # Split on top-level semicolons so each guard statement is paired as ops x modules.
    for statement in body.split(";"):
        ops = op_extractor(statement)
        paths = re.findall(r'logical_path\s*==\s*"([^"]+)"', statement)
        if ops and paths:
            for op_id in ops:
                for path in paths:
                    grants.add((op_id, path))
    return grants


def check_stage0_lock():
    lock = read_json("contracts/stage0.lock.json")
    require(lock.get("schema_version") == 1, "stage0.lock.json schema_version must be 1")
    require(lock.get("compiler_owner") == "selfhost",
            "stage0.lock.json compiler_owner must be 'selfhost'")
    cpp = lock.get("cpp_compiler", {})
    require(cpp.get("status") == "frozen", "stage0.lock.json cpp_compiler.status must be 'frozen'")
    stage0 = lock.get("stage0", {})
    mode = stage0.get("mode")
    require(mode in ("pinned_release", "pinned_release_or_transition"),
            f"invalid stage0.mode: {mode}")
    artifacts = stage0.get("artifacts", {})
    require("linux-x86_64" in artifacts, "stage0.lock.json missing linux-x86_64 artifact entry")
    for target, entry in artifacts.items():
        url = entry.get("url", "")
        sha = entry.get("archive_sha256", "")
        if mode == "pinned_release":
            require(url.startswith("https://"), f"pinned stage0 {target} requires https url")
            require(re.fullmatch(r"[0-9a-f]{64}", sha) is not None,
                    f"pinned stage0 {target} requires 64-hex sha256")
        elif url or sha:
            require(url.startswith("https://") and re.fullmatch(r"[0-9a-f]{64}", sha) is not None,
                    f"partially configured stage0 {target} entry")
    return {"compiler_owner": lock["compiler_owner"], "cpp_status": cpp["status"], "stage0_mode": mode}


def check_selfhost_contracts():
    """Verify internal contract consistency of the authoritative selfhost compiler.

    Because the C++ compiler under src/ and include/ is frozen as legacy reference
    (contracts/stage0.lock.json), selfhost is free to add new SystemOperations,
    AstKinds, TypeKinds, and permissions without mirroring them in C++.
    """
    sysop_wz = (ROOT / "selfhost/src/wzcc/system/system.wz").read_text(encoding="utf-8")
    access_wz = (ROOT / "selfhost/src/wzcc/system/access.wz").read_text(encoding="utf-8")
    model_wz = (ROOT / "selfhost/src/wzcc/model/model.wz").read_text(encoding="utf-8")
    kinds_wz = (ROOT / "selfhost/src/wzcc/frontcache/kinds.wz").read_text(encoding="utf-8")
    types_wz = (ROOT / "selfhost/src/wzcc/model/types.wz").read_text(encoding="utf-8")

    # 1. Selfhost SystemOperation table self-consistency (unique ordinals & names)
    wz_sysops = _parse_selfhost_system_operations(sysop_wz)
    require(len(wz_sysops) > 0, "selfhost/src/wzcc/system/system.wz has no operations")
    seen_names = set()
    for op_id, (name, result, params, owner, type_arity) in wz_sysops.items():
        require(name.startswith("__woozy_"), f"unexpected selfhost SystemOperation name {name}")
        require(name not in seen_names, f"duplicate selfhost SystemOperation name {name}")
        seen_names.add(name)
        require(bool(result) and bool(owner), f"incomplete selfhost SystemOperation {op_id}")

    # 2. Selfhost cross-module permission grants reference valid operation ordinals
    wz_allows = re.search(
        r"pub\s+func\s+allows_module\b[^{]*\{(.*?)\n\}",
        _strip_comments(access_wz),
        flags=re.S,
    )
    require(wz_allows is not None, "missing allows_module in selfhost/src/wzcc/system/access.wz")
    wz_grants = _extract_permission_grants(
        wz_allows.group(1),
        lambda s: [int(val) for val in re.findall(r"\boperation\s*==\s*(\d+)", s)],
    )
    unknown_ops = sorted({op_id for op_id, _ in wz_grants} - set(wz_sysops))
    require(not unknown_ops,
            f"selfhost/src/wzcc/system/access.wz references unknown SystemOperation IDs: {unknown_ops}")

    # 3. Selfhost AstKind enum <-> ast_kind_id <-> frontcache/kinds.wz 1:1 consistency
    wz_ast_members = _parse_wz_enum(model_wz, "AstKind")
    expected_ast_ids = {name: idx for idx, name in enumerate(wz_ast_members)}
    wz_ast_ids = _parse_wz_kind_id_func(model_wz, "ast_kind_id", "AstKind")
    require(
        wz_ast_ids == expected_ast_ids,
        "ast_kind_id mismatch against AstKind enum in selfhost/src/wzcc/model/model.wz",
    )
    fc_ast_match = re.search(
        r"func\s+ast_kind\b[^{]*\{(.*?)\n\}",
        _strip_comments(kinds_wz),
        flags=re.S,
    )
    require(fc_ast_match is not None, "missing ast_kind in selfhost/src/wzcc/frontcache/kinds.wz")
    fc_ast_ids = {
        name: int(val)
        for val, name in re.findall(
            r"case\s+(\d+)\s*:\s*return\s+model\.AstKind\.([A-Za-z0-9_]+)\s*;",
            fc_ast_match.group(1),
        )
    }
    # AstKind.Error is intentionally excluded from frontcache deserialization.
    expected_fc_ast = {name: val for name, val in expected_ast_ids.items() if name != "Error"}
    require(
        fc_ast_ids == expected_fc_ast,
        f"frontcache/kinds.wz ast_kind mismatch: diff={set(fc_ast_ids.items()) ^ set(expected_fc_ast.items())}",
    )

    # 4. Selfhost TypeKind enum <-> type_kind_id 1:1 consistency
    wz_type_members = _parse_wz_enum(types_wz, "TypeKind")
    expected_type_ids = {name: idx for idx, name in enumerate(wz_type_members)}
    wz_type_ids = _parse_wz_kind_id_func(types_wz, "type_kind_id", "TypeKind")
    require(
        wz_type_ids == expected_type_ids,
        "type_kind_id mismatch against TypeKind enum in selfhost/src/wzcc/model/types.wz",
    )

    return {
        "stage0": check_stage0_lock(),
        "system_operations": len(wz_sysops),
        "system_operation_grants": len(wz_grants),
        "ast_kinds": len(wz_ast_members),
        "type_kinds": len(wz_type_members),
    }


def validate():
    files = package_files()
    parsed = 0
    for path in files:
        if path.suffix != ".json" or path.name == "package_validation.json":
            continue
        json.loads(path.read_text(encoding="utf-8"))
        parsed += 1
    pairs = [("diagnostic.schema.json", "diagnostic.example.json"),
             ("test-cases.schema.json", "test-cases.json")]
    for schema_name, data_name in pairs:
        schema = read_json("contracts/"+schema_name)
        schema_check(read_json("contracts/"+data_name), schema, schema)
    by_id = check_tasks()
    codes = {c["code"] for c in read_json("contracts/diagnostic_codes.json")["codes"]}
    for path in files:
        relative = path.relative_to(ROOT)
        in_cpp = relative.parts[0] in {"src", "include"} and path.suffix in {".cpp", ".hpp"}
        in_selfhost = (len(relative.parts) >= 2 and
                       relative.parts[0] == "selfhost" and
                       relative.parts[1] == "src" and
                       path.suffix == ".wz")
        if not (in_cpp or in_selfhost):
            continue
        used = set(re.findall(r"\b[EW]_[A-Z][A-Z0-9_]*\b", path.read_text()))
        require(used <= codes, f"unregistered codes in {relative}: {used-codes}")
    for case in read_json("contracts/test-cases.json")["cases"]:
        require((ROOT/case["path"]).is_file(), f"missing test {case['path']}")
        require(set(case["required_tasks"]) <= set(by_id), "unknown case task")
        if "expected_diagnostic" in case:
            require(case["expected_diagnostic"] in codes, "unregistered diagnostic")
    for path in files:
        relative = path.relative_to(ROOT)
        if path.suffix == ".md" and "baseline" not in relative.parts:
            used = set(re.findall(r"\b[EW]_[A-Z][A-Z0-9_]*\b", path.read_text()))
            # Documentation may use only the explicitly listed aliases; all
            # other tokens require exact registration, including near-misses.
            used = {DOCUMENTATION_ALIASES.get(token, token) for token in used}
            require(used <= codes, f"unregistered codes in {relative}: {used-codes}")
    return {"status":"passed","scope":"development_package_consistency_only",
            "json_files":parsed,"schema_instance_pairs":len(pairs),
            "schema_engine":"standard_library_subset_for_keywords_used_in_this_package",
            "markdown_files":check_markdown(),"tasks":len(by_id),
            "baseline_files_unchanged":check_baseline(),
            "selfhost_contracts":check_selfhost_contracts(),
            "syntax":check_syntax_cases(),
            "not_executed":["C++ compiler build","type/effect/ownership checking",
                            "LLVM code generation",
                            "binding runtime conformance","target platform execution"]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--json", action="store_true")
    parser.add_argument("--write-report", action="store_true")
    args = parser.parse_args()
    try:
        report = validate()
    except (ValueError, OSError, KeyError, json.JSONDecodeError) as exc:
        print(json.dumps({"status":"failed","error":str(exc)},ensure_ascii=False))
        return 1
    if args.write_report:
        (ROOT/"package_validation.json").write_text(json.dumps(report,ensure_ascii=False,indent=2)+"\n")
    if args.json:
        print(json.dumps(report,ensure_ascii=False,indent=2))
    else:
        print(f"PASS: {report['tasks']} tasks; {report['schema_instance_pairs']} schema instances; "
              f"{report['markdown_files']} Markdown files; {report['syntax']['matched']} syntax classifications.")
        print(report['syntax']['self_test_output'])
        print("Scope: document/package checks only; compiler/runtime execution NOT performed.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
