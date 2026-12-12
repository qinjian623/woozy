#!/usr/bin/env python3
"""Exercise the real installer, a candidate archive and a previous published archive."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
import install  # noqa: E402


# Published upgrade fixtures only. This release cannot bootstrap today's sources.
PREVIOUS = "v0.1.0-rc.2"
PREVIOUS_COMMIT = "679f8f10116fe0748de490e86f4e7e8f77ee92ff"
PREVIOUS_SHA256 = {
    "linux-x86_64": "558d4c05c5ea48d7c870b304292c87bb5346b28a6685395017b0d55e921c90f7",
    "macos-arm64": "1bc2be5b912048ffb0c0185930f85707831ab3cf7a7a4a13b468156f0f42bcfd",
}


def exercise(args, work):
    target = install.host_target()
    archive = args.release_dir.resolve() / f"woozy-{target}.tar.gz"
    sums = archive.with_name(archive.name + ".sha256").read_text(encoding="ascii")
    checksum = re.fullmatch(r"([a-f0-9]{64})  " + re.escape(archive.name) + r"\n", sums)
    if not checksum:
        raise ValueError("Malformed candidate checksum")
    tag = "v" + args.version.removesuffix("-selfhost")
    if install.version_key(tag) is None or install.version_key(tag) <= install.version_key(PREVIOUS):
        raise ValueError(f"Expected a candidate newer than {PREVIOUS}")
    old = args.previous_archive
    if old is None:
        old = work / archive.name
        install.download(f"https://github.com/{install.REPO}/releases/download/{PREVIOUS}/{archive.name}",
                         old, 512 * 1024 * 1024)
    env = os.environ.copy()
    for key in ("WOOZY_LLVM_BIN", "LD_LIBRARY_PATH", "DYLD_LIBRARY_PATH"):
        env.pop(key, None)

    def switch(version, source, digest, *, reject=False):
        cmd = [sys.executable, "-B", ROOT / "install.py", "--yes", "--prefix", work / "prefix",
               "--version", version, "--archive", source.resolve(), "--sha256", digest]
        result = subprocess.run(cmd, cwd=work, env=env, text=True, capture_output=True, timeout=180)
        if reject:
            if result.returncode != 1 or "failed SHA-256 verification" not in result.stderr:
                raise RuntimeError(f"Expected a checksum rejection, got {result!r}")
        elif result.returncode != 0:
            raise RuntimeError(f"Could not install {version}: {result.stderr}")

    def check(version, commit, label):
        exe = work / "prefix/bin/woozyc"
        if not exe.is_symlink() or exe.resolve(strict=True) != work / f"prefix/opt/woozy-{version[1:]}/woozyc":
            raise RuntimeError(f"Unexpected active compiler after {label}")
        reported = subprocess.check_output([exe, "--version"], text=True, env=env, cwd=work, timeout=30)
        if reported.strip() != f"woozyc {version[1:]}-selfhost (compiler-dev/1, commit {commit})":
            raise RuntimeError(f"Unexpected installed version: {reported!r}")
        output = work / label
        subprocess.run([exe, "build", "--project", ROOT / "examples/hello/lang.toml",
                        "--opt", "0", "--out-dir", output], check=True, cwd=work, env=env, timeout=180)
        if subprocess.check_output([output / "program"], cwd=work, env=env, timeout=30) != b"Hello, world!\n":
            raise RuntimeError(f"Unexpected hello output after {label}")
        print(f"{label}: {reported.strip()}", flush=True)
        return exe.resolve()

    switch(PREVIOUS, old, PREVIOUS_SHA256[target])
    previous = check(PREVIOUS, PREVIOUS_COMMIT, "fresh-install")
    switch(tag, archive, "0" * 64, reject=True)
    check(PREVIOUS, PREVIOUS_COMMIT, "rejected-upgrade")
    switch(tag, archive, checksum[1])
    candidate = check(tag, args.commit, "upgrade")
    if not previous.is_file():
        raise RuntimeError("Upgrade removed the previous installation")
    switch(tag, archive, checksum[1])
    check(tag, args.commit, "reinstall")
    switch(PREVIOUS, old, PREVIOUS_SHA256[target])
    check(PREVIOUS, PREVIOUS_COMMIT, "rollback")
    if not candidate.is_file():
        raise RuntimeError("Rollback removed the candidate installation")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--release-dir", type=Path, required=True)
    parser.add_argument("--version", required=True, help="candidate version, e.g. 0.1.0-selfhost")
    parser.add_argument("--commit", required=True)
    parser.add_argument("--previous-archive", type=Path, help=f"offline copy of the {PREVIOUS} release")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="woozy-upgrade-") as directory:
        exercise(args, Path(directory).resolve())


if __name__ == "__main__":
    main()
