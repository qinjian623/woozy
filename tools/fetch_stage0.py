#!/usr/bin/env python3
"""Resolve, verify, extract, or pin the Stage-0 selfhost Woozy compiler."""
from __future__ import annotations

import argparse
import errno
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import tarfile
import tempfile
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_LOCK = ROOT / "contracts/stage0.lock.json"
EXIT_UNPINNED_TRANSITION = 2
INSTALL_MANIFEST = ".stage0-files.json"


def host_target() -> str:
    system, machine = platform.system(), platform.machine()
    if (system, machine) == ("Linux", "x86_64"):
        return "linux-x86_64"
    if (system, machine) == ("Darwin", "arm64"):
        return "macos-arm64"
    raise ValueError(f"Unsupported host target: {system} {machine}")


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def load_lock(path: Path) -> dict:
    data = json.loads(path.read_text(encoding="utf-8"))
    if data.get("schema_version") != 1:
        raise ValueError(f"Unsupported stage0 lock schema_version: {data.get('schema_version')}")
    if data.get("compiler_owner") != "selfhost":
        raise ValueError("stage0.lock.json must set compiler_owner to 'selfhost'")
    return data


def verify_compiler_binary(binary: Path, require_selfhost: bool = True) -> str:
    if not binary.is_file():
        raise ValueError(f"Stage-0 compiler not found: {binary}")
    with binary.open("rb") as handle:
        magic = handle.read(8)
    if not (magic.startswith(b"\x7fELF") or magic.startswith(b"\xcf\xfa\xed\xfe")):
        raise ValueError(f"Stage-0 compiler is not a native ELF/Mach-O binary: {binary}")
    run = subprocess.run([str(binary), "--version"], text=True, capture_output=True, timeout=15)
    if run.returncode != 0:
        raise ValueError(f"Stage-0 compiler --version failed ({run.returncode}): {run.stderr.strip()}")
    version = run.stdout.strip()
    if require_selfhost and "-selfhost" not in version:
        raise ValueError(f"Expected a selfhost Stage-0 compiler, got: {version}")
    return version


def safe_extract_tar_gz(archive_path: Path, destination: Path) -> Path:
    destination = destination.resolve()
    destination.mkdir(parents=True, exist_ok=True)
    with tarfile.open(archive_path, "r:gz") as archive:
        for member in archive.getmembers():
            if member.issym() or member.islnk() or member.isdev():
                raise ValueError(f"Unsupported special tar entry in stage0 archive: {member.name}")
            target = (destination / member.name).resolve()
            if destination != target and destination not in target.parents:
                raise ValueError(f"Path traversal in stage0 archive: {member.name}")
        if hasattr(tarfile, "data_filter"):
            archive.extractall(destination, filter="data")
        else:
            archive.extractall(destination)
    compiler = destination / "woozy/woozyc"
    if not compiler.is_file():
        raise ValueError(f"Extracted stage0 archive missing woozy/woozyc: {destination}")
    return compiler


def _replace_file(source: Path, target: Path) -> None:
    try:
        os.replace(source, target)
    except OSError as exc:
        if exc.errno != errno.EXDEV:
            raise
        fd, tmp_name = tempfile.mkstemp(prefix=".stage0-file-", dir=target.parent)
        os.close(fd)
        tmp_path = Path(tmp_name)
        try:
            shutil.copy2(source, tmp_path)
            os.replace(tmp_path, target)
        except BaseException:
            tmp_path.unlink(missing_ok=True)
            raise


def _obsolete_files(destination: Path, current: dict[str, str]) -> list[Path]:
    manifest = destination / INSTALL_MANIFEST
    if manifest.is_symlink() or (manifest.exists() and not manifest.is_file()):
        raise ValueError(f"Invalid Stage-0 install manifest: {manifest}")
    if not manifest.exists():
        # A pre-manifest install cannot be distinguished from user files.
        return []
    previous = json.loads(manifest.read_text(encoding="utf-8"))
    if not isinstance(previous, dict) or "woozy/woozyc" not in previous:
        raise ValueError(f"Invalid Stage-0 install manifest: {manifest}")
    obsolete = []
    for name in previous.keys() - current.keys():
        rel = Path(name)
        if not name.startswith("woozy/") or ".." in rel.parts or str(rel) != name:
            raise ValueError(f"Invalid Stage-0 install path: {name}")
        target = destination / rel
        if target.is_symlink() or any((destination / parent).is_symlink() for parent in rel.parents):
            raise ValueError(f"Refusing to remove through a symlink: {target}")
        if not target.exists():
            continue
        if not target.is_file() or sha256_file(target) != previous[name]:
            raise ValueError(f"Refusing to remove modified Stage-0 file: {target}")
        obsolete.append(target)
    return obsolete


def _install_staged_tree(stage_dir: Path, destination: Path) -> None:
    if destination.is_symlink() or (destination.exists() and not destination.is_dir()):
        raise ValueError(f"Output path is not a directory: {destination}")
    dirs: list[Path] = []
    files: list[Path] = []
    for root, dirnames, filenames in os.walk(stage_dir):
        root_path = Path(root)
        rel_root = root_path.relative_to(stage_dir)
        for dirname in sorted(dirnames):
            rel = rel_root / dirname
            target = destination / rel
            if target.is_symlink() or (target.exists() and not target.is_dir()):
                raise ValueError(f"Refusing to overwrite non-directory path: {target}")
            dirs.append(rel)
        for filename in sorted(filenames):
            rel = rel_root / filename
            target = destination / rel
            if target.is_symlink() or (target.exists() and target.is_dir()):
                raise ValueError(f"Refusing to overwrite directory or symlink: {target}")
            files.append(rel)
    # The release archive contains only woozy/. Keep the install record
    # outside that tree and validate all removals before changing any files.
    if any(item.name != "woozy" for item in stage_dir.iterdir()):
        raise ValueError("Unexpected entry outside woozy/ in Stage-0 archive")
    current = {str(rel): sha256_file(stage_dir / rel) for rel in files}
    obsolete = _obsolete_files(destination, current)
    manifest = stage_dir / INSTALL_MANIFEST
    manifest.write_text(json.dumps(current, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    destination.mkdir(parents=True, exist_ok=True)
    for rel in dirs:
        (destination / rel).mkdir(parents=True, exist_ok=True)
    for target in obsolete:
        target.unlink()
    for rel in files:
        _replace_file(stage_dir / rel, destination / rel)
    _replace_file(manifest, destination / INSTALL_MANIFEST)


def extract_and_verify_stage0(archive_path: Path, destination: Path,
                              require_selfhost: bool = True,
                              expected_version: str | None = None) -> tuple[Path, str]:
    destination = destination.expanduser()
    if destination.is_symlink() or (destination.exists() and not destination.is_dir()):
        raise ValueError(f"Output path is not a directory: {destination}")
    resolved_dest = destination.resolve()
    parent = resolved_dest.parent
    stage_parent = parent if (parent.exists() and os.access(parent, os.W_OK)) else None
    with tempfile.TemporaryDirectory(prefix=".stage0-unpack-", dir=stage_parent) as tmp_dir:
        stage_dir = Path(tmp_dir)
        staged_compiler = safe_extract_tar_gz(archive_path, stage_dir)
        version = verify_compiler_binary(staged_compiler, require_selfhost=require_selfhost)
        if expected_version is not None and version.split()[:2] != ["woozyc", expected_version]:
            raise ValueError(f"Stage-0 version mismatch: {version!r}, expected {expected_version!r}")
        _install_staged_tree(stage_dir, resolved_dest)
    compiler = resolved_dest / "woozy/woozyc"
    if not compiler.is_file():
        raise ValueError(f"Installed stage0 compiler missing: {compiler}")
    return compiler, version


def pin_artifact(lock_path: Path, target: str, url: str, archive_path: Path,
                 version: str | None, release_tag: str | None, set_pinned_mode: bool) -> dict:
    if not url.startswith(("https://", "http://")):
        raise ValueError(f"Stage-0 URL must be http(s): {url}")
    digest = sha256_file(archive_path)
    data = load_lock(lock_path)
    stage0 = data["stage0"]
    artifacts = stage0.setdefault("artifacts", {})
    artifacts[target] = {"url": url, "archive_sha256": digest}
    if version:
        stage0["version"] = version
    if release_tag:
        stage0["release_tag"] = release_tag
    if set_pinned_mode:
        stage0["mode"] = "pinned_release"
    lock_path.write_text(json.dumps(data, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    return {"target": target, "url": url, "archive_sha256": digest, "mode": stage0["mode"]}


def resolve_stage0(args: argparse.Namespace) -> tuple[int, dict]:
    lock = load_lock(args.lock)
    target = args.target or host_target()
    stage0 = lock["stage0"]
    artifact = stage0.get("artifacts", {}).get(target, {})
    url = artifact.get("url", "")
    expected_sha = artifact.get("archive_sha256", "")

    if args.require_pinned:
        if args.local_compiler or args.allow_non_selfhost:
            raise ValueError("--require-pinned requires a selfhost archive, not a compiler override")
        if not url or not expected_sha:
            raise ValueError(f"No pinned stage0 artifact for {target} in {args.lock}")
        if args.sha256 and args.sha256.lower() != expected_sha.lower():
            raise ValueError("--sha256 differs from the pinned Stage-0 digest")
    local_compiler = args.local_compiler
    if not args.require_pinned and not args.local_archive:
        local_compiler = local_compiler or os.environ.get("WOOZY_STAGE0", "")
    if local_compiler:
        binary = Path(local_compiler).expanduser().resolve()
        version = verify_compiler_binary(binary, require_selfhost=not args.allow_non_selfhost)
        return 0, {"status": "ok", "source": "local_compiler", "target": target,
                   "compiler": str(binary), "version": version}

    if args.local_archive:
        archive = Path(args.local_archive).expanduser().resolve()
        if not archive.is_file():
            raise ValueError(f"Local stage0 archive not found: {archive}")
        expected_sha = args.sha256 or expected_sha
        actual_sha = sha256_file(archive)
        if expected_sha and actual_sha != expected_sha.lower():
            raise ValueError(f"Stage-0 archive SHA-256 mismatch: {actual_sha} != {expected_sha}")
        if not args.out_dir:
            raise ValueError("--out-dir is required when extracting an archive")
        out_dir = Path(args.out_dir).expanduser()
        compiler, version = extract_and_verify_stage0(
            archive, out_dir, require_selfhost=not args.allow_non_selfhost,
            expected_version=stage0["version"] if args.require_pinned else None,
        )
        return 0, {"status": "ok", "source": "local_archive", "target": target,
                   "archive_sha256": actual_sha, "compiler": str(compiler), "version": version}

    if not url and not expected_sha:
        if stage0.get("mode") == "pinned_release_or_transition" and not args.require_pinned:
            return EXIT_UNPINNED_TRANSITION, {
                "status": "unpinned_transition",
                "target": target,
                "message": "No pinned selfhost archive in contracts/stage0.lock.json yet; "
                           "pass WOOZY_STAGE0 or run one-time frozen C++ transition.",
            }
        raise ValueError(f"No pinned stage0 artifact for {target} in {args.lock}")
    if not url or not re.fullmatch(r"[0-9a-fA-F]{64}", expected_sha):
        raise ValueError(f"Incomplete or invalid Stage-0 pin for {target} in {args.lock}")

    if not args.out_dir:
        raise ValueError("--out-dir is required when downloading a pinned stage0 archive")
    out_dir = Path(args.out_dir).expanduser().resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    archive = out_dir / f"woozy-stage0-{target}.tar.gz"
    urllib.request.urlretrieve(url, archive)
    actual_sha = sha256_file(archive)
    if actual_sha != expected_sha.lower():
        archive.unlink(missing_ok=True)
        raise ValueError(f"Downloaded stage0 SHA-256 mismatch: {actual_sha} != {expected_sha}")
    extract_dir = out_dir / "extracted"
    compiler, version = extract_and_verify_stage0(
        archive, extract_dir, require_selfhost=not args.allow_non_selfhost,
        expected_version=stage0["version"],
    )
    return 0, {"status": "ok", "source": "pinned_release", "target": target,
               "archive_sha256": actual_sha, "compiler": str(compiler), "version": version}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lock", type=Path, default=DEFAULT_LOCK)
    parser.add_argument("--target", default=None)
    parser.add_argument("--out-dir", type=Path, default=None)
    parser.add_argument("--local-compiler", default=None)
    parser.add_argument("--local-archive", default=None)
    parser.add_argument("--sha256", default=None)
    parser.add_argument("--require-pinned", action="store_true")
    parser.add_argument("--allow-non-selfhost", action="store_true")
    parser.add_argument("--pin", action="store_true")
    parser.add_argument("--url", default=None)
    parser.add_argument("--archive", type=Path, default=None)
    parser.add_argument("--version", default=None)
    parser.add_argument("--release-tag", default=None)
    parser.add_argument("--set-pinned-mode", action="store_true")
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args()
    try:
        if args.pin:
            if not args.url or not args.archive:
                raise ValueError("--pin requires --url and --archive")
            target = args.target or host_target()
            report = pin_artifact(args.lock, target, args.url, args.archive,
                                  args.version, args.release_tag, args.set_pinned_mode)
            code = 0
        else:
            code, report = resolve_stage0(args)
    except (ValueError, OSError, KeyError, EOFError, tarfile.TarError, subprocess.TimeoutExpired) as exc:
        print(json.dumps({"status": "failed", "error": str(exc)}, ensure_ascii=False))
        return 1
    if args.json:
        print(json.dumps(report, ensure_ascii=False, indent=2))
    elif code == 0 and "compiler" in report:
        print(report["compiler"])
    else:
        print(json.dumps(report, ensure_ascii=False))
    return code


if __name__ == "__main__":
    raise SystemExit(main())
