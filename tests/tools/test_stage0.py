#!/usr/bin/env python3
"""Unit tests for tools/fetch_stage0.py."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import sys
import tarfile
import tempfile
import unittest
from unittest import mock

PACKAGE = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(PACKAGE / "tools"))
import fetch_stage0


class FetchStage0Test(unittest.TestCase):
    def make_lock(self, root: Path, mode: str = "pinned_release_or_transition",
                  url: str = "", sha: str = "") -> Path:
        lock = root / "stage0.lock.json"
        lock.write_text(json.dumps({
            "schema_version": 1,
            "contract": "compiler-dev/1",
            "compiler_owner": "selfhost",
            "cpp_compiler": {
                "status": "frozen",
                "frozen_directories": ["src/", "include/"],
                "active_directories": ["selfhost/", "stdlib/", "runtime/"],
            },
            "stage0": {
                "mode": mode,
                "version": "0.1.0-selfhost",
                "release_tag": "v0.1.0",
                "artifacts": {
                    "linux-x86_64": {"url": url, "archive_sha256": sha},
                },
            },
        }), encoding="utf-8")
        return lock

    def test_unpinned_transition_returns_exit_code_2(self):
        with tempfile.TemporaryDirectory() as tmp:
            lock = self.make_lock(Path(tmp))
            args = argparse.Namespace(
                lock=lock, target="linux-x86_64", out_dir=None,
                local_compiler=None, local_archive=None, sha256=None,
                require_pinned=False, allow_non_selfhost=False,
            )
            with mock.patch.dict(os.environ, {}, clear=False):
                os.environ.pop("WOOZY_STAGE0", None)
                code, report = fetch_stage0.resolve_stage0(args)
            self.assertEqual(code, fetch_stage0.EXIT_UNPINNED_TRANSITION)
            self.assertEqual(report["status"], "unpinned_transition")

    def test_require_pinned_rejects_unpinned_lock(self):
        with tempfile.TemporaryDirectory() as tmp:
            lock = self.make_lock(Path(tmp))
            args = argparse.Namespace(
                lock=lock, target="linux-x86_64", out_dir=None,
                local_compiler=None, local_archive=None, sha256=None,
                require_pinned=True, allow_non_selfhost=False,
            )
            with mock.patch.dict(os.environ, {}, clear=False):
                os.environ.pop("WOOZY_STAGE0", None)
                with self.assertRaises(ValueError):
                    fetch_stage0.resolve_stage0(args)

    def test_pin_updates_sha256_and_mode(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            lock = self.make_lock(root)
            archive = root / "woozy-linux-x86_64.tar.gz"
            archive.write_bytes(b"fake-tarball")
            expected = hashlib.sha256(b"fake-tarball").hexdigest()
            report = fetch_stage0.pin_artifact(
                lock, "linux-x86_64",
                "https://example.invalid/woozy-linux-x86_64.tar.gz",
                archive, "0.1.0-selfhost", "v0.1.0", True,
            )
            self.assertEqual(report["archive_sha256"], expected)
            self.assertEqual(report["mode"], "pinned_release")
            saved = json.loads(lock.read_text(encoding="utf-8"))
            self.assertEqual(saved["stage0"]["artifacts"]["linux-x86_64"]["archive_sha256"], expected)

    def test_safe_extract_rejects_path_traversal(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            archive = root / "evil.tar.gz"
            payload = root / "p"
            payload.write_bytes(b"x")
            with tarfile.open(archive, "w:gz") as tar:
                tar.add(payload, arcname="../escape")
            with self.assertRaises(ValueError):
                fetch_stage0.safe_extract_tar_gz(archive, root / "out")


if __name__ == "__main__":
    unittest.main()
