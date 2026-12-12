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

sys.path.insert(0, str(PACKAGE / "selfhost"))
import bootstrap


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

    def test_strict_pin_checks_digest_and_version_before_updating(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            archive = self.make_stage0_archive(root, "candidate", b"ELF")
            lock = self.make_lock(root, url="https://example.invalid/woozy.tar.gz",
                                  sha=fetch_stage0.sha256_file(archive))
            args = argparse.Namespace(
                lock=lock, target="linux-x86_64", out_dir=root / "out",
                local_compiler=None, local_archive=str(archive), sha256="0" * 64,
                require_pinned=True, allow_non_selfhost=False,
            )
            with mock.patch.dict(os.environ, {"WOOZY_STAGE0": str(root / "other")}), \
                    mock.patch.object(fetch_stage0, "verify_compiler_binary") as verify:
                with self.assertRaisesRegex(ValueError, "differs from the pinned"):
                    fetch_stage0.resolve_stage0(args)
                verify.assert_not_called()
                args.sha256 = None
                verify.return_value = "woozyc 0.2.0-selfhost"
                with self.assertRaisesRegex(ValueError, "version mismatch"):
                    fetch_stage0.resolve_stage0(args)
                self.assertFalse(args.out_dir.exists())
                verify.return_value = "woozyc 0.1.0-selfhost (compiler-dev/1)"
                code, report = fetch_stage0.resolve_stage0(args)
                self.assertEqual(code, 0)
                self.assertEqual(report["source"], "local_archive")
                args.local_compiler = str(root / "other")
                with self.assertRaisesRegex(ValueError, "compiler override"):
                    fetch_stage0.resolve_stage0(args)

    def test_incomplete_pin_does_not_start_cpp_transition(self):
        with tempfile.TemporaryDirectory() as tmp, mock.patch.dict(os.environ, {"WOOZY_STAGE0": ""}):
            args = argparse.Namespace(
                lock=self.make_lock(Path(tmp), url="https://example.invalid/woozy.tar.gz"),
                target="linux-x86_64", out_dir=None, local_compiler=None, local_archive=None,
                sha256=None, require_pinned=False, allow_non_selfhost=False,
            )
            with self.assertRaisesRegex(ValueError, "Incomplete"):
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

    def make_stage0_archive(self, root: Path, name: str, binary_payload: bytes,
                            extra_files: dict[str, bytes] | None = None) -> Path:
        stage = root / f"build-{name}"
        compiler = stage / "woozy/woozyc"
        compiler.parent.mkdir(parents=True, exist_ok=True)
        compiler.write_bytes(binary_payload)
        compiler.chmod(0o755)
        for rel, content in (extra_files or {}).items():
            target = stage / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(content)
        archive = root / f"{name}.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            for item in sorted(stage.rglob("*")):
                tar.add(item, arcname=str(item.relative_to(stage)), recursive=False)
        return archive

    def test_local_archive_preserves_unrelated_files_and_updates_archive_files(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            lock = self.make_lock(root)
            out_dir = root / "out"
            out_dir.mkdir()
            keep_log = out_dir / "keep.log"
            keep_log.write_text("important-log\n", encoding="utf-8")
            nested_keep = out_dir / "notes/keep.txt"
            nested_keep.parent.mkdir(parents=True)
            nested_keep.write_text("nested\n", encoding="utf-8")
            inside_keep = out_dir / "woozy/custom.txt"
            inside_keep.parent.mkdir(parents=True)
            inside_keep.write_text("user-file\n", encoding="utf-8")

            archive_v1 = self.make_stage0_archive(
                root, "v1", b"\x7fELF-fake-v1", {
                    "woozy/runtime/marker.txt": b"v1",
                    "woozy/stdlib/pkg/old.wz": b"package pkg;",
                    "woozy/stdlib/removed/lib.wz": b"package removed;",
                }
            )
            archive_v2 = self.make_stage0_archive(
                root, "v2", b"\x7fELF-fake-v2", {
                    "woozy/runtime/marker.txt": b"v2",
                    "woozy/stdlib/pkg/new.wz": b"package pkg;",
                }
            )

            fake_run = mock.Mock(returncode=0, stdout="woozyc 0.1.0-selfhost\n", stderr="")
            with mock.patch.dict(os.environ, {}, clear=False), \
                 mock.patch.object(fetch_stage0.subprocess, "run", return_value=fake_run):
                os.environ.pop("WOOZY_STAGE0", None)
                args_v1 = argparse.Namespace(
                    lock=lock, target="linux-x86_64", out_dir=out_dir,
                    local_compiler=None, local_archive=str(archive_v1), sha256=None,
                    require_pinned=False, allow_non_selfhost=False,
                )
                code, report = fetch_stage0.resolve_stage0(args_v1)
                self.assertEqual(code, 0)
                self.assertEqual(report["compiler"], str((out_dir / "woozy/woozyc").resolve()))
                self.assertEqual(keep_log.read_text(encoding="utf-8"), "important-log\n")
                self.assertEqual(nested_keep.read_text(encoding="utf-8"), "nested\n")
                self.assertEqual(inside_keep.read_text(encoding="utf-8"), "user-file\n")
                self.assertEqual((out_dir / "woozy/woozyc").read_bytes(), b"\x7fELF-fake-v1")
                self.assertEqual((out_dir / "woozy/runtime/marker.txt").read_bytes(), b"v1")
                stdlib = out_dir / "woozy/stdlib"
                self.assertTrue((stdlib / "pkg/old.wz").is_file())
                user_file = stdlib / "removed/custom.wz"
                user_file.write_bytes(b"package custom;")

                args_v2 = argparse.Namespace(
                    lock=lock, target="linux-x86_64", out_dir=out_dir,
                    local_compiler=None, local_archive=str(archive_v2), sha256=None,
                    require_pinned=False, allow_non_selfhost=False,
                )
                code2, _ = fetch_stage0.resolve_stage0(args_v2)
                self.assertEqual(code2, 0)
                self.assertEqual(keep_log.read_text(encoding="utf-8"), "important-log\n")
                self.assertEqual(nested_keep.read_text(encoding="utf-8"), "nested\n")
                self.assertEqual(inside_keep.read_text(encoding="utf-8"), "user-file\n")
                self.assertEqual((out_dir / "woozy/woozyc").read_bytes(), b"\x7fELF-fake-v2")
                self.assertEqual((out_dir / "woozy/runtime/marker.txt").read_bytes(), b"v2")
                self.assertFalse((stdlib / "pkg/old.wz").exists())
                self.assertFalse((stdlib / "removed/lib.wz").exists())
                self.assertEqual((stdlib / "pkg/new.wz").read_bytes(), b"package pkg;")
                self.assertEqual(user_file.read_bytes(), b"package custom;")

    def test_upgrade_refuses_changed_obsolete_files_before_install(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            out = root / "out"
            first = self.make_stage0_archive(root, "first", b"v1", {"woozy/stdlib/pkg/old.wz": b"old"})
            second = self.make_stage0_archive(root, "second", b"v2")
            with mock.patch.object(fetch_stage0, "verify_compiler_binary", return_value="selfhost"):
                fetch_stage0.extract_and_verify_stage0(first, out)
                pkg = out / "woozy/stdlib/pkg"
                old = pkg / "old.wz"
                old.write_bytes(b"edited")
                with self.assertRaisesRegex(ValueError, "modified"):
                    fetch_stage0.extract_and_verify_stage0(second, out)
                self.assertEqual(old.read_bytes(), b"edited")
                old.write_bytes(b"old")
                pkg.rename(root / "outside")
                pkg.symlink_to(root / "outside")
                with self.assertRaisesRegex(ValueError, "symlink"):
                    fetch_stage0.extract_and_verify_stage0(second, out)
                self.assertEqual((root / "outside/old.wz").read_bytes(), b"old")
                self.assertEqual((out / "woozy/woozyc").read_bytes(), b"v1")

    def test_upgrade_refuses_path_traversal_in_install_manifest(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            out = root / "out"
            out.mkdir()
            keep = root / "keep"
            keep.write_bytes(b"value")
            (out / fetch_stage0.INSTALL_MANIFEST).write_text(json.dumps({
                "woozy/woozyc": "old", "woozy/../../keep": fetch_stage0.sha256_file(keep)
            }), encoding="utf-8")
            archive = self.make_stage0_archive(root, "new", b"v2")
            with mock.patch.object(fetch_stage0, "verify_compiler_binary", return_value="selfhost"):
                with self.assertRaisesRegex(ValueError, "install path"):
                    fetch_stage0.extract_and_verify_stage0(archive, out)
            self.assertEqual(keep.read_bytes(), b"value")
            self.assertFalse((out / "woozy").exists())

    def test_failed_verification_leaves_out_dir_untouched(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            lock = self.make_lock(root)
            out_dir = root / "out"
            out_dir.mkdir()
            keep_log = out_dir / "keep.log"
            keep_log.write_text("keep-me\n", encoding="utf-8")
            existing_compiler = out_dir / "woozy/woozyc"
            existing_compiler.parent.mkdir(parents=True)
            existing_compiler.write_bytes(b"existing-binary")

            bad_archive = self.make_stage0_archive(root, "bad", b"not-an-elf-binary")
            args = argparse.Namespace(
                lock=lock, target="linux-x86_64", out_dir=out_dir,
                local_compiler=None, local_archive=str(bad_archive), sha256=None,
                require_pinned=False, allow_non_selfhost=False,
            )
            with mock.patch.dict(os.environ, {}, clear=False):
                os.environ.pop("WOOZY_STAGE0", None)
                with self.assertRaises(ValueError):
                    fetch_stage0.resolve_stage0(args)
            self.assertEqual(keep_log.read_text(encoding="utf-8"), "keep-me\n")
            self.assertEqual(existing_compiler.read_bytes(), b"existing-binary")


class SelfhostBootstrapTest(unittest.TestCase):
    def test_selfhost_seed_uses_frozen_resources_and_compares_generations(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            for folder in ("selfhost/src", "stdlib", "runtime", "llvm/bin"):
                (root / folder).mkdir(parents=True)
            for name in ("selfhost/src/main.wz", "selfhost/lang.toml", "stdlib/lib.wz"):
                (root / name).write_text(name)
            for name in bootstrap.RUNTIME_ARCHIVES:
                (root / "runtime" / name).write_text(name)
            for name in bootstrap.TOOL_NAMES:
                (root / "llvm/bin" / name).write_text(name)
            seed = root / "woozyc"
            seed.write_bytes(b"\x7fELF")
            seed.chmod(0o755)
            args = argparse.Namespace(
                stage0_kind="selfhost", stage0=seed, stages=3, opt="0", jobs=2,
                toolchain=root / "llvm", runtime_dir=root / "runtime", libxml_dir=root,
                strace=str(seed), timeout=10,
            )

            def process(command, cwd, env, timeout):
                compiler = Path(command[command.index("build") - 1])
                self.assertIn("--source-make", command)
                self.assertNotIn("--package-objects", command)
                self.assertEqual(command[command.index("--jobs") + 1], "2")
                for name in ("runtime", "stdlib", "toolchain"):
                    self.assertEqual((compiler.parent / name).resolve(), args.out_dir / "resources" / name)
                trace = Path(command[command.index("-o") + 1])
                trace.write_text(f'execve("{compiler}", [], 0) = 0')
                output = Path(command[command.index("--out-dir") + 1])
                output.mkdir()
                binary = output / "program"
                binary.write_bytes(b"different" if mismatch and output.parent.name == "stage3" else b"same")
                binary.chmod(0o755)
                return dict(stdout=b'{"status":"ok"}', stderr=b'', exit=0, timed_out=False,
                            cleanup_complete=True, abandoned_pipes=False)

            version = mock.Mock(stdout="woozyc 0.1.0-selfhost (compiler-dev/1)", returncode=0)
            with mock.patch.object(bootstrap, "ROOT", root), \
                    mock.patch.object(bootstrap.subprocess, "run", return_value=version), \
                    mock.patch.object(bootstrap, "_run_process_impl", side_effect=process):
                for mismatch in (False, True):
                    args.out_dir = root / ("mismatch" if mismatch else "ok")
                    if mismatch:
                        with self.assertRaisesRegex(RuntimeError, "binaries differ"):
                            bootstrap.run(args)
                    else:
                        bootstrap.run(args)
                    report = json.loads((args.out_dir / "result.json").read_text())
                    self.assertEqual(report["stage23_binary_equal"], not mismatch)
                    self.assertTrue(report["stage0"]["uses_copied_resources"])
                    self.assertEqual(report["stages"][0]["compiler"],
                                     str(args.out_dir / "resources/stage0/woozyc"))
                    self.assertEqual(len(report["stages"]), 3)


if __name__ == "__main__":
    unittest.main()
