"""Check native Linux I/O errors and allocation panic in isolated child processes."""

import argparse
import os
from pathlib import Path
import resource
import stat
import subprocess
import sys
import tempfile


PROJECT = Path(__file__).resolve().with_name("lang.toml")
MIB = 1024 * 1024
PANIC = b"LANG_NATIVE_PANIC:v1:allocation-failed:0:0:0\n"


def probe(program, mode, output, limit=None, code=0, error=b""):
    def restrict_child():
        kind, value = limit
        resource.setrlimit(kind, (value, value))

    result = subprocess.run(
        [program, mode], cwd=program.parent, stdin=subprocess.DEVNULL,
        capture_output=True, close_fds=True, env={}, timeout=10,
        preexec_fn=restrict_child if limit else None,
    )
    actual = (result.returncode, result.stdout, result.stderr)
    expected = (code, output, error)
    if actual != expected:
        raise AssertionError(f"{program} {mode}: expected {expected!r}, got {actual!r}")
    summary = " / ".join((result.stdout + result.stderr).decode().splitlines())
    print(f"PASS {program.parent.name} {mode} exit={result.returncode} {summary}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--opt", choices=("0", "2"), help="default: both levels")
    args = parser.parse_args()
    if sys.platform != "linux" or os.uname().machine != "x86_64":
        parser.error("requires Linux x86_64")
    for name, minor in (("/dev/full", 7), ("/dev/null", 3)):
        device = os.lstat(name)
        if not stat.S_ISCHR(device.st_mode) or device.st_rdev != os.makedev(1, minor):
            parser.error(f"expected Linux character device {name}")
    compiler = args.compiler.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="woozy-limits-") as directory:
        levels = [args.opt] if args.opt else ["0", "2"]
        for opt in levels:
            out = Path(directory) / f"O{opt}"
            subprocess.run([compiler, "build", "--project", PROJECT, "--backend", "native",
                            "--opt", opt, "--out-dir", out],
                           cwd=directory, check=True, timeout=240)
            program = out / "program"
            probe(program, "full", b"ENOSPC 28 completed=0\n")
            probe(program, "fds", b"EMFILE 24 completed=0 reused=3\n", (resource.RLIMIT_NOFILE, 4))
            probe(program, "alloc", b"small reserve ok\nlarge reserve ok\n",
                  (resource.RLIMIT_AS, 128 * MIB))
            probe(program, "alloc", b"small reserve ok\n",
                  (resource.RLIMIT_AS, 32 * MIB), code=101, error=PANIC)


if __name__ == "__main__":
    main()
