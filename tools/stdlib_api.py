#!/usr/bin/env python3
"""Compare native stdlib declarations using the self-hosted compiler's doc catalog."""

import argparse
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
BASELINE = ROOT / "tools/stdlib_api.json"
MANIFEST = """schema_version = 1
[package]
name = "std"
source_root = "src"
entry = "app"
[build]
backend = "native"
word_bits = 64
"""

# doc flattens whitespace in signatures. Drop comments before a line comment
# loses its terminating newline. Preserve both forms of Woozy string literal.
TRIVIA = re.compile(r'"(?:[^"\\\n]|\\.)*"|`[^`]*`|//[^\n]*|/\*.*?\*/', re.S)
IMPORT = re.compile(r'\s*import\s*"([\w/.-]+)"(?:\s*as\s+(\w+))?\s*;')
PRIMITIVES = set("bool string i8 i16 i32 i64 isize u8 u16 u32 u64 usize f32 f64".split())


def prepare(source, output):
    files = {}
    for path in sorted(source.rglob("*")):
        if path.is_symlink():
            raise ValueError(f"symlink in stdlib: {path}")
        if path.suffix != ".wz" or not path.is_file():
            continue
        text = path.read_text(encoding="utf-8-sig")
        text = TRIVIA.sub(lambda m: " " if m[0].startswith("/") else m[0], text)
        dest = output / path.relative_to(source)
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_text(text, encoding="utf-8")
        # Imports are file-local. Compare the imported path even if the alias
        # changes, and never scan bodies or string literals for imports.
        aliases = {}
        package = re.match(r"\s*package\s+\w+\s*;", text)
        pos = package.end() if package else 0
        while match := IMPORT.match(text, pos):
            module, alias = match.groups()
            aliases[alias or module.rsplit("/", 1)[-1]] = module
            pos = match.end()
        if re.match(r"\s*import\b", text[pos:]):
            raise ValueError(f"{path}: unsupported import spelling")
        files[dest] = aliases
    if not files:
        raise ValueError(f"no .wz files under {source}")
    return files


def signature(item, aliases):
    value = item["signature"]
    if not re.fullmatch(r"[\w., ()\[\]]+", value):
        raise ValueError(f"unsupported signature {value!r}")
    value = re.sub(r"\s*([.(\[])\s*", r"\1", value)
    value = re.sub(r"\s*([)\]])", r"\1", value)
    value = re.sub(r"([)\]])(?=\w)", r"\1 ", value)
    value = re.sub(r"\s*,\s*", ", ", value)
    return re.sub(r"\b(\w+)\.", lambda m: aliases[m[1]] + ".", value)


def declarations(module, files):
    entries = {}
    traits = set()
    types = PRIMITIVES.copy()
    implementations = []

    def add(name, value):
        if not name or name in entries:
            raise ValueError(f"{module['name']}: empty or duplicate API name {name!r}")
        entries[name] = value

    for file in module["files"]:
        path = Path(file["path"])
        if not file["valid"] or file["diagnostics"]:
            raise ValueError(f"{module['name']}/{path.name}: {file['diagnostics']}")
        aliases = files.pop(path)
        for item in file["items"]:
            kind, name = item["kind"], item["name"]
            if kind == "impl":
                implementations.append(signature(item, aliases))
                continue
            if kind == "trait":
                traits.add(name)
            if kind in ("enum", "struct"):
                types.add(name)
            add(name, signature(item, aliases))
            # doc excludes private struct fields and includes all trait methods.
            for group in ("fields", "variants", "methods"):
                for member in item[group]:
                    add(name + "." + member["name"], signature(member, aliases))

    # doc emits even private impls. Track only simple implementations where
    # both the local public trait and the public target are known.
    for header in implementations:
        match = re.fullmatch(r"impl (\w+) for (\w+)", header)
        if match and match[1] in traits and match[2] in types:
            add(f"{match[1]}[{match[2]}]", header)
    return entries


def generate(compiler, source):
    with tempfile.TemporaryDirectory(prefix="woozy-api-") as temp:
        project = Path(temp).resolve()
        files = prepare(source, project / "src")
        manifest = project / "lang.toml"
        manifest.write_text(MANIFEST, encoding="utf-8")
        result = subprocess.run([compiler, "doc", "--project", manifest,
                                 "--format", "json", "--out-dir", project / "docs"],
                                text=True, capture_output=True, timeout=120)
        if result.returncode:
            raise ValueError(f"doc exited {result.returncode}: {result.stderr or result.stdout}")
        catalog = json.loads((project / "docs/api.json").read_text(encoding="utf-8"))
        modules = {}
        for module in catalog["modules"]:
            name = module["name"]
            if name in modules or not name.startswith("std/"):
                raise ValueError(f"unexpected or duplicate module {name!r}")
            entries = declarations(module, files)
            if entries:
                modules[name] = entries
        if files:
            raise ValueError(f"doc omitted source files: {list(files)}")
        return {"schema_version": 1, "modules": modules}


def load_baseline(path):
    def unique(pairs):
        result = {}
        for key, value in pairs:
            if key in result:
                raise ValueError(f"duplicate key {key!r} in {path}")
            result[key] = value
        return result

    data = json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=unique)
    modules = data["modules"]
    if not isinstance(modules, dict) or not all(
        isinstance(items, dict) and all(isinstance(s, str) for s in items.values())
        for items in modules.values()
    ):
        raise ValueError(f"invalid API manifest: {path}")
    return data


def changes(before, after):
    if before["schema_version"] != after["schema_version"]:
        raise ValueError("incompatible stdlib API manifest versions")
    old, new = before["modules"], after["modules"]
    for module in sorted(old.keys() | new.keys()):
        a, b = old.get(module, {}), new.get(module, {})
        for name in sorted(a.keys() | b.keys()):
            key = f"{module}.{name}"
            if name not in b:
                yield f"removed {key}: {a[name]}"
            elif name not in a:
                yield f"added {key}: {b[name]}"
            elif a[name] != b[name]:
                yield f"changed {key}: {a[name]} -> {b[name]}"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default="woozyc")
    parser.add_argument("--stdlib", type=Path, default=ROOT / "stdlib")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--baseline", type=Path, default=BASELINE)
    mode.add_argument("--write", type=Path, help="write a fresh manifest to a new file")
    args = parser.parse_args()
    try:
        current = generate(args.compiler, args.stdlib)
        if args.write:
            with args.write.open("x", encoding="utf-8") as output:
                json.dump(current, output, ensure_ascii=False, indent=2, sort_keys=True)
                output.write("\n")
            return 0
        baseline = load_baseline(args.baseline)
        differences = list(changes(baseline, current))
        for line in differences:
            print(line)
        return int(bool(differences))
    except (OSError, ValueError, TypeError, KeyError, subprocess.TimeoutExpired) as error:
        print(f"stdlib API check failed: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
