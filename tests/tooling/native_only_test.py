"""Check that a compiler accepts Native projects and rejects removed targets."""

import argparse
from pathlib import Path
import subprocess
import tempfile


def check(compiler):
    with tempfile.TemporaryDirectory(prefix="woozy-native-only-") as temp:
        project = Path(temp)
        (project / "src").mkdir()
        (project / "src/main.wz").write_text(
            "package app;\nfunc main() i32 { return 0; }\n", encoding="utf-8"
        )
        manifest = project / "lang.toml"

        def write_manifest(backend, dependency=""):
            manifest.write_text(
                'schema_version = 1\n[package]\nname = "native_only"\n'
                'source_root = "src"\nentry = "app"\n'
                f'[build]\nbackend = "{backend}"\nword_bits = 64\n{dependency}',
                encoding="utf-8",
            )

        def run(command, *args):
            return subprocess.run(
                [compiler, command, "--project", manifest, *args],
                cwd=project, capture_output=True, text=True, timeout=30,
            )

        write_manifest("native")
        good = run("check", "--backend", "native")
        assert good.returncode == 0, good
        removed_binding = run("check", "--std-binding", project / "binding.json")
        assert removed_binding.returncode == 2, removed_binding
        assert "E_DRIVER_ARGUMENT" in removed_binding.stdout + removed_binding.stderr, removed_binding

        output = project / "result"
        removed_target = run("build", "--backend", "python", "--out-dir", output)
        assert removed_target.returncode == 2, removed_target
        assert "E_DRIVER_ARGUMENT" in removed_target.stdout + removed_target.stderr, removed_target
        assert not output.exists()

        write_manifest("python")
        for args in ((), ("--backend", "native")):
            bad = run("check", *args)
            assert bad.returncode != 0, bad
            assert "python backend" in (bad.stdout + bad.stderr).lower(), bad

        write_manifest(
            "native",
            '\n[dependencies.external]\nkind = "python"\n'
            'binding = "binding.json"\nhost_package = "external"\n',
        )
        bad_dependency = run("check")
        assert bad_dependency.returncode != 0, bad_dependency
        assert "python dependencies" in (bad_dependency.stdout + bad_dependency.stderr).lower(), bad_dependency


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    check(parser.parse_args().cli.resolve())
