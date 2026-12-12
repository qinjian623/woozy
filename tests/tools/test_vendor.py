"""Offline tests for tools/vendor.py. Pass --compiler to run real package tests."""
import argparse
import contextlib
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import tomllib
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import vendor


COMPILER = None
HOST = "packages.example.invalid"
ADDRESS = "93.184.216.34"
PUBLIC_DNS = [(socket.AF_INET, socket.SOCK_STREAM, 6, "", (ADDRESS, 443))]


def project(directory, name, deps="", source=None, version="1.0.0"):
    (directory / "src").mkdir(parents=True)
    manifest = directory / "lang.toml"
    manifest.write_text(
        'schema_version = 1\n[package]\n'
        f'name = "{name}"\nversion = "{version}"\nsource_root = "src"\n'
        'entry = "app"\n[build]\nbackend = "native"\nword_bits = 64\n' + deps)
    (directory / "src/main.wz").write_text(source or f"package {name};\npub func test_ok() {{}}\n")
    return manifest


def source_dep(alias, path, version=None):
    text = f'[dependencies.{alias}]\nkind = "source"\npath = "{path}"\n'
    if version:
        text += f'version = "{version}"\n'
    return text


def tree(root):
    return {f.relative_to(root): f.read_bytes() for f in root.rglob("*") if f.is_file()}


class VendorTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="woozy-vendor-tests-")
        self.addCleanup(temp.cleanup)
        self.base = Path(temp.name)
        self.workspace = self.base / "workspace"
        self.out = self.base / "snapshot"
        self.root = self.workspace / "sample"
        self.lib = self.workspace / "demo"
        self.util = self.workspace / "util"
        project(self.util, "util", source='package util;\npub func hello() string { return "ok"; }\n'
                'pub func test_util() {}\n')
        project(self.lib, "demo", source_dep("util", "../util"),
                'package demo;\nimport "util" as util;\n'
                'pub func hello() string { return util.hello(); }\npub func test_demo() {}\n')
        self.manifest = project(self.root, "sample", source_dep("demo", "../demo"),
                                'package app;\nimport "demo" as demo;\nfunc main() {}\n'
                                'pub func test_use() { let greeting = demo.hello(); }\n')

    def invoke(self, *args, project=True, output=None, error=None):
        inputs = ["--project", self.manifest] if project else ["--workspace", self.workspace]
        options = [*inputs, "--out-dir", output or self.out, "--compiler", COMPILER or sys.executable, *args]
        log = io.StringIO()
        with contextlib.redirect_stderr(log):
            code = vendor.main([str(arg) for arg in options])
        if error is None:
            self.assertEqual(code, 0, log.getvalue())
        else:
            self.assertEqual(code, 1, log.getvalue())
            self.assertIn(error, log.getvalue())

    def test_alias_and_transitive_paths(self):
        with self.manifest.open("a") as f:
            f.write(source_dep("alias", "../demo/.", "1.0.0"))
        pins = vendor.LocalPins(self.base, COMPILER)
        vendor.Snapshot(self.root, pins).copy(self.out)
        deps = tomllib.loads((self.out / "lang.toml").read_text())["dependencies"]
        self.assertEqual(deps["demo"], deps["alias"])
        self.assertEqual(deps["demo"]["path"], "vendor/demo")
        nested = tomllib.loads((self.out / "vendor/demo/lang.toml").read_text())
        self.assertEqual(nested["dependencies"]["util"]["path"], "../util")
        self.assertTrue((self.out / "vendor/util/src/main.wz").is_file())

    def test_conflict_cycle_and_pin(self):
        other = self.base / "other"
        project(other, "demo", version="2.0.0")
        with self.manifest.open("a") as f:
            f.write(source_dep("other", str(other)))
        self.invoke(error="package conflict for demo")
        self.manifest.write_text(self.manifest.read_text().split("[dependencies.other]")[0] +
                                 'version = "2.0.0"\n')
        self.invoke(error="version conflict for demo")
        with (self.util / "lang.toml").open("a") as f:
            f.write(source_dep("sample", "../sample"))
        self.invoke(error="dependency cycle")
        self.assertFalse(self.out.exists())

    def test_all_aliases_and_transitive_constraints(self):
        with self.manifest.open("a") as f:
            f.write(source_dep("direct", "../util", "^1.0.0"))
        dep = self.lib / "lang.toml"
        with dep.open("a") as f:
            f.write('version = ">=1.0.0, <1.1.0"\n')
        vendor.Snapshot(self.root, vendor.LocalPins(self.base, COMPILER)).copy(self.out)
        dep.write_text(dep.read_text().replace(">=1.0.0", ">=1.0.1"))
        self.invoke(output=self.base / "bad", error="version conflict for util")

    def test_stable_version_ranges(self):
        for requirement, valid, invalid in (
                ("^1.2.3", "1.9.0", "2.0.0"), ("^0.2.1", "0.2.2", "0.3.0"),
                ("^0.0.3", "0.0.3", "0.0.4"), ("~2.1.4", "2.1.9+build", "2.2.0"),
                (">1.0.0, <=1.5.1", "1.5.1", "1.0.0"),
                ("=2.0.0", "2.0.0+build", "2.0.0-beta"),
                ("1.0.0-rc", "1.0.0-rc", "1.0.0")):
            with self.subTest(requirement=requirement):
                self.assertTrue(vendor.version_matches(requirement, valid))
                self.assertFalse(vendor.version_matches(requirement, invalid))
        with self.assertRaisesRegex(ValueError, "invalid version requirement"):
            vendor.version_matches("^01.0.0", "1.0.0")

    def remote_dep(self, kind, url, pin):
        manifest = self.lib / "lang.toml"
        digest = "sha256" if kind == "archive" else "commit"
        manifest.write_text(manifest.read_text().split("[dependencies.util]")[0] +
                            f'[dependencies.util]\nkind = "{kind}"\nurl = "{url}"\n'
                            f'{digest} = "{pin}"\nversion = "^1.0.0"\n')

    def test_offline_and_invalid_inputs_do_not_connect(self):
        with mock.patch("vendor.socket.getaddrinfo", side_effect=AssertionError("unexpected DNS")):
            for kind, size in (("git", 40), ("archive", 64)):
                self.remote_dep(kind, f"https://{HOST}/util", "a" * size)
                self.invoke(error="offline")
                self.remote_dep(kind, f"https://{HOST}/util", "HEAD")
                self.invoke("--fetch", error="require a full")
                for url in ("http://localhost/util", "ssh://example.invalid/util",
                            f"https://user@{HOST}/util", f"https://{HOST}/util?query",
                            "https://127.0.0.1/repo", f"https://{HOST}/../other"):
                    self.remote_dep(kind, url, "a" * size)
                    self.invoke("--fetch", error="HTTPS")
        self.remote_dep("archive", f"https://{HOST}/util.tar.gz", "a" * 64)
        local = [(socket.AF_INET, socket.SOCK_STREAM, 6, "", ("127.0.0.1", 443))]
        with mock.patch("vendor.socket.getaddrinfo", return_value=PUBLIC_DNS + local):
            self.invoke("--fetch", error="public HTTPS host")
        self.assertFalse(self.out.exists())

    @contextlib.contextmanager
    def https(self, data, status=200):
        # Local socket pair, no listener, DNS or external TLS connection.
        server, client = socket.socketpair()
        with server, client:
            server.sendall(f"HTTP/1.1 {status} test\r\nContent-Length: {len(data)}\r\n\r\n".encode() + data)
            server.shutdown(socket.SHUT_WR)
            with (mock.patch("vendor.socket.getaddrinfo", return_value=PUBLIC_DNS),
                  mock.patch("vendor.socket.create_connection", return_value=client) as connect,
                  mock.patch("vendor.ssl.SSLContext.wrap_socket", return_value=client) as wrap):
                yield
            connect.assert_called_once_with((ADDRESS, 443), timeout=30)
            wrap.assert_called_once_with(client, server_hostname=HOST)
            request = server.recv(4096)
            self.assertIn(b"GET /util.tar.gz HTTP/1.1", request)
            self.assertNotIn(b"authorization:", request.lower())

    def test_https_errors_and_limits(self):
        self.remote_dep("archive", f"https://{HOST}/util.tar.gz", "a" * 64)
        before = set(self.base.iterdir())
        with mock.patch.object(tempfile, "tempdir", str(self.base)):
            with self.https(b"", status=302):
                self.invoke("--fetch", error="HTTP 302")
            with self.https(b"incorrect data"):
                self.invoke("--fetch", error="sha256 mismatch")
        self.assertEqual(set(self.base.iterdir()), before)
        with mock.patch.object(vendor, "MAX_BYTES", 4):
            with self.https(b"12345"):
                self.invoke("--fetch", error="exceeds")
            with self.assertRaisesRegex(ValueError, "exceeds"):
                vendor.copy_archive(io.BytesIO(b"12345"), self.base / "partial")
        self.assertFalse(self.out.exists())

    def test_pinned_manifests_cannot_start_other_downloads(self):
        pins = vendor.LocalPins(self.base, COMPILER, fetch=True)
        pins.records[self.lib.resolve()] = {"kind": "git", "commit": "a" * 40}
        with mock.patch("vendor.socket.getaddrinfo", side_effect=AssertionError("unexpected DNS")):
            for dependency in ({"kind": "source", "path": "../util"},
                               {"kind": "git", "url": f"https://{HOST}/util", "commit": "b" * 40}):
                with self.assertRaisesRegex(ValueError, "leaves pinned tree"):
                    pins.resolve(self.lib.resolve() / "lang.toml", dependency)

    def test_refuse_overwrite_and_links(self):
        before = tree(self.workspace)
        self.out.mkdir()
        (self.out / "keep").write_text("untouched")
        self.invoke(error="already exists")
        self.assertEqual((self.out / "keep").read_text(), "untouched")
        self.invoke(output=self.root / "out", error="outside input project")
        link = self.base / "link"
        link.symlink_to(self.base / "missing")
        self.invoke(output=link, error="already exists")
        self.assertTrue(link.is_symlink())
        self.assertEqual(tree(self.workspace), before)
        (self.lib / "src/linked.wz").symlink_to(self.manifest)
        self.invoke(output=self.base / "other", error="symlink in source tree")
        self.assertFalse((self.base / "other").exists())

    def test_real_pack_unpack(self):
        if not COMPILER:
            self.skipTest("requires --compiler")
        (self.root / "lang.lock").write_text("old lock\n")
        (self.root / ".env").write_text("private")
        before = tree(self.workspace)
        self.invoke("--verify-pack", "--test")
        self.assertEqual(tree(self.workspace), before)
        self.assertFalse((self.out / ".env").exists())
        lock = (self.out / "lang.lock").read_text()
        self.assertIn('source "vendor/util/src/main.wz"', lock)
        self.assertNotIn(str(self.workspace), lock)
        self.workspace.rename(self.base / "originals")
        subprocess.run([COMPILER, "check", "--project", self.out / "lang.toml"], check=True)

    def test_real_workspace(self):
        if not COMPILER:
            self.skipTest("requires --compiler")
        self.invoke(project=False)
        self.assertEqual({p.name for p in self.out.iterdir()}, {"sample", "demo", "util"})
        for child in self.out.iterdir():
            self.assertTrue((child / "lang.lock").is_file())
        self.assertTrue((self.out / "sample/vendor/util/src/main.wz").is_file())
        self.assertTrue((self.out / "demo/vendor/util/src/main.wz").is_file())

    def git_fixture(self):
        def git(*args):
            return subprocess.check_output(["git", "-C", self.util, *args], text=True,
                                           env={"HOME": str(self.base), "PATH": os.environ["PATH"],
                                                "GIT_CONFIG_NOSYSTEM": "1"}).strip()

        git("init", "-q")
        git("add", "src/main.wz", "lang.toml")
        git("-c", "user.name=Vendor Test", "-c", "user.email=vendor@example.invalid",
            "-c", "commit.gpgsign=false", "commit", "-qm", "fixture")
        pinned = git("rev-parse", "HEAD")
        (self.util / "src/main.wz").write_text("uncommitted changes")
        return pinned

    @unittest.skipUnless(shutil.which("git"), "requires local git")
    def test_offline_git_pin(self):
        pinned = self.git_fixture()
        dep = self.lib / "lang.toml"
        dep.write_text(dep.read_text().replace('kind = "source"', 'kind = "git"') +
                       f'commit = "{pinned}"\n')
        scratch = self.base / "pins"
        scratch.mkdir()
        vendor.Snapshot(self.root, vendor.LocalPins(scratch, COMPILER)).copy(self.out)
        self.assertIn("func hello()", (self.out / "vendor/util/src/main.wz").read_text())
        records = json.loads((self.out / "vendor/sources.json").read_text())
        self.assertEqual(records["util"]["commit"], pinned)
        dep.write_text(dep.read_text().replace(pinned, "HEAD"))
        self.invoke(output=self.base / "bad", error="full commit")

    @unittest.skipUnless(shutil.which("git"), "requires local git")
    def test_https_git_uses_anonymous_pinned_fetch(self):
        pinned = self.git_fixture()
        url = f"https://{HOST}/util.git"
        self.remote_dep("git", url, pinned)
        real_run = subprocess.run
        fetched = []

        def local_transport(command, **options):
            if "fetch" in command:
                self.assertEqual(command[-2:], [url, pinned])
                self.assertIn(f"http.curloptResolve={HOST}:443:{ADDRESS}", command)
                self.assertIn("http.followRedirects=false", command)
                self.assertIn("credential.helper=", command)
                env = options["env"]
                self.assertEqual(env["GIT_ALLOW_PROTOCOL"], "https")
                self.assertEqual(env["GIT_TERMINAL_PROMPT"], "0")
                self.assertNotIn("SSH_AUTH_SOCK", env)
                self.assertNotIn("GIT_ASKPASS", env)
                # Only the transport changes. Git fetch, commit resolution and
                # archive generation all run against our own local fixture.
                options["env"] = {**env, "GIT_ALLOW_PROTOCOL": "file"}
                command = [*command[:-2], self.util.as_uri(), pinned]
                fetched.append(pinned)
            return real_run(command, **options)

        with (mock.patch("vendor.socket.getaddrinfo", return_value=PUBLIC_DNS),
              mock.patch("vendor.subprocess.run", side_effect=local_transport)):
            if COMPILER:
                self.invoke("--fetch", "--verify-pack")
            else:
                scratch = self.base / "pins"
                scratch.mkdir()
                pins = vendor.LocalPins(scratch, COMPILER, fetch=True)
                vendor.Snapshot(self.root, pins).copy(self.out)
        self.assertEqual(fetched, [pinned])
        record = json.loads((self.out / "vendor/sources.json").read_text())["util"]
        self.assertEqual(record, {"kind": "git", "url": url, "commit": pinned})
        self.assertIn("func hello()", (self.out / "vendor/util/src/main.wz").read_text())

    def test_real_verified_archive(self):
        if not COMPILER:
            self.skipTest("requires --compiler")
        archive = self.base / "util.tar.gz"
        subprocess.run([COMPILER, "pack", "--project", self.util / "lang.toml",
                        "--output", archive], check=True)
        digest = hashlib.sha256(archive.read_bytes()).hexdigest()
        manifest = self.lib / "lang.toml"
        original = manifest.read_text().split("[dependencies.util]")[0]
        local = (original + '[dependencies.util]\nkind = "archive"\npath = "../../util.tar.gz"\n'
                 f'sha256 = "{digest}"\n')
        manifest.write_text(local)
        self.invoke("--verify-pack")
        records = json.loads((self.out / "vendor/sources.json").read_text())
        self.assertEqual(records["util"]["sha256"], digest)
        url = f"https://{HOST}/util.tar.gz"
        self.remote_dep("archive", url, digest)
        before = tree(self.workspace)
        remote = self.base / "remote"
        with self.https(archive.read_bytes()):
            self.invoke("--fetch", "--verify-pack", output=remote)
        self.assertEqual(tree(self.workspace), before)
        remote_record = json.loads((remote / "vendor/sources.json").read_text())["util"]
        self.assertEqual(remote_record, {"kind": "archive", "url": url, "sha256": digest})
        manifest.write_text(local)
        archive.write_bytes(b"wrong archive")
        self.invoke(output=self.base / "bad", error="sha256 mismatch")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--compiler", type=Path)
    args, remaining = parser.parse_known_args()
    if args.compiler:
        COMPILER = args.compiler.resolve(strict=True)
    unittest.main(argv=[sys.argv[0], *remaining])
