#!/usr/bin/env python3
"""Run the Woozy HTTP example on an ephemeral loopback port and check it over time."""

import argparse
import hashlib
import http.client
import json
import os
from pathlib import Path
import select
import socket
import subprocess
import time


def counters(pid):
    proc = Path("/proc") / str(pid)
    stats = {}
    for line in (proc / "status").read_text().splitlines():
        key, _, value = line.partition(":")
        if key in ("VmRSS", "Threads"):
            stats["rss_kib" if key == "VmRSS" else "threads"] = int(value.split()[0])
    stats["fds"] = len(list((proc / "fd").iterdir()))
    return stats


def request(client, path, payload=None):
    start = time.monotonic_ns()
    client.request("GET" if payload is None else "POST", path, payload)
    response = client.getresponse()
    data = response.read()
    expected = b"ok" if payload is None else payload
    if response.status != 200 or data != expected:
        raise RuntimeError((path, response.status, len(data), len(expected)))
    return (time.monotonic_ns() - start) / 1e6


def exercise(server, port, args, record):
    host = "127.0.0.1"
    start = time.monotonic()
    baseline = counters(server.pid)
    end = start + args.seconds
    deadline = start + args.sample
    rounds = 0
    persistent = http.client.HTTPConnection(host, port, timeout=5)
    latencies = []
    day = 1
    try:
        while time.monotonic() < end:
            if server.poll() is not None:
                raise RuntimeError(f"server stopped: {server.returncode}")
            latencies.append(request(persistent, "/health"))
            payload = bytes(range(256)) * (1 + rounds % 16)
            latencies.append(request(persistent, "/echo", payload))
            short = http.client.HTTPConnection(host, port, timeout=5)
            try:
                latencies.append(request(short, "/health"))
            finally:
                short.close()
            # Exercise cleanup of an incomplete request without waiting for a reply.
            with socket.create_connection((host, port), timeout=5) as abandoned:
                abandoned.sendall(b"POST /echo HTTP/1.1\r\nHost: local\r\nContent-Length: 8\r\n\r\na")
            rounds += 1
            time.sleep(min(args.interval, max(0, end - time.monotonic())))
            now = time.monotonic()
            if now >= deadline or now >= end:
                current = counters(server.pid)
                latencies.sort()
                record("sample", elapsed_s=round(now - start, 3), rounds=rounds,
                       requests=rounds * 3, p99_ms=round(latencies[int(.99 * len(latencies))], 3),
                       max_ms=round(latencies[-1], 3), **current)
                if current["fds"] > baseline["fds"] + args.fd_growth:
                    raise RuntimeError("file descriptor budget exceeded")
                if current["rss_kib"] > baseline["rss_kib"] + args.rss_growth_mib * 1024:
                    raise RuntimeError("resident memory budget exceeded")
                if now - start >= day * 86400:
                    record("checkpoint", hours=24 * day, requests=rounds * 3)
                    day += 1
                deadline = now + args.sample
                latencies.clear()
    finally:
        persistent.close()
    if server.poll() is not None or not rounds:
        raise RuntimeError("server exited early or no requests completed")
    return rounds


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("program", type=Path)
    parser.add_argument("--seconds", type=int, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--interval", type=float, default=1)
    parser.add_argument("--sample", type=int, default=60)
    parser.add_argument("--rss-growth-mib", type=int, default=128)
    parser.add_argument("--fd-growth", type=int, default=16)
    args = parser.parse_args()
    if min(args.seconds, args.interval, args.sample) <= 0 or not Path("/proc/self/status").is_file():
        parser.error("Linux and positive duration, interval and sample period required")
    program = args.program.resolve(strict=True)
    with args.out.open("x", encoding="utf-8") as report:
        def record(event, **fields):
            print(json.dumps(dict(event=event, time=time.time(), **fields)), file=report, flush=True)

        with subprocess.Popen([program, "127.0.0.1", "0"], stdout=subprocess.PIPE) as server:
            try:
                if not select.select([server.stdout], [], [], 10)[0]:
                    raise RuntimeError("server did not start")
                greeting = server.stdout.readline().split()
                if greeting[:2] != [b"LISTENING", b"127.0.0.1"] or len(greeting) != 3:
                    raise RuntimeError(f"unexpected server greeting: {greeting!r}")
                record("start", pid=server.pid, monitor=os.getpid(), seconds=args.seconds,
                       sha256=hashlib.sha256(program.read_bytes()).hexdigest(),
                       rss_growth_mib=args.rss_growth_mib, fd_growth=args.fd_growth,
                       **counters(server.pid))
                rounds = exercise(server, int(greeting[2]), args, record)
                record("passed", requests=rounds * 3)
            except BaseException as exc:
                record("failed", error=str(exc))
                raise
            finally:
                server.terminate()
                try:
                    server.wait(5)
                except subprocess.TimeoutExpired:
                    server.kill()
                    server.wait()


if __name__ == "__main__":
    main()
