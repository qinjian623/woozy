#!/usr/bin/env python3
"""Build and run the std/log + std/compress fixture at --opt 0 and --opt 2.

The Woozy program performs all pure-Wz checks. This runner additionally
decompresses the files Woozy wrote with CPython's zlib/gzip module, so the
encoder is validated against an independent RFC 1951/1950/1952 implementation.
"""
from __future__ import annotations

import argparse
import gzip
from pathlib import Path
import subprocess
import sys
import tempfile
import zlib

HERE = Path(__file__).resolve().parent


def verify_outputs(directory: Path) -> None:
    for name in ("woozy_A", "woozy_B", "woozy_C", "woozy_D"):
        payload = (directory / f"{name}.payload").read_bytes()
        raw = (directory / f"{name}.deflate").read_bytes()
        wrapped = (directory / f"{name}.zlib").read_bytes()
        gzipped = (directory / f"{name}.gz").read_bytes()
        if zlib.decompress(raw, -15) != payload:
            raise AssertionError(f"{name}: raw deflate mismatch")
        if zlib.decompress(wrapped) != payload:
            raise AssertionError(f"{name}: zlib mismatch")
        if gzip.decompress(gzipped) != payload:
            raise AssertionError(f"{name}: gzip mismatch")
        if len(raw) >= len(payload):
            raise AssertionError(f"{name}: compressed output did not shrink")


def run_opt(compiler: Path, opt: int) -> None:
    with tempfile.TemporaryDirectory(prefix=f"woozy-w2-log-{opt}-") as temporary:
        work = Path(temporary)
        build = work / "build"
        command = [
            str(compiler.resolve()),
            "build",
            "--project",
            str(HERE / "lang.toml"),
            "--backend",
            "native",
            "--out-dir",
            str(build),
            "--opt",
            str(opt),
        ]
        subprocess.run(command, cwd=work, check=True, timeout=180)
        subprocess.run([str(build / "program")], cwd=work, check=True,
                       timeout=30)
        verify_outputs(work)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, default=Path("woozyc"))
    parser.add_argument("--only-opt", type=int, choices=(0, 2))
    args = parser.parse_args()
    options = (args.only_opt,) if args.only_opt is not None else (0, 2)
    for opt in options:
        run_opt(args.compiler, opt)
        print(f"PASS: stdlib_log_compress --opt {opt}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
