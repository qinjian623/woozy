#!/usr/bin/env python3
"""Exchange JSON, CSV, POSIX ustar and single-member gzip with native Woozy."""

import argparse
import csv
import gzip
import hashlib
import io
import json
from pathlib import Path
import subprocess
import tarfile
import tempfile


HERE = Path(__file__).resolve().parent
FIELD_LIMIT = 1024 * 1024


def json_document():
    nested = None
    # The outer object plus the array added by Woozy bring the depth to 256.
    for _ in range(254):
        nested = [nested]
    return {"控制😀": ["", None, {}, [], False, True, "é\0e\u0301\n\t\"\\"],
            "numbers": [-(2**63), 2**64 - 1, 10**70, -0.25, 6.02e23],
            "nested": nested}


def csv_rows():
    return [[], [""], ["", "", ""], ["a,b", 'q"q', "a\nb", "a\rb", "a\r\nb", "😀", "\0"],
            ["界" * 1365 + "x" * n for n in range(3)], ["x" * FIELD_LIMIT]]


def write_tar(path):
    with tarfile.open(path, "w", format=tarfile.USTAR_FORMAT, encoding="utf-8") as archive:
        directory = tarfile.TarInfo("数据")
        directory.type, directory.mode = tarfile.DIRTYPE, 0o755
        archive.addfile(directory)
        for name, length in [("empty", 0), ("a" * 100, 511), ("数据/😀.bin", 512),
                             ("p" * 155 + "/" + "b" * 100, 513)]:
            item = tarfile.TarInfo(name)
            item.mode, item.uid, item.gid, item.mtime = 0o640, 42, 43, 1_700_000_000
            item.uname, item.gname, item.size = "alice", "staff", length
            archive.addfile(item, io.BytesIO((bytes(range(256)) * 3)[:length]))
        link = tarfile.TarInfo("latest")
        link.type, link.linkname = tarfile.SYMTYPE, "数据/😀.bin"
        archive.addfile(link)


def read_tar(path):
    with tarfile.open(path, "r:", encoding="utf-8") as archive:
        return [(item.name, item.type, item.mode, item.uid, item.gid, item.mtime,
                 item.uname, item.gname, item.linkname,
                 archive.extractfile(item).read() if item.isfile() else None)
                for item in archive]


def write_gzip(root):
    values = {}
    for size in (0, 32767, 32768, 32769, 65535, 65536, 65537):
        name = f"payload-{size}"
        # Exercise both stored and compressed streams around the window and block sizes.
        data = (hashlib.shake_256(b"woozy").digest(size) if size >= 65535
                else (bytes(range(256)) * 129)[:size])
        values[name] = data
        with (root / f"{name}.gz").open("wb") as stream:
            with gzip.GzipFile(filename="sample.bin", mode="wb", fileobj=stream, mtime=0,
                               compresslevel=0 if size >= 65535 else 6) as writer:
                writer.write(data)
    return values


def exchange(program, root):
    document = json_document()
    (root / "input.json").write_text(json.dumps(document, ensure_ascii=True), encoding="ascii")
    rows = csv_rows()
    with (root / "input.csv").open("w", encoding="utf-8", newline="") as stream:
        csv.writer(stream).writerows(rows)
    write_tar(root / "input.tar")
    entries = read_tar(root / "input.tar")
    payloads = write_gzip(root)

    subprocess.run([program, *payloads], cwd=root, check=True, timeout=60)

    result = json.loads((root / "output.json").read_text(encoding="utf-8"))
    if json.dumps(result, sort_keys=True) != json.dumps([document, None, "回传😀"], sort_keys=True):
        raise AssertionError("JSON types or values changed")
    old_limit = csv.field_size_limit(FIELD_LIMIT)
    try:
        with (root / "output.csv").open(encoding="utf-8", newline="") as stream:
            actual = list(csv.reader(stream, strict=True))
    finally:
        csv.field_size_limit(old_limit)
    if actual != rows + [["来自 Woozy", "a,b", 'a"b', "", "x\r\ny"]]:
        raise AssertionError("CSV rows or fields changed")
    entries.append(("输出.bin", tarfile.REGTYPE, 0o640, 0, 0, 0, "", "", "", "Wz\0😀".encode()))
    if read_tar(root / "output.tar") != entries:
        raise AssertionError("tar member metadata or bytes changed")
    for name, expected in payloads.items():
        if (root / f"{name}.raw").read_bytes() != expected:
            raise AssertionError(f"gzip decode mismatch for {name}")
        if gzip.decompress((root / f"{name}.out.gz").read_bytes()) != expected:
            raise AssertionError(f"gzip encode mismatch for {name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default="woozyc")
    parser.add_argument("--opt", choices=("0", "2"), default="0")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="woozy-interop-") as directory:
        root = Path(directory)
        build = root / "build"
        subprocess.run([args.compiler, "build", "--project", HERE / "lang.toml", "--opt", args.opt,
                        "--out-dir", build], check=True, timeout=240)
        exchange(build / "program", root)
        print("PASS: Python and Woozy JSON, CSV, ustar and gzip")


if __name__ == "__main__":
    main()
