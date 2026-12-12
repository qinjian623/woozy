"""Check wrapping arithmetic and observable results after incremental source edits."""

import argparse
import hashlib
import json
import operator
from pathlib import Path
import random
import subprocess
import tempfile
import time

from source_make_test import MANIFEST


OPS = {"+": operator.add, "-": operator.sub, "*": operator.mul,
       "&": operator.and_, "|": operator.or_, "^": operator.xor}

ITEMS = """package items;
pub struct Item { pub code i32; pub parts Vec[i32]; }
pub func next_item() Item { return Item(code: 200, parts: [2]); }
pub func pick[T](first T, second T) T { return first; }
"""


def i32(n):
    return (n + 2**31) % 2**32 - 2**31


def expression(rng, x, depth):
    if depth == 0:
        if rng.randrange(3) == 0:
            return "x", x
        n = rng.choice([1, 2147483647, 65536, rng.randint(1, 2**31 - 1)])
        return f"i32({n})", n
    op = rng.choice(tuple(OPS))
    a, left = expression(rng, x, depth - 1)
    b, right = expression(rng, x, depth - 1)
    return f"({a} {op} {b})", i32(OPS[op](left, right))


def generate(root, seed, count):
    rng = random.Random(seed)
    body = ["package calc;"]
    main = ['package app;', 'import "app/calc" as calc;', "func main() i32 {",
            "    let result = mixed();", "    if result != 0 { return result; }"]
    for n in range(count):
        x = rng.randrange(1, 2**31)
        source, expected = expression(rng, x, rng.randint(1, 4))
        body.append(f"pub func f{n}(x i32) i32 {{ return {source}; }}")
        main.append(f"    if calc.f{n}({x}) != {expected} {{ return {n + 1}; }}")
    main.append("    let value = cache_probe();\n    if value != 0 { return value; }")
    main.append("    return 0;\n}")
    (root / "src/calc/calc.wz").write_text("\n".join(body) + "\n")
    (root / "src/main.wz").write_text("\n".join(main) + "\n")
    return body


def variants(root, seed, count, cached):
    items = root / "src/items/items.wz"
    mixed = root / "src/mixed.wz"
    items.write_text(ITEMS)
    mixed.write_bytes(Path(__file__).with_name("mixed.wz").read_bytes())
    for phase in (["cold", "warm", "edit"] if cached else ["cold"]):
        body = generate(root, seed + int(phase == "edit"), count)
        yield phase, 0, body

    # Change only one file per build. Keep expected exits outside the program
    # so a stale executable cannot pass by also reusing its old assertions.
    generic = ITEMS.replace("return first;", "return second;")
    items.write_text(generic)
    yield "generic", 200 + 2 - 10, body
    mixed.write_text(mixed.read_text().replace("picked.code +", "picked.code -"))
    yield "closure", 200 - 2 - 10, body
    layout = generic.replace("pub code i32; pub parts Vec[i32];", "pub parts Vec[i32]; pub code i32;")
    if layout == generic:
        raise AssertionError("expected to reorder Item fields")
    items.write_text(layout.replace("parts: [2]", "parts: [7]"))
    yield "owned-layout", 200 - 7 - 10, body


def call(command, root, status):
    result = subprocess.run(command, cwd=root, timeout=180, text=True, capture_output=True)
    if result.returncode != status:
        raise AssertionError((command, result.returncode, result.stdout, result.stderr))
    doc = json.loads(result.stdout)
    if status == 1:
        codes = [d["code"] for d in doc["diagnostics"]]
        if doc["status"] != "error" or not codes or any(
                c.startswith(("E_INTERNAL", "E_IR_INVALID", "E_TOOLCHAIN")) for c in codes):
            raise AssertionError(doc)
    elif doc["status"] != "ok":
        raise AssertionError(doc)
    return doc


def check(root, cli, seed, count):
    (root / "src/calc").mkdir(parents=True)
    (root / "src/items").mkdir()
    (root / "lang.toml").write_text(MANIFEST)
    main = root / "src/main.wz"
    common = ["--project", "lang.toml", "--format", "json"]
    program = root / "out/program"
    print(f"seed={seed} expressions={count}", flush=True)
    for mode, flags in [("normal", []), ("package", ["--package-objects"]),
                        ("make", ["--source-make", "--jobs", "2"])]:
        for opt in ("0", "2"):
            command = [cli, "build", *common, "--opt", opt, "--out-dir", "out", *flags]
            if flags:
                command.extend(["--cache-dir", f"{mode}-{opt}"])

            for phase, expected, body in variants(root, seed, count, bool(flags)):
                start = time.monotonic()
                call(command, root, 0)
                elapsed = time.monotonic() - start
                code = subprocess.run([program], cwd=root, timeout=10).returncode
                if code != expected:
                    raise AssertionError((mode, opt, phase, code, expected,
                                          body[code] if 0 < code <= count else "mixed.wz or abnormal exit"))
                if phase == "warm":
                    stats = json.loads((root / "out/cache-statistics.json").read_text())
                    if stats["object_hits"] != 3:  # app, app/calc and app/items
                        raise AssertionError((mode, opt, phase, stats))
                print(f"{mode} O{opt} {phase}: {elapsed:.3f}s", flush=True)
            previous = hashlib.sha256(program.read_bytes()).digest()
            main.write_text(main.read_text().replace("calc.f0(", "calc.missing("))
            call(command, root, 1)
            if hashlib.sha256(program.read_bytes()).digest() != previous:
                raise AssertionError("failed build changed the last executable")
    generate(root, seed, count)
    source = main.read_text()
    for old, new in [("package app;", "package ;"), ("calc.f0(", "calc.f0(true, "),
                     ("return 0;", "return false;"), ("func main()", "func main("),
                     ("return 0;", 'return "unterminated'), ("calc.f0(", "missing(")]:
        main.write_text(source.replace(old, new, 1))
        call([cli, "check", *common], root, 1)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--seed", type=int, default=20261212)
    parser.add_argument("--count", type=int, default=32)
    args = parser.parse_args()
    if not 1 <= args.count <= 100:
        parser.error("--count must be between 1 and 100")
    with tempfile.TemporaryDirectory(prefix="woozy-arithmetic-") as directory:
        check(Path(directory), args.cli.resolve(), args.seed, args.count)
