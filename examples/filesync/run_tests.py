"""Build the example, then use real files in a temporary directory."""

import argparse
import os
from pathlib import Path
import resource
import signal
import subprocess
import tempfile


PROJECT = Path(__file__).resolve().with_name("lang.toml")
MIB = 1024 * 1024


def limit_memory():
    resource.setrlimit(resource.RLIMIT_AS, (64 * MIB, 64 * MIB))


def limit_output():
    # Make a short write surface as an I/O error instead of killing the writer.
    signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
    resource.setrlimit(resource.RLIMIT_FSIZE, (4096, 4096))


def verify(program, root):
    def run(*args, data=b"", code=0, expect="", limit=None):
        p = subprocess.run([program, *args], cwd=root, input=data, capture_output=True,
                           preexec_fn=limit, timeout=20)
        stream = p.stderr if code else p.stdout
        if p.returncode != code or expect.encode() not in stream:
            raise RuntimeError(f"{args} returned {p.returncode}: {p.stdout!r} {p.stderr!r}")
        if list(root.glob(".filesync-*")):
            raise RuntimeError(f"{args} left a staging file")

    source = root / "source"
    dest = root / "copy 1"
    source.touch()
    run("stats", source, expect="bytes=0 lines=0 max_line_bytes=0 nul=0")
    run("sync", source, dest, expect="created")
    assert dest.read_bytes() == b""
    payload = bytes(range(256)) * 512 + b"end\0\xff"
    source.write_bytes(payload)
    run("sync", source, dest, code=1, expect="conflict")
    assert dest.read_bytes() == b""
    run("sync", "--replace", source, dest, limit=limit_output, code=1, expect="errno")
    assert dest.read_bytes() == b""
    run("sync", "--replace", source, dest, expect="replaced")
    assert dest.read_bytes() == payload
    before = dest.stat()
    run("sync", source, dest, expect="unchanged")
    run("sync", "--replace", source, source, expect="unchanged")
    assert (before.st_ino, before.st_mtime_ns) == (dest.stat().st_ino, dest.stat().st_mtime_ns)

    # Equal sizes and timestamps can hide a one-byte conflict in the short final chunk.
    dest.write_bytes(payload[:-1] + b"x")
    os.utime(dest, ns=(source.stat().st_atime_ns, source.stat().st_mtime_ns))
    run("sync", source, dest, code=1, expect="conflict")
    assert dest.read_bytes() == payload[:-1] + b"x"
    run("sync", "--replace", source, dest, expect="replaced")
    assert source.read_bytes() == dest.read_bytes() == payload

    symlink = root / "link"
    symlink.symlink_to(source)
    run("sync", "--replace", source, symlink, code=1, expect="non-regular")
    run("sync", symlink, dest, code=1, expect="regular file")
    assert symlink.is_symlink() and source.read_bytes() == payload
    symlink.unlink()
    symlink.symlink_to("missing")
    run("sync", source, symlink, code=1, expect="non-regular")
    assert symlink.is_symlink() and not symlink.exists()
    os.mkfifo(root / "fifo")
    run("sync", source, "fifo", code=1, expect="non-regular")
    run("sync", "fifo", dest, code=1, expect="regular file")
    run("sync", "missing", dest, code=1, expect="errno")
    run("sync", "--replace", source, code=2, expect="usage")
    run("stats", "-", data=b"\n\xff\0\nxyz", expect="bytes=7 lines=3 max_line_bytes=3 nul=1")

    # The source exceeds the child's address space. The first line spans many reads.
    size = 80 * MIB
    with source.open("wb") as stream:
        stream.seek(size - 1)
        stream.write(b"\nfoo\n")
    run("stats", source, limit=limit_memory,
        expect=f"bytes={size + 4} lines=2 max_line_bytes={size - 1} nul={size - 1}")
    run("sync", "--replace", source, dest, limit=limit_memory, expect="replaced")
    run("sync", source, dest, limit=limit_memory, expect="unchanged")
    with source.open("rb") as left, dest.open("rb") as right:
        while chunk := left.read(MIB):
            assert chunk == right.read(MIB)
        assert not right.read(1)
    print("PASSED filesync: binary copies, conflicts, failed writes, links, pipes, streaming")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", default="woozyc")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="woozy-filesync-") as temp:
        root = Path(temp)
        output = root / "build"
        subprocess.run([args.compiler, "build", "--project", PROJECT, "--source-make",
                        "--jobs", "2", "--cache-dir", root / "cache", "--opt", "2",
                        "--out-dir", output], check=True, timeout=100)
        verify(output / "program", root)


if __name__ == "__main__":
    main()
