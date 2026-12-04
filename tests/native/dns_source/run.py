#!/usr/bin/env python3
"""Exercise the source DNS entry point against local UDP and TCP sockets."""
import argparse
import ipaddress
import json
from pathlib import Path
import socket
import struct
import subprocess
import threading
import time


def checked(*command):
    result = subprocess.run(command, capture_output=True, text=True, timeout=120)
    if result.returncode:
        raise RuntimeError((command, result.returncode, result.stdout, result.stderr))
    return result


def dns_name(name):
    return b"".join(bytes([len(label)]) + label
                    for label in name.encode().split(b".")) + b"\0"


def request(data):
    assert len(data) >= 17
    identifier, flags, qd, answers, authority, additional = struct.unpack(">6H", data[:12])
    assert (flags, qd, answers, authority, additional) == (0x0100, 1, 0, 0, 0)
    offset = 12
    labels = []
    while data[offset]:
        count = data[offset]
        labels.append(data[offset + 1:offset + 1 + count].decode())
        offset += count + 1
    kind, qclass = struct.unpack(">HH", data[offset + 1:])
    assert qclass == 1 and kind in (1, 28)
    return identifier, ".".join(labels), kind, data[12:]


def rr(kind, body, owner=b"\xc0\x0c"):
    return owner + struct.pack(">HHIH", kind, 1, 300, len(body)) + body


def address(kind, value):
    return rr(kind, ipaddress.ip_address(value).packed)


class Server:
    def __enter__(self):
        self.tcp = socket.socket()
        self.tcp.bind(("127.0.0.1", 0))
        self.port = self.tcp.getsockname()[1]
        self.tcp.listen()
        self.udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.udp.bind(("127.0.0.1", self.port))
        self.closed = threading.Event()
        self.requests = []
        self.errors = []
        self.workers = []
        for sock, run in ((self.udp, self.serve_udp), (self.tcp, self.serve_tcp)):
            sock.settimeout(0.1)
            th = threading.Thread(target=self.guarded, args=(run,), daemon=True)
            th.start()
            self.workers.append(th)
        return self

    def __exit__(self, *_):
        self.closed.set()
        for thread in self.workers:
            thread.join(timeout=2)
        self.udp.close()
        self.tcp.close()
        if self.errors:
            raise self.errors[0]

    def guarded(self, run):
        try:
            run()
        except Exception as issue:
            self.errors.append(issue)

    def reply(self, data, transport):
        identifier, name, kind, question = request(data)
        self.requests.append((name, kind, transport, identifier, question.hex()))
        flags = 0x8180
        records = []
        if name == "timeout.test":
            return None
        if name in ("tcp.test", "bad.trunc.test", "budget.test") and transport == "udp":
            flags |= 0x0200
            if name == "bad.trunc.test":
                identifier ^= 1
            if name == "budget.test":
                time.sleep(0.16)
        elif name == "budget.test":
            time.sleep(0.16)
            return None
        elif name in ("chain.test", "cycle.test"):
            records = [rr(5, dns_name("target.test" if name == "chain.test" else "again.test"))]
        elif name == "again.test":
            records = [rr(5, dns_name("cycle.test"))]
        elif name == "search.test.absent" or (name == "errors.test" and kind == 1):
            flags |= 3
        elif name in ("errors.test", "failfam.test"):
            flags |= 2 if kind == 1 else 5
        elif name == "failover.test" and sum(x[0] == name for x in self.requests) == 1:
            flags |= 5
        elif name == "bad-family.test" and kind == 1:
            records = [address(1, "192.0.2.8"), rr(1, b"short")]
        elif kind == 1:
            records = [address(1, "192.0.2.4"), address(1, "192.0.2.4"),
                       address(1, "198.51.100.6")]
        else:
            records = [address(28, "2001:db8::7"), address(28, "2001:db8::4")]
        return struct.pack(">6H", identifier, flags, 1, len(records), 0, 0) + question + b"".join(records)

    def serve_udp(self):
        while not self.closed.is_set():
            try:
                data, client = self.udp.recvfrom(512)
            except TimeoutError:
                continue
            response = self.reply(data, "udp")
            if response is not None:
                self.udp.sendto(response, client)

    def serve_tcp(self):
        while not self.closed.is_set():
            try:
                connection, _ = self.tcp.accept()
            except TimeoutError:
                continue
            with connection, connection.makefile("rb") as stream:
                connection.settimeout(2)
                count, = struct.unpack(">H", stream.read(2))
                response = self.reply(stream.read(count), "tcp")
                if response is not None:
                    frame = struct.pack(">H", len(response)) + response
                    for part in (frame[:1], frame[1:4], frame[4:]):
                        connection.sendall(part)
                        time.sleep(0.003)


def exercise(binary):
    a = "192.0.2.4\n198.51.100.6\n"
    aaaa = "2001:db8::7\n2001:db8::4\n"
    cases = [
        ("localhost", 2, "127.0.0.1\n", []),
        ("numeric.invalid", 999, "error 97\n", []),
        ("both.test", 0, a + aaaa, [("both.test", 1, "udp"), ("both.test", 28, "udp")]),
        ("bad-family.test", 0, aaaa, [("bad-family.test", 1, "udp"), ("bad-family.test", 28, "udp")]),
        ("tcp.test", 2, a, [("tcp.test", 1, "udp"), ("tcp.test", 1, "tcp")]),
        ("bad.trunc.test", 2, "error 22\n", [("bad.trunc.test", 1, "udp")]),
        ("chain.test", 2, a, [("chain.test", 1, "udp"), ("target.test", 1, "udp")]),
        ("cycle.test", 2, "error 22\n", [("cycle.test", 1, "udp"), ("again.test", 1, "udp")]),
        ("errors.test", 0, "error 13\n", [("errors.test", 1, "udp"), ("errors.test", 28, "udp")]),
        ("failfam.test", 0, "error 5\n", [("failfam.test", 1, "udp"), ("failfam.test", 28, "udp")]),
        ("search.test", 2, a, [("search.test.absent", 1, "udp")] * 2 + [("search.test.found", 1, "udp")]),
        ("failover.test", 2, a, [("failover.test", 1, "udp")] * 2),
        ("timeout.test", 2, "error 110\n", [("timeout.test", 1, "udp")]),
        ("budget.test", 2, "error 110\n", [("budget.test", 1, "udp"), ("budget.test", 1, "tcp")]),
    ]
    for name, family, expected, queries in cases:
        with Server() as fixture:
            run = checked(binary, name, str(fixture.port), str(family))
            assert run.stdout == expected and not run.stderr, (name, run)
            seen = [row[:3] for row in fixture.requests]
            assert seen == queries, (name, seen, queries)
            if name in ("tcp.test", "budget.test"):
                assert fixture.requests[0][3:] == fixture.requests[1][3:], fixture.requests
    return len(cases)


def exercise_resolver_files(binary, observed):
    queries = {
        "search.test": ["search.test.absent"] * 2 + ["search.test.found"] * 2 + ["search.test"] * 2,
        "search.test.": ["search.test"] * 2,
    }
    cases = {
        "local.test": ("192.0.2.42\n", "pl11"),
        "missing.test": ("error 2\n", "pe10"),
        "open-error.test": ("error 13\n", "pe10"),
        "read-error.test": ("error 5\n", "pe11"),
        "close-error.test": ("error 5\n", "pe11"),
        "memory.test": ("error 12\n", "pe11"),
    }
    for name in ("empty.test", "limit.test", "empty-memory.test"):
        cases[name] = ("error 22\n", "pe11")
    for name in queries:
        cases[name] = ("error 2\n", "pl11" if observed else "pr11")
    if not observed:
        cases["query-memory.test"] = ("error 12\n", "pr11")
    for name, (expected, state) in cases.items():
        run = checked(binary, name, "443", "2")
        assert run.stdout == expected, (name, observed, run)
        assert run.stderr.splitlines() == [state] + queries.get(name, []), (name, observed, run)
    return len(cases)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--clang", type=Path, required=True)
    parser.add_argument("--lld", type=Path, required=True)
    parser.add_argument("--runtime", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    test = Path(__file__).resolve().parent
    args.out.mkdir(parents=True, exist_ok=True)
    plan_obj = args.out / "plan.o"
    checked(args.clang, "-std=c++20", "-ffreestanding", "-fno-stack-protector",
            "-fno-rtti", "-fno-exceptions", "-I" + str(test.parents[2] / "runtime/native"),
            "-c", test / "plan.cpp", "-o", plan_obj)
    file_variants = []
    build_flags = ["-std=c++20", "-ffreestanding", "-fno-stack-protector",
                   "-fno-rtti", "-fno-exceptions", "-I" + str(test.parents[2] / "runtime/native")]
    for observed in (False, True):
        label = "observer" if observed else "plain"
        fixture_obj = args.out / f"resolver-{label}.o"
        definitions = ["-DSTRONG_OBSERVER"] if observed else []
        checked(args.clang, *build_flags, *definitions, "-c", test / "resolv_files.cpp", "-o", fixture_obj)
        file_variants.append((observed, label, fixture_obj))
    resolver_wraps = [
        "-Wl,--wrap=lang_net_prepare_resolver_v2", "-Wl,--wrap=lang_os_open_v1",
        "-Wl,--wrap=lang_os_read_v1", "-Wl,--wrap=lang_os_close_v1",
        "-Wl,--wrap=lang_vec_try_empty_bytes_v1", "-Wl,--wrap=lang_free_v1",
        "-Wl,--wrap=lang_net_dns_transfer_v1",
    ]
    for opt in (0, 2):
        out = args.out / f"O{opt}"
        compiler = checked(args.cli, "build", "--project", test / "fixture/lang.toml",
                           "--backend", "native", "--opt", str(opt), "--out-dir", out,
                           "--format", "json")
        (out / "build.json").write_text(compiler.stdout)
        assert json.loads(compiler.stdout)["status"] == "ok"
        # The normal link uses the actual system resolver and its localhost path.
        for host, family, expected in (
            ("localhost", 0, "127.0.0.1\n::1\n"),
            ("LOCALhost.", 2, "127.0.0.1\n"),
            ("LocalHost.", 10, "::1\n"),
            ("localhost", 999, "error 97\n"),
            ("localhost..", 0, "error 22\n"),
        ):
            result = checked(out / "program", host, "5353", str(family))
            assert result.stdout == expected and not result.stderr, (host, family, result)
        # This alternate link replaces only the OS-supplied nameserver plan.
        linked = out / "loopback"
        checked(args.clang, "-nostdlib", "-static", "--ld-path=" + str(args.lld),
                "-Wl,--wrap=lang_net_prepare_resolver_v2", out / "program.o", plan_obj,
                args.runtime, "-o", linked)
        print(f"Native O{opt}: {exercise(linked)} local DNS cases passed", flush=True)
        for observed, label, fixture_obj in file_variants:
            linked = out / f"resolver-{label}"
            checked(args.clang, "-nostdlib", "-static", "--ld-path=" + str(args.lld),
                    *resolver_wraps, out / "program.o", fixture_obj, args.runtime, "-o", linked)
            count = exercise_resolver_files(linked, observed)
            print(f"Native O{opt}, {label}: {count} resolver file cases passed", flush=True)


if __name__ == "__main__":
    main()
