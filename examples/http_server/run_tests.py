"""Build the HTTP example in source packages and check startup and file serving."""

import argparse
import http.client
from pathlib import Path
import select
import subprocess
import tempfile

PROJECT = Path(__file__).resolve().with_name("lang.toml")


def check_files(program, root):
    data = bytes(range(256)) * 257
    asset = root / "sample.bin"
    asset.write_bytes(data)
    link = root / "link"
    link.symlink_to(asset)
    host = "127.0.0.1"
    for files in ([asset, asset], [link], [root]):
        failed = subprocess.run([program, host, "0", *files], cwd=root, capture_output=True, timeout=10)
        assert failed.returncode > 0 and b"LISTENING" not in failed.stdout, failed

    with subprocess.Popen([program, host, "0", asset], cwd=root, stdout=subprocess.PIPE) as server:
        try:
            assert select.select([server.stdout], [], [], 10)[0], "startup timeout"
            greeting = server.stdout.readline().split()
            assert greeting[:2] == [b"LISTENING", host.encode()], greeting
            asset.unlink()
            connection = http.client.HTTPConnection(host, int(greeting[2]), timeout=10)
            try:
                for method, route, status, body in [
                    ("GET", "/files/sample.bin", 200, data),
                    ("GET", "/files/missing", 404, b"not found\n"),
                    ("POST", "/files/sample.bin", 404, b"not found\n"),
                    ("GET", "/health", 200, b"ok"),
                ]:
                    connection.request(method, route)
                    response = connection.getresponse()
                    assert response.status == status and response.read() == body, (method, route)
            finally:
                connection.close()
        finally:
            server.terminate()
            try:
                server.wait(5)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", required=True, type=Path)
    parser.add_argument("--opt", type=int, choices=(0, 2), default=0)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="woozy-http-example-") as tmp:
        root = Path(tmp)
        out = root / "build"
        subprocess.run([args.cli.resolve(), "build", "--project", PROJECT, "--opt", str(args.opt),
                        "--out-dir", out, "--source-make", "--jobs", "3"], check=True, timeout=1800)
        check_files(out / "program", root)
