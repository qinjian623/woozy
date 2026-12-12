"""Build and run the hosted Linux SQLite and libpq examples in a private directory."""

import argparse
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import time


ROOT = Path(__file__).resolve().parent


def prepare_adapter(root, name, package, library):
    project = root / name
    project.mkdir()
    shutil.copytree(ROOT / name / "src", project / "src")
    for file in ("lang.toml", "bridge.c", "binding.json"):
        shutil.copyfile(ROOT / name / file, project / file)
    (project / "lib").mkdir()
    flags = subprocess.check_output(["pkg-config", "--cflags", package], text=True)
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    *shlex.split(flags), "-c", "bridge.c", "-o", "bridge.o"],
                   cwd=project, check=True, timeout=30)
    subprocess.run(["ar", "rcs", f"lib/lib{library}.a", "bridge.o"],
                   cwd=project, check=True, timeout=30)
    return project


def build(cli, root, name, package, library):
    project = prepare_adapter(root, name, package, library)
    programs = []
    for opt in ("0", "2"):
        output = project / f"o{opt}"
        subprocess.run([cli, "build", "--project", "lang.toml",
                        "--out-dir", output, "--opt", opt],
                       cwd=project, check=True, timeout=120)
        programs.append(output / "program")
    return programs


def verify(programs, root, env, expected, description):
    for program in programs:
        result = subprocess.run([program], cwd=root, env=env, timeout=10)
        if result.returncode != expected:
            raise RuntimeError(f"{program} exited {result.returncode}, expected {expected}")
        print(f"PASSED {description} {program.parent.name.upper()}", flush=True)


def server_bins(directory):
    if directory is None:
        if shutil.which("pg_config"):
            directory = Path(subprocess.check_output(
                ["pg_config", "--bindir"], text=True).strip())
        elif shutil.which("postgres"):
            directory = Path(shutil.which("postgres")).parent
    if directory and all(os.access(directory / tool, os.X_OK)
                         for tool in ("postgres", "initdb")):
        return directory.resolve()
    return None


def run_postgres(bins, programs, root, env):
    data = root / "cluster"
    subprocess.run([bins / "initdb", "-D", data, "--no-locale", "--no-sync",
                    "-U", "woozy_test", "-A", "trust"], check=True, cwd=root,
                   env=env, stdout=subprocess.DEVNULL, timeout=45)
    # No TCP listener. Only this user can enter the temporary directory.
    server = subprocess.Popen([bins / "postgres", "-D", data, "-k", root,
                               "-p", "5432", "-c", "listen_addresses=",
                               "-c", "log_min_messages=warning"],
                              cwd=root, env=env)
    try:
        for _ in range(200):
            if server.poll() is not None:
                raise RuntimeError("private postgres exited before accepting queries")
            try:
                lines = (data / "postmaster.pid").read_text().splitlines()
                if len(lines) >= 8 and lines[7].strip() == "ready":
                    break
            except FileNotFoundError:
                pass
            time.sleep(0.05)
        else:
            raise TimeoutError("private postgres did not start")
        verify(programs, root, env, 0, "PostgreSQL parameterized query")
    finally:
        server.terminate()
        try:
            server.wait(timeout=10)
        except subprocess.TimeoutExpired:
            server.kill()
            server.wait()
            raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--postgres-bin", type=Path)
    parser.add_argument("--require-postgres", action="store_true")
    args = parser.parse_args()
    cli = args.cli.resolve()
    env = {k: v for k, v in os.environ.items() if not k.startswith("PG")}
    with tempfile.TemporaryDirectory(prefix="woozy-db-", dir="/tmp") as tmp:
        root = Path(tmp)
        sqlite = build(cli, root, "sqlite", "sqlite3", "example_sqlite")
        verify(sqlite, root, env, 0, "SQLite write/query/rollback/close")
        required = args.require_postgres or args.postgres_bin is not None
        if subprocess.run(["pkg-config", "--exists", "libpq"]).returncode:
            if required:
                raise RuntimeError("libpq development files are required")
            print("SKIPPED PostgreSQL (missing libpq development files)")
            return
        pg = build(cli, root, "postgresql", "libpq", "example_pg")
        (root / ".empty.pgpass").touch(mode=0o600)
        verify(pg, root, env, 11, "libpq unavailable socket")
        bins = server_bins(args.postgres_bin)
        if not bins or os.geteuid() == 0:
            reason = "need postgres and initdb as a non-root user"
            if required:
                raise RuntimeError(reason)
            print(f"SKIPPED PostgreSQL query ({reason})")
            return
        run_postgres(bins, pg, root, env)


if __name__ == "__main__":
    main()
