"""Build the SQLite reservation API and reverse proxy and test them on loopback."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing, contextmanager
import http.client
import os
from pathlib import Path
import select
import shutil
import signal
import socket
import sqlite3
import subprocess
import tempfile

from run_tests import ROOT, prepare_adapter


HOST = "127.0.0.1"
COLLECTION = "/reservations"
ITEM = "/reservations/42"


def build(cli, opt, root, out):
    prepare_adapter(root, "sqlite", "sqlite3", "example_sqlite")

    def compile_service(name, source):
        project = root / name
        shutil.copytree(source / "src", project / "src")
        shutil.copyfile(source / "lang.toml", project / "lang.toml")
        command = [cli, "build", "--project", "lang.toml", "--opt", opt,
                   "--out-dir", out / name]
        # LLVM verification can take several minutes for the async HTTP code.
        # Keep the compiler and its LLVM tools in the same process group.
        with subprocess.Popen(command, cwd=project, start_new_session=True) as compiler:
            try:
                status = compiler.wait(timeout=3600)
            except subprocess.TimeoutExpired:
                os.killpg(compiler.pid, signal.SIGKILL)
                raise
            if status:
                raise subprocess.CalledProcessError(status, command)

    with ThreadPoolExecutor(max_workers=2) as pool:
        rest = pool.submit(compile_service, "rest", ROOT / "rest")
        proxy = pool.submit(compile_service, "proxy", ROOT.parent / "reverse_proxy")
        rest.result()
        proxy.result()


@contextmanager
def serve(root, program, *args):
    server = subprocess.Popen([program, *map(str, args)], cwd=root,
                              stdout=subprocess.PIPE, text=True)
    try:
        if not select.select([server.stdout], [], [], 10)[0]:
            raise TimeoutError(f"{program} did not announce its address")
        fields = server.stdout.readline().split()
        if len(fields) != 3 or fields[:2] != ["LISTENING", HOST]:
            raise RuntimeError(f"{program} startup failed: {fields}")
        yield int(fields[2])
        if server.poll() is not None:
            raise RuntimeError(f"{program} exited with {server.returncode}")
    finally:
        server.terminate()
        try:
            server.wait(timeout=5)
        except subprocess.TimeoutExpired:
            server.kill()
            server.wait()
            raise
        finally:
            server.stdout.close()


def expect(port, method, path, status, body=None, data=None, headers=None):
    with closing(http.client.HTTPConnection(HOST, port, timeout=6)) as client:
        client.request(method, path, body=data, headers=headers or {})
        response = client.getresponse()
        actual = response.read()
        if response.status != status or (body is not None and actual != body):
            raise AssertionError(
                f"{method} {path}: expected {status} {body!r}, got {response.status} {actual!r}")
        return response.headers


def reservations(root, rest, proxy):
    blocked = root / "unavailable"
    (blocked / "reservations.sqlite3").mkdir(parents=True)
    with serve(blocked, rest) as api:
        expect(api, "GET", ITEM, 500, b'{"error":"database"}')
    with serve(root, rest) as api, serve(root, proxy, api) as port:
        expect(port, "GET", ITEM, 404, b'{"error":"missing"}')
        created = expect(port, "POST", COLLECTION, 201, b'{"id":42}', b"42")
        if created.get("Location") != ITEM or created.get("Content-Type") != "application/json":
            raise AssertionError(created)
        expect(api, "GET", ITEM, 200, b'{"id":42}')
        expect(port, "POST", COLLECTION, 409, b'{"error":"reserved"}', b"42")
        with closing(sqlite3.connect(root / "reservations.sqlite3")) as db:
            if db.execute("SELECT id FROM item").fetchall() != [(42,)]:
                raise AssertionError("SQLite row did not persist")
            db.execute("BEGIN IMMEDIATE")
            expect(port, "DELETE", ITEM, 503, b'{"error":"busy"}')
            db.rollback()
        expect(port, "GET", ITEM, 200, b'{"id":42}')
        for invalid in (b"0", b"042", b"2147483648", b"1.5", b"\xff"):
            expect(port, "POST", COLLECTION, 400, b'{"error":"id"}', invalid)
        expect(port, "GET", COLLECTION + "/bad-id", 400)
        expect(port, "POST", COLLECTION, 413, data=b"7" * 65)
        expect(port, "GET", "/other", 404)
        if expect(port, "GET", COLLECTION, 405).get("Allow") != "POST":
            raise AssertionError("Allow header lost")
        expect(port, "PUT", ITEM, 405)
    # A new service process must see the same data.
    with serve(root, rest) as api, serve(root, proxy, api) as port:
        expect(port, "GET", ITEM, 200, b'{"id":42}')
        expect(port, "DELETE", ITEM, 204, b"")
        expect(port, "DELETE", ITEM, 404, b'{"error":"missing"}')
        expect(port, "GET", ITEM, 404, b'{"error":"missing"}')
    print("PASSED reservations: persistence, contention, CRUD and HTTP errors", flush=True)


def accept_request(listener):
    connection, _ = listener.accept()
    connection.settimeout(6)
    try:
        with connection.makefile("rb") as stream:
            if stream.readline() != b"GET /reservations/42 HTTP/1.1\r\n":
                raise AssertionError("unexpected upstream request")
            fields = http.client.parse_headers(stream)
            if (fields.get("Host") != f"{HOST}:{listener.getsockname()[1]}"
                    or fields.get("Connection", "").lower() != "close" or "X-Local" in fields):
                raise AssertionError(fields)
    except BaseException:
        connection.close()
        raise
    return connection


def gateway(root, proxy):
    for args in ([], ["0"], ["65536"], ["abc"]):
        result = subprocess.run([proxy, *args], cwd=root, timeout=5)
        if result.returncode != 2:
            raise AssertionError(f"unexpected exit {result.returncode} for proxy {args}")
    with socket.socket() as listener, ThreadPoolExecutor(max_workers=2) as pool:
        listener.bind((HOST, 0))
        listener.settimeout(6)
        with serve(root, proxy, listener.getsockname()[1]) as port:
            # The socket is bound, but has no listener yet.
            expect(port, "GET", ITEM, 502, b"bad gateway")
            listener.listen()
            truncated = pool.submit(expect, port, "GET", ITEM, 502, b"bad gateway")
            with accept_request(listener) as peer:
                peer.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 7\r\n\r\noops")
            truncated.result()
            oversized = pool.submit(expect, port, "GET", ITEM, 502, b"bad gateway")
            with accept_request(listener) as peer:
                peer.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 65537\r\n\r\n" + b"x" * 65537)
            oversized.result()
            stalled = pool.submit(expect, port, "GET", ITEM, 504, b"gateway timeout")
            with accept_request(listener) as idle:
                fast = pool.submit(expect, port, "GET", ITEM, 200, b"ok",
                                   headers={"Host": "local", "X-Local": "one"})
                with accept_request(listener) as peer:
                    peer.sendall(b"HTTP/1.1 200 OK\r\nConnection: Location, close\r\n"
                                 b"Location: /private\r\nContent-Length: 2\r\n\r\nok")
                if "Location" in fast.result() or stalled.done():
                    raise AssertionError("hop-by-hop header leaked or concurrent request blocked")
                stalled.result()
                if idle.recv(1):
                    raise AssertionError("upstream socket was not closed after timeout")
    print("PASSED proxy: connection failure, truncation, concurrency, headers and timeout", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--opt", choices=("0", "2"), default="2")
    parser.add_argument("--out", type=Path, help="keep the builds under this new directory")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="woozy-reservations-") as tmp:
        root = Path(tmp)
        out = args.out.resolve() if args.out else root / "build"
        out.mkdir(parents=True)
        build(args.cli.resolve(), args.opt, root, out)
        rest = out / "rest" / "program"
        proxy = out / "proxy" / "program"
        reservations(root, rest, proxy)
        gateway(root, proxy)


if __name__ == "__main__":
    main()
