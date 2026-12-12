import argparse
import json
import os
from pathlib import Path
import select
import subprocess
import tempfile
import time


SOURCE = b'package app;\nfunc main() i32 {\n return 0;\n}\n'
COMMENT = '// keep this comment 😀'.encode()
RAW_LITERAL = '`first line\n  中文 😀\nlast line`'.encode()
UNFORMATTED = SOURCE.replace(
    b' return 0;', b' ' + COMMENT + b'\n let value = ' + RAW_LITERAL + b';\n return 0;'
)
PREFIX = '    let label = "😀"; '
INVALID = SOURCE.decode().replace(' return 0;', PREFIX + '@\n    return 0;')
TIMEOUT = 10


def run(cli, *args, source=None, expected=0):
    result = subprocess.run(
        [cli, *args], input=source, capture_output=True, timeout=TIMEOUT
    )
    assert result.returncode == expected, (args, result)
    return result


def check_cli(cli, path):
    path.write_bytes(UNFORMATTED)
    assert json.loads(run(cli, 'check', '--syntax-only', '--format', 'json', path).stdout)[
        'status'
    ] == 'ok'
    formatted = run(cli, 'fmt', path).stdout
    assert formatted != UNFORMATTED
    assert b'\n    return 0;\n' in formatted, formatted
    assert COMMENT in formatted and RAW_LITERAL in formatted, formatted
    assert run(cli, 'fmt', '-', source=UNFORMATTED).stdout == formatted
    assert run(cli, 'fmt', '-', source=formatted).stdout == formatted
    windows_source = b'\xef\xbb\xbf' + UNFORMATTED.replace(b'\n', b'\r\n')
    windows_formatted = b'\xef\xbb\xbf' + formatted.replace(b'\n', b'\r\n')
    assert run(cli, 'fmt', '-', source=windows_source).stdout == windows_formatted
    assert run(cli, 'fmt', '--check', '-', source=windows_formatted).stdout == b''

    mixed_source = b'\r\n/*a\nb*/' + UNFORMATTED
    mixed_formatted = run(cli, 'fmt', '-', source=mixed_source).stdout
    assert b'/*a\nb*/' in mixed_formatted
    assert run(cli, 'fmt', '--check', '-', source=mixed_formatted).stdout == b''
    assert run(cli, 'fmt', '--check', path, expected=1).stdout == b''
    assert path.read_bytes() == UNFORMATTED

    path.write_bytes(formatted)
    assert run(cli, 'fmt', '--check', path).stdout == b''
    assert path.read_bytes() == formatted

    path.write_text(INVALID, encoding='utf-8')
    failure = run(cli, 'fmt', path, expected=1)
    assert failure.stderr and not failure.stdout
    assert path.read_text(encoding='utf-8') == INVALID
    diagnostics = json.loads(run(
        cli, 'check', '--syntax-only', '--format', 'json', path, expected=1
    ).stdout)
    assert diagnostics['status'] == 'error' and diagnostics['diagnostics']
    return formatted.decode()


class Lsp:
    def __init__(self, process):
        self.process = process
        self.pending = bytearray()
        self.next_id = 0

    def send(self, method, params=None, request_id=None):
        packet = {'jsonrpc': '2.0', 'method': method}
        if params is not None:
            packet['params'] = params
        if request_id is not None:
            packet['id'] = request_id
        self.write(packet)

    def write(self, packet):
        body = json.dumps(packet, ensure_ascii=False).encode()
        self.process.stdin.write(f'Content-Length: {len(body)}\r\n\r\n'.encode() + body)
        self.process.stdin.flush()

    def receive(self):
        deadline = time.monotonic() + TIMEOUT
        pipe = self.process.stdout.fileno()

        def fill():
            remaining = deadline - time.monotonic()
            assert remaining > 0 and select.select([pipe], [], [], remaining)[0], 'LSP timed out'
            data = os.read(pipe, 8192)
            assert data, 'LSP terminated before sending its response'
            self.pending.extend(data)

        while b'\r\n\r\n' not in self.pending:
            fill()
        header, _, _ = self.pending.partition(b'\r\n\r\n')
        fields = dict(line.lower().split(b':', 1) for line in bytes(header).split(b'\r\n'))
        offset = len(header) + 4
        end = offset + int(fields[b'content-length'])
        while len(self.pending) < end:
            fill()
        packet = json.loads(self.pending[offset:end])
        del self.pending[:end]
        assert packet['jsonrpc'] == '2.0', packet
        return packet

    def request(self, method, params=None):
        self.next_id += 1
        self.send(method, params, self.next_id)
        packet = self.receive()
        assert packet.get('id') == self.next_id and 'error' not in packet, packet
        return packet['result']

    def diagnostics(self, uri, version=None):
        packet = self.receive()
        assert packet.get('method') == 'textDocument/publishDiagnostics', packet
        params = packet['params']
        assert params['uri'] == uri, packet
        if version is not None:
            assert params['version'] == version, packet
        return params['diagnostics']


def check_hierarchy_projects(client, root):
    # Both projects use the same logical module names, but distinct files.
    # Only main.wz is open. Follow a returned item into B's unopened dependency.
    for name in ("first", "second"):
        project = root / name
        (project / "src/lib").mkdir(parents=True)
        (project / "lang.toml").write_text(
            f'schema_version = 1\n[package]\nname = "{name}"\n'
            'source_root = "src"\nentry = "app"\n'
            '[build]\nbackend = "native"\nword_bits = 64\n'
        )
        dep = project / "src/lib/lib.wz"
        dep.write_text("package lib;\nfunc leaf() {}\npub func work() { leaf(); }\n")
        main = project / "src/main.wz"
        main.write_text('package app;\nimport "app/lib" as lib;\nfunc main() { lib.work(); }\n')
        client.send("textDocument/didOpen", {"textDocument": {
            "uri": main.as_uri(), "languageId": "woozy", "version": 1,
            "text": main.read_text(),
        }})
        assert client.diagnostics(main.as_uri(), 1) == []

    items = client.request("textDocument/prepareCallHierarchy", {
        "textDocument": {"uri": main.as_uri()},
        "position": {"line": 2, "character": 6},
    })
    assert len(items) == 1 and items[0]["name"] == "main", items
    calls = client.request("callHierarchy/outgoingCalls", {"item": items[0]})
    assert len(calls) == 1 and calls[0]["to"]["uri"] == dep.as_uri(), calls
    work = calls[0]["to"]
    outgoing = client.request("callHierarchy/outgoingCalls", {"item": work})
    assert [(c["to"]["name"], c["to"]["uri"]) for c in outgoing] == [
        ("leaf", dep.as_uri())], outgoing
    incoming = client.request("callHierarchy/incomingCalls", {"item": work})
    assert [(c["from"]["name"], c["from"]["uri"]) for c in incoming] == [
        ("main", main.as_uri())], incoming

    # Reuse the dependency item immediately after editing B. The reply must
    # come from the new analysis, even if a worker already took the job.
    client.send("textDocument/didChange", {
        "textDocument": {"uri": main.as_uri(), "version": 2},
        "contentChanges": [{"text": main.read_text().replace(
            "func main() { lib.work(); }",
            "func caller() { lib.work(); }\nfunc main() { caller(); }")}],
    })
    client.next_id += 1
    client.send("callHierarchy/incomingCalls", {"item": work}, client.next_id)
    assert client.diagnostics(main.as_uri(), 2) == []
    reply = client.receive()
    assert reply.get("id") == client.next_id, reply
    assert [(c["from"]["name"], c["from"]["uri"]) for c in reply["result"]] == [
        ("caller", main.as_uri())], reply

    # Reload an unopened dependency, keeping the unsaved caller in memory.
    # A duplicate source event must suffice without touching the manifest.
    dep.write_text("\n\n\n" + dep.read_text())
    client.send("workspace/didChangeWatchedFiles", {"changes": [
        {"uri": dep.as_uri(), "type": 2} for _ in range(2)
    ]})
    assert client.diagnostics(main.as_uri(), 2) == []
    definition = client.request("textDocument/definition", {
        "textDocument": {"uri": main.as_uri()},
        "position": {"line": 2, "character": 21},
    })
    assert definition["uri"] == dep.as_uri(), definition
    assert definition["range"]["start"]["line"] == 5, definition
    incoming = client.request("callHierarchy/incomingCalls", {"item": {**work, **definition,
        "selectionRange": definition["range"]}})
    assert [c["from"]["name"] for c in incoming] == ["caller"], incoming


def check_manifest_watches(client, root):
    app = root / "consumer"
    dep = root / "dependency"
    main = app / "src/main.wz"
    direct = dep / "sub/work.wz"
    redirected = dep / "src/sub/work.wz"
    for source in (main, direct, redirected):
        source.parent.mkdir(parents=True)
    manifest = ('schema_version = 1\n[package]\nname = "dependency"\n'
                'source_root = "src"\nentry = "app"\n'
                '[build]\nbackend = "native"\nword_bits = 64\n')
    config = manifest.replace('"dependency"', '"consumer"') + (
        '[dependencies.dep]\nkind = "source"\npath = "../dependency"\n')
    project = app / "lang.toml"
    dependency = dep / "lang.toml"
    project.write_text(config)
    direct.write_text("package sub;\npub func work() {}\n")
    redirected.write_text(direct.read_text())
    main.write_text('package app;\nimport "dep/sub" as sub;\nfunc main() { sub.work(); }\n')
    uri = main.as_uri()

    def notify(file, kind):
        client.send("workspace/didChangeWatchedFiles", {
            "changes": [{"uri": file.as_uri(), "type": kind}]})

    def expect_target(path):
        assert client.diagnostics(uri, 1) == []
        result = client.request("textDocument/definition", {
            "textDocument": {"uri": uri},
            "position": {"line": 2, "character": 19},
        })
        assert result["uri"] == path.as_uri(), result

    # The original dependency has no manifest or source in its top directory.
    # Adding a manifest changes the directory used by the same logical import.
    client.send("textDocument/didOpen", {"textDocument": {
        "uri": uri, "languageId": "woozy", "version": 1, "text": main.read_text()}})
    expect_target(direct)
    dependency.write_text(manifest)
    notify(dependency, 1)
    expect_target(redirected)
    dependency.unlink()
    notify(dependency, 3)
    expect_target(direct)

    # On manifest removal the unsaved source is syntax-valid in standalone
    # mode. Clear the previous unresolved-name diagnostic at the same version.
    client.send("textDocument/didChange", {
        "textDocument": {"uri": uri, "version": 2},
        "contentChanges": [{"text": "package app;\nfunc main() { missing(); }\n"}],
    })
    assert client.diagnostics(uri, 2)
    notify(main, 2)  # an open document is still backed by the editor buffer
    project.unlink()
    notify(project, 3)
    assert client.diagnostics(uri, 2) == []
    project.write_text(config)
    notify(project, 1)
    assert client.diagnostics(uri, 2)
    client.send("textDocument/didClose", {"textDocument": {"uri": uri}})
    assert client.diagnostics(uri) == []


def check_watch_opt_out(cli, enabled):
    with subprocess.Popen([cli, "lsp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        try:
            client = Lsp(process)
            client.request("initialize", {"capabilities": {"workspace": {
                "didChangeWatchedFiles": {"dynamicRegistration": enabled}}}})
            client.send("initialized", {})
            if enabled:
                request = client.receive()
                assert request["method"] == "client/registerCapability", request
                client.write({"jsonrpc": "2.0", "id": request["id"],
                              "error": {"code": -32601, "message": "declined"}})
            # No registration when disabled, and no error response to a refusal.
            assert client.request("shutdown") is None
            client.send("exit")
            assert process.wait(timeout=TIMEOUT) == 0
        finally:
            if process.poll() is None:
                process.kill()


def check_lsp(cli, path, formatted):
    path.write_bytes(UNFORMATTED)
    uri = path.as_uri()
    document = {'uri': uri}
    format_params = {
        'textDocument': document,
        'options': {'tabSize': 4, 'insertSpaces': True},
    }
    with subprocess.Popen([cli, 'lsp'], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        try:
            client = Lsp(process)
            capabilities = client.request('initialize', {
                'processId': None,
                'rootUri': path.parent.as_uri(),
                'capabilities': {
                    'general': {'positionEncodings': ['utf-16']},
                    'workspace': {'didChangeWatchedFiles': {'dynamicRegistration': True}},
                },
            })['capabilities']
            assert capabilities['positionEncoding'] == 'utf-16', capabilities
            sync = capabilities['textDocumentSync']
            change_kind = sync['change'] if isinstance(sync, dict) else sync
            assert change_kind in (1, 2), capabilities
            assert capabilities['documentFormattingProvider'] is True, capabilities
            client.send('initialized', {})
            if capabilities.get('callHierarchyProvider'):
                registration = client.receive()
                assert registration.get('method') == 'client/registerCapability', registration
                item, = registration['params']['registrations']
                assert item['method'] == 'workspace/didChangeWatchedFiles', item
                assert {w['globPattern'] for w in item['registerOptions']['watchers']} == {
                    '**/*.wz', '**/lang.toml', '**/lang.lock'}
                client.write({'jsonrpc': '2.0', 'id': registration['id'], 'result': None})

            client.send('textDocument/didOpen', {
                'textDocument': {**document, 'languageId': 'woozy', 'version': 1, 'text': INVALID},
            })
            errors = client.diagnostics(uri, 1)
            character = len(PREFIX.encode('utf-16-le')) // 2
            expected_range = {
                'start': {'line': 2, 'character': character},
                'end': {'line': 2, 'character': character + 1},
            }
            assert any(d['range'] == expected_range and d['severity'] == 1 for d in errors), errors
            assert client.request('textDocument/formatting', format_params) == []

            def change(version, source):
                client.send('textDocument/didChange', {
                    'textDocument': {**document, 'version': version},
                    'contentChanges': [{'text': source}],
                })

            change(2, UNFORMATTED.decode())
            assert client.diagnostics(uri, 2) == []
            change(1, INVALID)
            assert client.request('textDocument/formatting', format_params) == [{
                'range': {
                    'start': {'line': 0, 'character': 0},
                    'end': {'line': UNFORMATTED.count(b'\n'), 'character': 0},
                },
                'newText': formatted,
            }]
            change(3, formatted)
            assert client.diagnostics(uri, 3) == []
            assert client.request('textDocument/formatting', format_params) == []

            # Both sync modes accept full-buffer replacements.
            large_source = ('// ' + 'a' * 120 + '😀\n') * 1024
            change(4, large_source + formatted)
            assert client.diagnostics(uri, 4) == []
            change(5, '@' * 32768)
            many_errors = client.diagnostics(uri, 5)
            assert many_errors[0]['code'] == 'E_LEX_INVALID_TOKEN'
            assert many_errors[-1]['range']['end'] == {'line': 0, 'character': 32768}
            if change_kind == 2:
                client.send('textDocument/didChange', {
                    'textDocument': {**document, 'version': 6},
                    'contentChanges': [{
                        'range': {'start': {'line': 0, 'character': 0},
                                  'end': {'line': 0, 'character': 32768}},
                        'text': SOURCE.decode(),
                    }],
                })
                assert client.diagnostics(uri, 6) == []
            client.send('textDocument/didClose', {'textDocument': document})
            assert client.diagnostics(uri) == []
            assert path.read_bytes() == UNFORMATTED
            if capabilities.get('callHierarchyProvider'):
                check_manifest_watches(client, path.parent)
                check_hierarchy_projects(client, path.parent)
            assert client.request('shutdown') is None
            client.send('exit')
            assert process.wait(timeout=TIMEOUT) == 0
            if capabilities.get('callHierarchyProvider'):
                check_watch_opt_out(cli, False)
                check_watch_opt_out(cli, True)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=TIMEOUT)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--cli', required=True, type=Path)
    cli = parser.parse_args().cli.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix='woozy-editor-') as directory:
        path = Path(directory) / '测试 file.wz'
        formatted = check_cli(cli, path)
        check_lsp(cli, path, formatted)
    print('Woozy editor CLI checks passed')


if __name__ == '__main__':
    main()
