#!/usr/bin/env python3
"""Time real stdio LSP round trips in a deterministic multi-file project."""

import argparse
import hashlib
import json
import math
from pathlib import Path
import shutil
import statistics
import subprocess
import tempfile
import time

from editor_semantics_test import (
    MANIFEST, SemanticLsp, completion_labels, has_label, only_location,
    position_after, span_after,
)


MAIN = '''package app;
import "app/support" as support;
func main() i32 { return support.shared_score(0); }
'''
LIB = '''package support;
pub func shared_score(x i32) i32 { return x + 1; }
func shared_secret() {}
'''


def fixture(root, files, functions):
    (root / "lang.toml").write_text(MANIFEST)
    (root / "src/support").mkdir(parents=True)
    sources = {root / "src/main.wz": MAIN, root / "src/support/core.wz": LIB}
    for index in range(files - 2):
        parts = ["package support;\n"]
        for j in range(functions):
            value = "shared_score(x)" if j == 0 else "x"
            parts.append(f"pub func score_{index}_{j}(x i32) i32 {{ return {value} + {j}; }}\n")
        sources[root / f"src/support/unit_{index:04}.wz"] = "".join(parts)
    expected = {}
    for path, text in sources.items():
        path.write_text(text)
        expected[path.as_uri()] = [{"newText": "new_score",
                                    "range": span_after(text, "shared_score", "", "shared_score")}]
    return expected


class Client(SemanticLsp):
    def receive(self):
        message = self.receive_ready(60)
        if message is None:
            raise TimeoutError("no language server response in 60s")
        return message


def sample(compiler, root, edits):
    uri = (root / "src/main.wz").as_uri()
    core = (root / "src/support/core.wz").as_uri()
    position = position_after(MAIN, "support.shared_score", "support.shared_")
    params = {"textDocument": {"uri": uri}, "position": position}
    times = {}
    with subprocess.Popen([compiler, "lsp"], stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE) as process:
        try:
            client = Client(process)
            client.request("initialize", {"processId": None, "rootUri": root.as_uri(),
                                          "capabilities": {}})
            client.send("initialized", {})
            start = time.perf_counter_ns()
            client.send("textDocument/didOpen", {"textDocument": {
                "uri": uri, "languageId": "woozy", "version": 1, "text": MAIN}})
            while True:
                packet = client.receive()
                batches = client._diagnostic_batches([packet], uri, 1)
                if batches:
                    break
            times["open"] = time.perf_counter_ns() - start
            if batches != [[]]:
                raise AssertionError(f"open diagnostics: {batches[0][:3]}")

            def query(method, **extra):
                start = time.perf_counter_ns()
                result = client.request("textDocument/" + method, {**params, **extra})
                times[method] = time.perf_counter_ns() - start
                return result

            labels = completion_labels(query("completion"))
            if not has_label(labels, "shared_score") or has_label(labels, "shared_secret"):
                raise AssertionError(f"wrong completion labels: {labels[:12]}")
            if only_location(query("definition")) != (core, edits[core][0]["range"]):
                raise AssertionError("definition did not resolve to support/core.wz")
            result = query("rename", newName="new_score")
            changes = result.get("changes") if isinstance(result, dict) else None
            if changes != edits:
                raise AssertionError(f"expected one exact rename in each of {len(edits)} files, "
                                     f"received edits for {len(changes or {})} files")
            client.request("shutdown")
            client.send("exit")
            if process.wait(timeout=10) != 0:
                raise RuntimeError("LSP shutdown failed")
        finally:
            if process.poll() is None:
                process.kill()
    return times


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default="woozyc")
    parser.add_argument("--files", type=int, default=128)
    parser.add_argument("--functions-per-file", type=int, default=8)
    parser.add_argument("--samples", type=int, default=5)
    parser.add_argument("--warmup", type=int, default=1)
    args = parser.parse_args()
    if args.files < 3 or args.functions_per_file < 1 or args.samples < 1 or args.warmup < 0:
        parser.error("need >= 3 files, >= 1 function and sample, and >= 0 warmups")
    compiler = shutil.which(args.compiler)
    if compiler is None:
        parser.error(f"compiler not found: {args.compiler}")
    with open(compiler, "rb") as source:
        digest = hashlib.file_digest(source, "sha256").hexdigest()
    with tempfile.TemporaryDirectory(prefix="woozy-lsp-") as temp:
        root = Path(temp).resolve()
        edits = fixture(root, args.files, args.functions_per_file)
        for _ in range(args.warmup):
            sample(args.compiler, root, edits)
        runs = [sample(args.compiler, root, edits) for _ in range(args.samples)]
    report = {"compiler": compiler, "compiler_sha256": digest, "files": args.files,
              "functions_per_file": args.functions_per_file,
              "functions": (args.files - 2) * args.functions_per_file + 3,
              "warmup": args.warmup, "samples": args.samples, "latency_ms": {}}
    for method in runs[0]:
        values = [run[method] / 1_000_000 for run in runs]
        report["latency_ms"][method] = {
            "median": statistics.median(values),
            "p95": sorted(values)[math.ceil(len(values) * 0.95) - 1],
            "samples": values,
        }
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
