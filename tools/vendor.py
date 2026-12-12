#!/usr/bin/env python3
"""Copy Woozy source projects and their dependencies into a new directory.

woozyc generates and checks each new lang.lock. The default is offline.
--fetch enables anonymous HTTPS for explicitly pinned Git and Woozy packages.
"""
from __future__ import annotations

import argparse
import datetime
import hashlib
import http.client
import ipaddress
import json
import os
from pathlib import Path
import re
import resource
import shutil
import socket
import ssl
import subprocess
import sys
import tarfile
import tempfile
import tomllib
from urllib.parse import urlsplit


MAX_BYTES = 64 * 1024 * 1024
MAX_FILES = 8192
TRIPLET = r"(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)"


def version_matches(expected, actual):
    """Check one fixed source version. Never search a registry or select a tag."""
    if not isinstance(expected, str) or not expected or not isinstance(actual, str):
        return False
    if expected[0] not in "^~<>=":
        return expected == actual
    match = re.fullmatch(TRIPLET + r"(?:\+[0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*)?", actual)
    if not match:
        return False
    value = tuple(map(int, match.groups()))
    for clause in expected.split(","):
        term = re.fullmatch(r"(\^|~|>=?|<=?|=)\s*" + TRIPLET, clause.strip())
        if not term:
            raise ValueError(f"invalid version requirement: {expected!r}")
        op = term[1]
        required = tuple(map(int, term.groups()[1:]))
        if op in ("^", "~"):
            # Caret keeps the first nonzero component, tilde keeps major.minor.
            keep = 2 if op == "~" else next((i + 1 for i, n in enumerate(required) if n), 3)
            if value < required or value[:keep] != required[:keep]:
                return False
        elif not {"=": value == required, ">": value > required, ">=": value >= required,
                  "<": value < required, "<=": value <= required}[op]:
            return False
    return True


def public_endpoint(url):
    # Accept a direct public DNS name and a plain path. Do not log untrusted
    # URLs on error: userinfo or signed query strings must not enter reports.
    if not re.fullmatch(r"https://(?:[A-Za-z0-9-]+\.)+[A-Za-z]+(?::443)?"
                        r"(?:/[A-Za-z0-9._~+-]+)+", url):
        raise ValueError("expected a direct public HTTPS URL without credentials or query")
    parsed = urlsplit(url)
    if any(part in (".", "..") for part in parsed.path.split("/")):
        raise ValueError("invalid HTTPS path")
    # Use the same checked IPv4 address for the transfer and retain the DNS
    # name for TLS validation. No proxy or second DNS lookup is needed.
    records = socket.getaddrinfo(parsed.hostname, 443, socket.AF_INET, socket.SOCK_STREAM)
    addresses = [ipaddress.ip_address(item[4][0]) for item in records]
    if not addresses or any(not ip.is_global or ip.is_multicast for ip in addresses):
        raise ValueError("expected a public HTTPS host")
    return parsed.hostname, str(addresses[0])


def copy_archive(src, destination):
    remaining = MAX_BYTES
    with destination.open("xb") as target:
        while chunk := src.read(min(remaining + 1, 1024 * 1024)):
            remaining -= len(chunk)
            if remaining < 0:
                raise ValueError("archive exceeds 64 MiB")
            target.write(chunk)


def download(url, endpoint, destination):
    host, address = endpoint
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.load_default_certs()
    client = http.client.HTTPSConnection(host, timeout=30, context=context)
    with socket.create_connection((address, 443), timeout=30) as sock:
        client.sock = context.wrap_socket(sock, server_hostname=host)
        try:
            client.request("GET", urlsplit(url).path)
            with client.getresponse() as response:
                if response.status != 200:
                    raise ValueError(f"archive download failed with HTTP {response.status}")
                if int(response.getheader("Content-Length", "0")) > MAX_BYTES:
                    raise ValueError("archive exceeds 64 MiB")
                copy_archive(response, destination)
        finally:
            client.close()


def limit_git_files():
    # Limit both the incoming Git pack and the uncompressed tar before they
    # fill local storage. Never increase a lower process limit.
    soft, hard = resource.getrlimit(resource.RLIMIT_FSIZE)
    if soft == resource.RLIM_INFINITY or soft > MAX_BYTES:
        resource.setrlimit(resource.RLIMIT_FSIZE, (MAX_BYTES, hard))


def git_archive(candidate, url, endpoint, pin, archive):
    work = archive.parent
    env = {"PATH": os.environ.get("PATH", os.defpath), "HOME": str(work),
           "GIT_CONFIG_NOSYSTEM": "1", "GIT_CONFIG_GLOBAL": os.devnull,
           "GIT_TERMINAL_PROMPT": "0", "GIT_OPTIONAL_LOCKS": "0",
           "GIT_NO_LAZY_FETCH": "1", "GIT_ALLOW_PROTOCOL": ""}
    if url:
        candidate = work / "repo"
        candidate.mkdir()

    def git(*args, network=False):
        return subprocess.run(["git", "--no-replace-objects", "-C", candidate, *args],
                              env={**env, "GIT_ALLOW_PROTOCOL": "https" if network else ""},
                              stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, text=True,
                              check=True, timeout=120, preexec_fn=limit_git_files).stdout

    if url:
        host, address = endpoint
        if "http.curloptResolve" not in git("help", "--config").splitlines():
            raise ValueError("HTTPS Git inputs require Git with http.curloptResolve")
        algorithm = "sha1" if len(pin) == 40 else "sha256"
        git("init", "-q", "--bare", "--template=", f"--object-format={algorithm}")
        git("-c", "http.followRedirects=false", "-c", "credential.helper=",
            "-c", f"http.curloptResolve={host}:443:{address}",
            "-c", "fetch.fsckObjects=true", "-c", "fetch.unpackLimit=1",
            "fetch", "-q", "--no-tags", "--no-recurse-submodules", "--depth=1",
            url, pin, network=True)
    # A 40-digit SHA-1 value can otherwise be accepted as an abbreviation
    # inside a SHA-256 repository. Reject annotated tag object IDs too.
    if git("rev-parse", "--verify", pin + "^{commit}").strip() != pin:
        raise ValueError(f"expected the full Git commit ID: {pin}")
    git("archive", "--format=tar", "--prefix=package/", f"--output={archive}", pin)


def toml_value(value):
    """Render TOML values, including nested tables, using only the standard library."""
    if isinstance(value, dict):
        return "{ " + ", ".join(f"{toml_value(k)} = {toml_value(v)}"
                                for k, v in value.items()) + " }"
    if isinstance(value, list):
        return "[" + ", ".join(map(toml_value, value)) + "]"
    if isinstance(value, (datetime.date, datetime.time)):
        return value.isoformat()
    if isinstance(value, float):
        return repr(value)
    return json.dumps(value, ensure_ascii=False).replace("\x7f", "\\u007f")


def write_manifest(target, document):
    content = "".join(f"{toml_value(k)} = {toml_value(v)}\n" for k, v in document.items())
    with target.open("x", encoding="utf-8") as output:
        output.write(content)


def source_files(root):
    """Include Woozy sources, not .git, credentials or arbitrary project files."""
    for entry in sorted(root.iterdir()):
        if entry.name.startswith("."):
            continue
        if entry.is_symlink():
            raise ValueError(f"symlink in source tree: {entry}")
        if entry.is_dir():
            yield from source_files(entry)
        elif entry.suffix == ".wz":
            if not entry.is_file():
                raise ValueError(f"not a regular file: {entry}")
            yield entry


def field(table, key, manifest):
    value = table.get(key) if isinstance(table, dict) else None
    if not isinstance(value, str) or not value:
        raise ValueError(f"{manifest}: missing or invalid {key}")
    return value


class LocalPins:
    """Materialize pinned inputs once per run, offline unless explicitly enabled."""

    def __init__(self, scratch, compiler, fetch=False):
        # Keep nested path references comparable even if the system temporary
        # directory is a symlink.
        self.scratch = scratch.resolve(strict=True)
        self.compiler = compiler
        self.fetch = fetch
        self.roots = {}
        self.records = {}
        self.inputs = set()

    def resolve(self, manifest, dep):
        kind = field(dep, "kind", manifest)
        digest = {"source": None, "git": "commit", "archive": "sha256"}.get(kind)
        if kind != "source" and not digest:
            raise ValueError(f"{manifest}: unsupported dependency kind {kind!r}")
        if unknown := dep.keys() - {"kind", "path", "url", "version", digest}:
            raise ValueError(f"{manifest}: unknown dependency keys: {sorted(unknown)}")
        if ("path" in dep) == ("url" in dep):
            raise ValueError(f"{manifest}: specify exactly one of path and url")
        url = field(dep, "url", manifest) if "url" in dep else None
        path = None if url else Path(field(dep, "path", manifest))
        candidate = None if url else manifest.parent / path
        for pinned in self.records:
            if manifest.is_relative_to(pinned):
                if (kind != "source" or url or path.is_absolute()
                        or not Path(os.path.normpath(candidate)).is_relative_to(pinned)):
                    raise ValueError(f"{manifest}: dependency leaves pinned tree")
        if url:
            if kind == "source":
                raise ValueError(f"{manifest}: only pinned Git or archive dependencies allow url")
            if not self.fetch:
                raise ValueError(f"{manifest}: offline, pass --fetch for pinned HTTPS inputs")
        else:
            candidate = candidate.resolve(strict=True)
        if kind == "source":
            return candidate
        if not url:
            if kind == "git":
                if not (candidate / ".git").exists():
                    raise ValueError(f"expected a local Git checkout: {candidate}")
                self.inputs.add(candidate)
            elif not candidate.is_file():
                raise ValueError(f"expected a local archive: {candidate}")
        pin = field(dep, digest, manifest).lower()
        pattern = r"[0-9a-f]{64}" if kind == "archive" else r"(?:[0-9a-f]{40}|[0-9a-f]{64})"
        if not re.fullmatch(pattern, pin):
            raise ValueError(f"{manifest}: require a full {digest}")
        endpoint = public_endpoint(url) if url else None
        key = (kind, pin)
        if key in self.roots:
            return self.roots[key]

        work = self.scratch / str(len(self.roots))
        work.mkdir()
        archive = work / "input.tar"
        if kind == "git":
            git_archive(candidate, url, endpoint, pin, archive)
        else:
            if url:
                download(url, endpoint, archive)
            else:
                with candidate.open("rb") as src:
                    copy_archive(src, archive)
            with archive.open("rb") as handle:
                if hashlib.file_digest(handle, "sha256").hexdigest() != pin:
                    raise ValueError(f"sha256 mismatch for {url or candidate}")
            subprocess.run([self.compiler, "verify", "--archive", archive,
                            "--sha256", pin], check=True, cwd=work)
        root = unpack(archive, work / "source")
        self.roots[key] = root
        self.records[root] = {"kind": kind, digest: pin}
        if url:
            self.records[root]["url"] = url
        return root


class Snapshot:
    """One graph per project. Aliases share a node by canonical directory."""

    def __init__(self, root, pins):
        self.root = root.resolve(strict=True)
        self.pins = pins
        self.names = {}
        self.targets = {self.root: Path(".")}
        self.sources = {}
        self.manifests = {}
        self.active = []
        self.entries = [self.root]
        tests = self.root / "tests"
        if tests.is_dir():
            if tests.is_symlink():
                raise ValueError(f"symlinked suite directory: {tests}")
            for suite in sorted(tests.iterdir()):
                if not (suite / "lang.toml").is_file():
                    continue
                if suite.is_symlink() or suite.name.startswith("."):
                    raise ValueError(f"nonportable suite directory: {suite}")
                self.targets[suite] = suite.relative_to(self.root)
                self.entries.append(suite)
        for entry in self.entries:
            self.visit(entry, "", None)

    def visit(self, root, alias, expected):
        if root in self.active:
            cycle = self.active[self.active.index(root):] + [root]
            raise ValueError("dependency cycle: " + " -> ".join(map(str, cycle)))
        manifest = root / "lang.toml"
        if not root.is_dir() or manifest.is_symlink():
            raise ValueError(f"invalid dependency directory or linked manifest: {root}")
        if root not in self.sources:
            if manifest.exists() or root in self.entries:
                if not manifest.is_file():
                    raise ValueError(f"expected regular manifest: {manifest}")
                document = tomllib.loads(manifest.read_text(encoding="utf-8"))
                package = document.get("package")
                name = field(package, "name", manifest)
                source = (root / field(package, "source_root", manifest)).resolve(strict=True)
                if not source.is_dir() or not source.is_relative_to(root):
                    raise ValueError(f"{manifest}: source_root must be inside its project")
                self.manifests[root] = document
            else:
                # A source dependency without lang.toml is itself the source root.
                source, name, document = root, alias, {}
            if not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", name):
                raise ValueError(f"{manifest}: invalid package name {name!r}")
            if root not in self.entries:
                previous = self.names.setdefault(name, root)
                if previous != root:
                    def describe(location):
                        version = self.manifests.get(location, {}).get("package", {}).get("version")
                        return f"{location} (version {version or 'unspecified'})"
                    raise ValueError(f"package conflict for {name}: {describe(previous)} and "
                                     f"{describe(root)}")
                self.targets[root] = Path("vendor") / name
            self.sources[root] = source
            deps = document.get("dependencies", {})
            if not isinstance(deps, dict):
                raise ValueError(f"{manifest}: expected a dependencies table")
            self.active.append(root)
            for key, dep in sorted(deps.items()):
                child = self.pins.resolve(manifest, dep)
                self.visit(child, key, dep.get("version"))
                deps[key] = {"kind": "source", "path": os.path.relpath(
                    self.targets[child], self.targets[root])}
            self.active.pop()
        if expected is not None:
            actual = self.manifests.get(root, {}).get("package", {}).get("version")
            if not version_matches(expected, actual):
                raise ValueError(f"version conflict for {alias}: expected {expected!r}, "
                                 f"found {actual!r} at {root}")

    def copy(self, destination):
        for root, source in self.sources.items():
            target = destination / self.targets[root]
            target.mkdir(parents=True, exist_ok=True)
            if root in self.manifests:
                document = self.manifests[root]
                document["package"]["source_root"] = "src"
                write_manifest(target / "lang.toml", document)
                target = target / "src"
                target.mkdir()
            for file in source_files(source):
                output = target / file.relative_to(source)
                output.parent.mkdir(parents=True, exist_ok=True)
                with file.open("rb") as src, output.open("xb") as dst:
                    shutil.copyfileobj(src, dst)
        records = {name: self.pins.records[path] for name, path in self.names.items()
                   if path in self.pins.records}
        if records:
            with (destination / "vendor/sources.json").open("x", encoding="utf-8") as output:
                json.dump(records, output, sort_keys=True, indent=2)
                output.write("\n")


def unpack(archive, target):
    total = 0
    with tarfile.open(archive, "r:*") as package:
        for count, member in enumerate(package, 1):
            name = Path(member.name)
            total += member.size
            if count > MAX_FILES or total > MAX_BYTES:
                raise ValueError("source archive exceeds 8192 entries or 64 MiB")
            if member.isdir():
                continue
            if not member.isfile() or name.is_absolute() or ".." in name.parts:
                raise ValueError(f"unexpected archive member: {member.name}")
            output = target / name
            output.parent.mkdir(parents=True, exist_ok=True)
            with package.extractfile(member) as src, output.open("xb") as dst:
                shutil.copyfileobj(src, dst)
    roots = list(target.iterdir())
    if len(roots) != 1 or not (roots[0] / "lang.toml").is_file():
        raise ValueError("expected a single packaged Woozy project")
    return roots[0]


def validate(snapshot, destination, compiler, test, verify_pack):
    def run(directory, *args):
        subprocess.run([compiler, *args], cwd=directory, check=True)

    def check(directory, generate):
        for entry in snapshot.entries:
            project = directory / snapshot.targets[entry] / "lang.toml"
            if generate:
                run(directory, "lock", "--project", project)
            run(directory, "lock", "--project", project, "--check")
            run(directory, "check", "--project", project)
        if test:
            run(directory, "test", "--project", directory / "lang.toml")

    check(destination, True)
    if verify_pack:
        with tempfile.TemporaryDirectory(prefix="woozy-vendor-check-") as scratch:
            archive = Path(scratch) / "project.tar.gz"
            run(destination, "pack", "--project", "lang.toml", "--output", archive)
            run(destination, "verify", "--archive", archive)
            check(unpack(archive, Path(scratch) / "unpacked"), False)


def snapshot_projects(args, scratch):
    compiler = shutil.which(str(args.compiler))
    if compiler is None:
        raise ValueError(f"compiler not found: {args.compiler}")
    compiler = Path(compiler).absolute()
    pins = LocalPins(scratch, compiler, args.fetch)
    out = args.out_dir
    if not out.name or out.name in {".", ".."} or os.path.lexists(out):
        raise ValueError(f"output path already exists or is invalid: {out}")
    out = out.parent.resolve(strict=True) / out.name
    if args.workspace:
        workspace = args.workspace.resolve(strict=True)
        if out.is_relative_to(workspace):
            raise ValueError("output must be outside the workspace")
        projects = {p.name: Snapshot(p, pins) for p in sorted(workspace.iterdir())
                    if not p.name.startswith(".") and (p / "lang.toml").is_file()}
        if not projects:
            raise ValueError(f"no immediate member projects in {workspace}")
    else:
        if args.project.name != "lang.toml":
            raise ValueError("--project must name a lang.toml file")
        projects = {"": Snapshot(args.project.parent, pins)}
    for graph in projects.values():
        for root in graph.sources.keys() | pins.inputs:
            if out.is_relative_to(root):
                raise ValueError(f"output must be outside input project: {root}")

    # mkdir is exclusive even if another process creates the target after
    # preflight. Never remove an existing user's directory on a failed run.
    out.mkdir(mode=0o700)
    try:
        for name, graph in projects.items():
            destination = out / name
            graph.copy(destination)
            validate(graph, destination, compiler, args.test, args.verify_pack)
    except BaseException:
        shutil.rmtree(out)
        raise
    print(f"vendor ok: {len(projects)} project(s) in {out}")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    inputs = parser.add_mutually_exclusive_group(required=True)
    inputs.add_argument("--project", type=Path, help="project lang.toml")
    inputs.add_argument("--workspace", type=Path, help="parent of independent projects")
    parser.add_argument("--out-dir", type=Path, required=True, help="new output directory")
    parser.add_argument("--compiler", default="woozyc", help="selfhost Woozy compiler")
    parser.add_argument("--fetch", action="store_true", help="allow pinned public HTTPS inputs")
    parser.add_argument("--test", action="store_true", help="also run each project's tests")
    parser.add_argument("--verify-pack", action="store_true",
                        help="pack, verify and repeat checks on a fresh extraction")
    args = parser.parse_args(argv)
    try:
        with tempfile.TemporaryDirectory(prefix="woozy-vendor-inputs-") as scratch:
            snapshot_projects(args, Path(scratch))
    except (OSError, ValueError, subprocess.SubprocessError, http.client.HTTPException,
            tarfile.TarError) as error:
        print(f"vendor error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
