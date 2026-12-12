"""GDB side of tools/woozy_coverage.py. Only run in a fresh batch debugger."""

import json
from pathlib import Path
import re

import gdb


def locations(request):
    # Function tests are generated projects. Their src/main.wz belongs to
    # the harness, while the actual project is a source dependency.
    names = {}
    for entry in gdb.execute_mi("-file-list-exec-source-files")["files"]:
        name = entry["file"]
        key = name
        if request["aliases"]:
            match = re.fullmatch(r"dependencies/[0-9]+/([^/]+)/(.+)", name)
            if not match or match.group(1) not in request["aliases"]:
                continue
            key = match.group(2)
        if key in request["sources"]:
            if key in names and names[key] != name:
                raise RuntimeError(f"ambiguous debug source: {key}")
            names[key] = name

    for key, name in names.items():
        path, length = request["sources"][key]
        for row in gdb.execute_mi("-symbol-list-lines", name)["lines"]:
            line, address = int(row["line"]), int(row["pc"], 16)
            if not line or not address:
                continue
            # The line table may contain duplicate PCs or end-of-sequence
            # rows. Only keep the active mapping at this exact address.
            actual = gdb.find_pc_line(address)
            if not actual.symtab or actual.symtab.filename != name or actual.line != line:
                continue
            if not 1 <= line <= length:
                raise RuntimeError(f"debug line outside source: {path}:{line}")
            yield address, (path, line)


def trace(request):
    if not hasattr(gdb, "execute_mi"):
        raise RuntimeError("GDB with Python and gdb.execute_mi is required")
    # Relocate the main executable first, including hosted PIE programs.
    gdb.execute("starti", to_string=True)
    pending = set()

    class Marker(gdb.Breakpoint):
        def stop(self):
            pending.add(self.key)
            return True

    probes = {}
    for address, key in dict(locations(request)).items():
        marker = Marker(f"*{address:#x}", internal=True)
        marker.key = key
        marker.silent = True
        probes.setdefault(key, []).append(marker)
    if not probes:
        raise RuntimeError("no matching debug lines; check -g, --source and --test")

    hits = set()
    while gdb.selected_inferior().pid:
        gdb.execute("continue", to_string=True)
        if not gdb.selected_inferior().pid:
            break
        if not pending:
            raise RuntimeError("program stopped before exit (signal or unexpected stop)")
        # Delete only after stop() returns. One line may have several
        # independent addresses, e.g. multiple copies of a defer.
        for key in pending:
            for marker in probes[key]:
                marker.delete()
            hits.add(key)
        pending.clear()

    status = gdb.parse_and_eval("$_exitcode")
    if status.type.code == gdb.TYPE_CODE_VOID or int(status) != 0:
        raise RuntimeError(f"program did not exit successfully (exit code {status})")
    return {"measured": sorted(probes), "hits": sorted(hits)}


def main():
    # The launcher provides a private request file via GDB's Python globals.
    filename = globals().get("coverage_config")
    if not isinstance(filename, str) or not filename:
        raise gdb.GdbError("missing coverage request; run tools/woozy_coverage.py")
    config = Path(filename)
    result = trace(json.loads(config.read_text()))
    config.with_suffix(".result").write_text(json.dumps(result))


main()
