"""Shared native builds for the async and streaming HTTP server tests."""

from contextlib import nullcontext
import os
from pathlib import Path
import signal
import subprocess
import tempfile


class Failure(AssertionError):
    pass


def parse_build_args(parser, default_out):
    parser.add_argument("--cli", required=True, help="isolated staged woozyc")
    parser.add_argument("--out", default=default_out)
    parser.add_argument("--only-opt", choices=("0", "2"))
    parser.add_argument("--libxml", type=Path)
    parser.add_argument("--source-make", action="store_true",
                        help="compile packages with two jobs and a private temporary cache")
    parser.add_argument("--build-timeout", type=int, default=600)
    args = parser.parse_args()
    if args.build_timeout <= 0:
        parser.error("--build-timeout must be positive")
    if args.libxml and args.libxml.is_dir():
        os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, (
            str(args.libxml.resolve()), os.environ.get("LD_LIBRARY_PATH"),
        )))
    args.cli = Path(args.cli).resolve()
    if not args.cli.is_file():
        raise Failure("compiler is not a file: %s" % args.cli)
    return args


def build(args, manifest, out_dir, opt):
    command = [
        str(args.cli), "build", "--project", str(manifest),
        "--backend", "native", "--opt", str(opt), "--out-dir", str(out_dir),
    ]
    cache_dir = tempfile.TemporaryDirectory(prefix="woozy-http-cache-") if args.source_make else nullcontext()
    with cache_dir as cache:
        if cache:
            command.extend(["--source-make", "--jobs", "2", "--cache-dir", cache])
        print("BUILD " + " ".join(command), flush=True)
        with subprocess.Popen(
            command,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1", PYTHONNOUSERSITE="1"),
            start_new_session=True,
        ) as process:
            try:
                stdout, stderr = process.communicate(timeout=args.build_timeout)
            except subprocess.TimeoutExpired:
                # The compiler can have package workers running their own LLVM tools.
                try:
                    os.killpg(process.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                process.communicate()
                raise Failure("build --opt %s timed out after %d seconds" %
                              (opt, args.build_timeout)) from None
    if process.returncode != 0:
        raise Failure(
            "build --opt %s failed (%d):\n%s\n%s" % (
                opt, process.returncode,
                stdout.decode("utf-8", "backslashreplace"),
                stderr.decode("utf-8", "backslashreplace")))
    program = out_dir / "program"
    if not program.is_file():
        raise Failure("build did not publish %s" % program)
    return program
