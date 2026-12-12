#!/usr/bin/env python3
"""Exercise pack's filesystem checks with the selfhost CLI."""

import argparse
import os
from pathlib import Path
import subprocess
import tarfile
import tempfile


def check_pack(compiler: Path, root: Path) -> None:
    manifest = root / "lang.toml"
    source = b'[package]\nname = "sample"\nversion = "1.0.0"\n'
    manifest.write_bytes(source)
    archive = root / "out.tar.gz"

    def run(output=archive, manifest_out=None, error=None, allow_archive=False):
        command = [compiler, "pack", "--project", "lang.toml", "--output", output]
        if manifest_out is not None:
            command.extend(["--manifest-out", manifest_out])
        result = subprocess.run(command, cwd=root, capture_output=True, text=True,
                                timeout=60)
        if manifest.read_bytes() != source:
            raise AssertionError(f"project manifest changed after {command}")
        if error is None:
            result.check_returncode()
        elif (result.returncode != 1 or error not in result.stderr
              or (archive.exists() and not allow_archive)):
            raise AssertionError(f"expected {error!r}, got {result}")

    # Both output options must reject aliases before creating either file.
    link = root.parent / "link"
    hard_link = root.parent / "hard-link"
    link.symlink_to(manifest)
    os.link(manifest, hard_link)
    (root / "src").mkdir()
    directory_link = root.parent / "src-link"
    directory_link.symlink_to(root / "src", target_is_directory=True)
    for alias in (manifest, "src/../lang.toml", link, hard_link,
                  directory_link / ".." / "lang.toml"):
        run(output=alias, error="--output and --project")
        run(manifest_out=alias, error="--manifest-out and --project")

    # Read a full buffer followed by a short one, then check the archive.
    data = bytes(range(256)) * 33
    (root / "src/data").write_bytes(data)
    # This link only resolves after the first output has been created. The
    # second output descriptor must be checked before truncating that file.
    deferred_alias = root.parent / "archive-link"
    deferred_alias.symlink_to(archive)
    run(manifest_out=deferred_alias, error="pack error:", allow_archive=True)
    if archive.exists():
        if not tarfile.is_tarfile(archive):
            raise AssertionError("second output overwrote the archive")
        archive.unlink()

    run(manifest_out=root.parent / "manifest.json")
    with tarfile.open(archive, "r:gz") as packed:
        for name, expected in (("lang.toml", source), ("src/data", data)):
            if packed.extractfile("sample-1.0.0/" + name).read() != expected:
                raise AssertionError(f"wrong contents for {name}")
    archive.unlink()

    # Oversize on its own, then two individually valid sparse files whose
    # combined size exceeds the remaining space, in either traversal order.
    first = root / "first"
    second = root / "second"
    with first.open("wb") as large:
        large.truncate(128 * 1024 * 1024)
    run(error="pack error: archive exceeds maximum byte size")
    for path in (first, second):
        with path.open("wb") as large:
            large.truncate(32 * 1024 * 1024 + 1)
    run(error="pack error: archive exceeds maximum byte size")
    first.unlink()
    second.unlink()

    # The generated PACK_MANIFEST.json takes one entry, so the 8192nd
    # input must fail inside the collector.
    for index in range(8192 - 2):
        (root / f"f{index}").touch()
    run(error="pack error: archive exceeds maximum file count")


def check_dependencies(compiler: Path, root: Path) -> None:
    root.mkdir()
    (root / "src").mkdir()
    (root / "src/main.wz").write_text(
        'package app;\nimport "lib" as lib;\nfunc main() { lib.test_ok(); }\n')
    manifest = root / "lang.toml"
    archive = root.parent / "sample.tar.gz"

    def project(name, dependency, path):
        return (f'schema_version = 1\n[package]\nname = "{name}"\nsource_root = "src"\n'
                'entry = "app"\n[build]\nbackend = "native"\nword_bits = 64\n'
                f'[dependencies.{dependency}]\nkind = "source"\npath = "{path}"\n')

    def pack(expected_error=None):
        result = subprocess.run([compiler, "pack", "--project", manifest, "--output", archive],
                                text=True, capture_output=True, timeout=30)
        if expected_error:
            if (result.returncode != 1 or expected_error not in result.stderr
                    or archive.exists()):
                raise AssertionError(result)
        else:
            result.check_returncode()

    library = root / "vendor/lib"
    (library / "src").mkdir(parents=True)
    (library / "src/lib.wz").write_text(
        'package lib;\nimport "util" as util;\npub func test_ok() { util.run(); }\n')
    utility = root / "vendor/util"
    utility.mkdir()
    (utility / "util.wz").write_text('package util;\npub func run() {}\n')
    (root / "linked").symlink_to(library, target_is_directory=True)
    for location in ("../lib", str(library), "missing", "linked", "linked/../lib"):
        manifest.write_text(project("sample", "lib", location))
        pack("dependency lib")
    manifest.write_text(project("sample", "lib", "vendor/lib"))
    nested = library / "lang.toml"
    nested.write_text(project("lib", "util", "../../../util"))
    pack("dependency util")
    nested.write_text(project("lib", "util", "../util"))
    pack()
    with tarfile.open(archive) as packed:
        required = {"vendor/lib/lang.toml", "vendor/lib/src/lib.wz", "vendor/util/util.wz"}
        if not {"sample-0.0.0/" + name for name in required}.issubset(packed.getnames()):
            raise AssertionError(packed.getnames())


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", required=True, type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="woozy-pack-cli-") as directory:
        root = Path(directory) / "project"
        root.mkdir()
        check_pack(args.compiler.resolve(), root)
        check_dependencies(args.compiler.resolve(), Path(directory) / "portable")
    print("PASS: project_pack CLI")


if __name__ == "__main__":
    main()
