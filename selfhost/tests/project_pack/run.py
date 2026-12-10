#!/usr/bin/env python3
"""Build and run the selfhost project_pack suite at O0 and O2.

The engine imports the repository's newer std/tar, std/compress and
std/crypto modules, so the runner stages the compiler binary in its temporary
directory with symlinks to the real toolchain/runtime and the repository
stdlib.  That keeps the build self-contained without copying any production
module.

Besides validating the test envelope and both JSON reports, the runner decodes
the real .tar.gz returned by the Wz engine, checks its SHA-256 with hashlib,
opens it with Python's tarfile, and independently verifies the manifest, header
modes/mtimes, every file's exact contents, size and SHA-256.
"""

from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile


HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]

SAMPLE_FILES = {
    "README.md": b"# project pack sample\n",
    "bin/tool": b"#!/bin/sh\nprintf 'tool\\n'\n",
    "data/blob.bin": bytes([0, 1, 2, 3, 254, 255, 0, 127, 128, 10, 13, 9]),
    "empty.txt": b"",
    "src/main.wz": b"package app;\nfunc main() i32 { return 0; }\n",
}
SAMPLE_EXECUTABLE = {"bin/tool"}
ROOT_PREFIX = "demo-1.2.3"
MANIFEST_NAME = ROOT_PREFIX + "/PACK_MANIFEST.json"


def fail(message: str) -> None:
    raise SystemExit(message)


def require(condition: bool, message: str) -> None:
    if not condition:
        fail(message)


def as_object(value: object, label: str) -> dict:
    require(isinstance(value, dict), f"{label} is not a JSON object: {value!r}")
    return value


def as_list(value: object, label: str) -> list:
    require(isinstance(value, list), f"{label} is not a JSON array: {value!r}")
    return value


def as_int(value: object, label: str) -> int:
    require(type(value) is int, f"{label} is not an integer: {value!r}")
    return value


def as_str(value: object, label: str) -> str:
    require(isinstance(value, str), f"{label} is not a string: {value!r}")
    return value


def sample_total() -> int:
    return sum(len(data) for data in SAMPLE_FILES.values())


def sample_manifest() -> dict:
    return {
        "schema_version": 1,
        "package": "demo",
        "version": "1.2.3",
        "root_prefix": ROOT_PREFIX,
        "file_count": len(SAMPLE_FILES),
        "total_bytes": sample_total(),
        "files": [
            {
                "path": path,
                "size": len(data),
                "sha256": hashlib.sha256(data).hexdigest(),
            }
            for path, data in sorted(SAMPLE_FILES.items())
        ],
    }


def validate_manifest(manifest: object, label: str) -> None:
    document = as_object(manifest, label)
    expected = sample_manifest()
    for key in ("schema_version", "package", "version", "root_prefix",
                "file_count", "total_bytes"):
        require(document.get(key) == expected[key],
                f"{label}.{key} is {document.get(key)!r}, "
                f"expected {expected[key]!r}")
    files = as_list(document.get("files"), f"{label}.files")
    require(files == expected["files"],
            f"{label}.files is {files!r}, expected {expected['files']!r}")


def validate_pack_json(document: object, sample_sha256: str,
                       raw_manifest: dict) -> None:
    pack = as_object(document, "pack_json")
    require(pack.get("schema_version") == 1,
            f"pack_json schema_version is {pack.get('schema_version')!r}")
    require(pack.get("ok") is True, "pack_json ok is not true")
    require(as_str(pack.get("archive"), "pack_json.archive") ==
            "sample.tar.gz", "pack_json archive path")
    require(as_str(pack.get("archive_sha256"), "pack_json.archive_sha256") ==
            sample_sha256, "pack_json archive_sha256")
    require(pack.get("root_prefix") == ROOT_PREFIX,
            "pack_json root_prefix")
    require(as_int(pack.get("file_count"), "pack_json.file_count") ==
            len(SAMPLE_FILES), "pack_json file_count")
    require(as_int(pack.get("total_bytes"), "pack_json.total_bytes") ==
            sample_total(), "pack_json total_bytes")
    embedded = as_str(pack.get("manifest_json"), "pack_json.manifest_json")
    parsed = json.loads(embedded)
    validate_manifest(parsed, "pack_json.manifest_json")
    require(parsed == raw_manifest,
            "pack_json manifest_json differs from the archive manifest")


def validate_verify_json(document: object, sample_sha256: str) -> None:
    report = as_object(document, "verify_json")
    require(report.get("schema_version") == 1,
            f"verify_json schema_version is {report.get('schema_version')!r}")
    require(report.get("ok") is True, "verify_json ok is not true")
    require(as_str(report.get("archive"), "verify_json.archive") ==
            "sample.tar.gz", "verify_json archive path")
    require(as_str(report.get("archive_sha256"),
                   "verify_json.archive_sha256") == sample_sha256,
            "verify_json archive_sha256")
    require(report.get("package") == "demo", "verify_json package")
    require(report.get("version") == "1.2.3", "verify_json version")
    require(report.get("root_prefix") == ROOT_PREFIX,
            "verify_json root_prefix")
    require(as_int(report.get("file_count"), "verify_json.file_count") ==
            len(SAMPLE_FILES), "verify_json file_count")
    require(as_int(report.get("total_bytes"), "verify_json.total_bytes") ==
            sample_total(), "verify_json total_bytes")
    require(as_list(report.get("errors"), "verify_json.errors") == [],
            "verify_json errors is not empty")


def verify_archive_with_python(raw: bytes) -> dict:
    manifest = None
    expected_names = [MANIFEST_NAME] + [
        ROOT_PREFIX + "/" + path for path in sorted(SAMPLE_FILES)
    ]
    with tarfile.open(fileobj=io.BytesIO(raw), mode="r:gz") as archive:
        members = archive.getmembers()
        names = [member.name for member in members]
        require(names == expected_names,
                f"tar member order is {names!r}, expected {expected_names!r}")
        require(len(set(names)) == len(names), "tar contains duplicate names")
        by_name = {member.name: member for member in members}
        for member in members:
            require(member.isfile(), f"tar member is not a regular file: "
                                     f"{member.name} type {member.type!r}")
            require(member.mtime == 0,
                    f"tar member mtime is not 0: {member.name}")
            require(member.uid == 0 and member.gid == 0,
                    f"tar member uid/gid is not 0: {member.name}")
        manifest_member = by_name[MANIFEST_NAME]
        payload = archive.extractfile(manifest_member)
        require(payload is not None, "cannot read PACK_MANIFEST.json")
        manifest = json.loads(payload.read())
        validate_manifest(manifest, "tar PACK_MANIFEST.json")
        for entry in manifest["files"]:
            path = entry["path"]
            member = by_name[ROOT_PREFIX + "/" + path]
            expected_data = SAMPLE_FILES[path]
            extracted = archive.extractfile(member)
            require(extracted is not None, f"cannot read {path}")
            data = extracted.read()
            require(data == expected_data,
                    f"tar content mismatch for {path}: {data!r}")
            require(len(data) == entry["size"],
                    f"tar size mismatch for {path}")
            require(hashlib.sha256(data).hexdigest() == entry["sha256"],
                    f"tar sha256 mismatch for {path}")
            if path in SAMPLE_EXECUTABLE:
                require(member.mode & 0o111 != 0,
                        f"tar member is not executable: {path}")
            else:
                require(member.mode & 0o111 == 0,
                        f"tar member is unexpectedly executable: {path}")
            require(member.mode & 0o777 in (0o644, 0o755),
                    f"tar member mode is unexpected: {path} {member.mode:o}")
    require(manifest is not None, "no manifest was read")
    return manifest


def stage_compiler(compiler: Path, temporary: Path) -> Path:
    stage = temporary / "stage"
    stage.mkdir()
    staged = stage / "woozyc"
    shutil.copy2(compiler, staged)
    staged.chmod(0o755)
    for name in ("toolchain", "runtime"):
        source = compiler.parent / name
        require(source.exists(), f"compiler bundle is missing {source}")
        (stage / name).symlink_to(source, target_is_directory=True)
    (stage / "stdlib").symlink_to(REPO / "stdlib", target_is_directory=True)
    return staged


def run_build(staged: Path, manifest: Path, temp: Path, opt: str,
              jobs: int) -> Path:
    out_dir = temp / f"out-o{opt}"
    cache_dir = temp / f"cache-o{opt}"
    command = [
        str(staged), "build",
        "--project", str(manifest),
        "--backend", "native",
        "--opt", opt,
        "--source-make", "--jobs", str(jobs),
        "--cache-dir", str(cache_dir),
        "--out-dir", str(out_dir),
        "--format", "json",
    ]
    result = subprocess.run(command, cwd=temp, text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            timeout=900)
    if result.returncode != 0:
        fail(f"project_pack O{opt} build failed (exit={result.returncode})\n"
             f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}")
    program = out_dir / "program"
    require(program.is_file(), f"project_pack O{opt} did not produce {program}")
    return program


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--opt", choices=("0", "2"), action="append",
                        help="optimization level(s) to run (default: 0 and 2)")
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 4))
    parser.add_argument("--libxml")
    args = parser.parse_args()

    compiler = args.compiler.expanduser().resolve()
    require(compiler.is_file(), f"compiler not found: {compiler}")
    manifest = (HERE / "lang.toml").resolve()
    opts = args.opt or ["0", "2"]
    environment = dict(os.environ)
    if args.libxml and Path(args.libxml).is_dir():
        environment["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, (
            str(Path(args.libxml).resolve()), environment.get("LD_LIBRARY_PATH"),
        )))

    with tempfile.TemporaryDirectory(prefix="woozy-project-pack-") as temporary:
        temp = Path(temporary)
        staged = stage_compiler(compiler, temp)
        for opt in opts:
            program = run_build(staged, manifest, temp, opt, max(1, args.jobs))
            result = subprocess.run([str(program)], cwd=program.parent,
                                    env=environment, text=True,
                                    stdout=subprocess.PIPE,
                                    stderr=subprocess.PIPE, timeout=120)
            if result.returncode != 0:
                fail(f"project_pack O{opt} failed (exit={result.returncode})\n"
                     f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}")
            try:
                report = json.loads(result.stdout)
            except json.JSONDecodeError as error:
                fail(f"project_pack O{opt} printed invalid JSON: {error}\n"
                     f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}")
            envelope = as_object(report, f"O{opt} envelope")
            checks = as_int(envelope.get("checks"), f"O{opt} checks")
            failures = as_int(envelope.get("failures"), f"O{opt} failures")
            failed = as_list(envelope.get("failed"), f"O{opt} failed")
            require(checks > 0, f"project_pack O{opt} reported no checks")
            require(failures == 0,
                    f"project_pack O{opt} reported failures: {failed!r}")
            require(failed == [],
                    f"project_pack O{opt} failed labels: {failed!r}")

            sample_hex = as_str(envelope.get("sample_archive_hex"),
                                f"O{opt} sample_archive_hex")
            sample_sha256 = as_str(envelope.get("sample_archive_sha256"),
                                   f"O{opt} sample_archive_sha256")
            require(len(sample_sha256) == 64 and
                    all(ch in "0123456789abcdef" for ch in sample_sha256),
                    f"project_pack O{opt} sample sha256 is not lowercase hex")
            try:
                raw = bytes.fromhex(sample_hex)
            except ValueError as error:
                fail(f"project_pack O{opt} sample archive is not hex: {error}")
            require(len(raw) > 0,
                    f"project_pack O{opt} sample archive is empty")
            require(hashlib.sha256(raw).hexdigest() == sample_sha256,
                    f"project_pack O{opt} sample archive sha256 mismatch")
            raw_manifest = verify_archive_with_python(raw)
            validate_pack_json(envelope.get("pack_json"), sample_sha256,
                               raw_manifest)
            validate_verify_json(envelope.get("verify_json"), sample_sha256)
            print(f"PASS: project_pack O{opt} ({checks} checks, "
                  f"{len(raw)} archive bytes)", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
