#!/usr/bin/env python3
"""Run built-in Vec/string/Unit impls as Native programs.

The Native side inspects actual generated Vec allocations/frees and string
bytes through the existing private probes. The Python side imports the
generated program and uses the existing ownership observer. Rejected projects
must leave fresh output empty and preserve stale output bytes.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

sys.dont_write_bytecode = True

POSITIVE = ('vec-fixed', 'vec-generic', 'string', 'unit', 'cross-package')
VEC_CASES = ('vec-fixed', 'vec-generic')
VEC_EVENTS = {
    'vec-fixed': [1, 4, 5, 2, 9, 2, 9, 1],
    'vec-generic': [1, 4, 5, 2, 9, 2, 9, 1],
}
VEC_ALLOCATIONS = {'vec-fixed': 3, 'vec-generic': 3}
VEC_LOG = 14529291
UNIT_EVENTS = [3, 3, 4, 4, 8, 6, 5, 6]
UNIT_LOG = 33448656
STRING_EXPECTED = {
    'probe_echo': '值\0😀'.encode('utf-8'),
    'probe_choose_true': '真\0值'.encode('utf-8'),
    'probe_choose_false': '替\0换😀'.encode('utf-8'),
    'probe_generic': '通\0用😀'.encode('utf-8'),
    'probe_type': '类\0型'.encode('utf-8'),
    'probe_trait': '特\0征'.encode('utf-8'),
    'probe_trait_type': '显\0式'.encode('utf-8'),
    'probe_static': '静\0态'.encode('utf-8'),
}
REJECT = {
    'reject-ambiguous': {'E_TYPE_MISMATCH'},
    'reject-overlap': {'E_TYPE_MISMATCH'},
}
BEFORE = ('vec', 'string', 'unit')
FORBIDDEN = {'E_IR_INVALID', 'E_INTERNAL_ERROR'}


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(argv, timeout=180, library=None, cwd=None):
    argv = list(map(str, argv))
    env = dict(os.environ, PYTHONDONTWRITEBYTECODE='1', PYTHONNOUSERSITE='1')
    env.pop('PYTHONPATH', None)
    if library and library.is_dir():
        current = env.get('LD_LIBRARY_PATH')
        env['LD_LIBRARY_PATH'] = str(library) + (':' + current if current else '')
    completed = subprocess.run(argv, capture_output=True, text=True,
                               env=env, timeout=timeout, cwd=cwd)
    return dict(argv=argv, cwd=str(cwd or Path.cwd()),
                env={key: env.get(key) for key in
                     ('LD_LIBRARY_PATH', 'PYTHONDONTWRITEBYTECODE',
                      'PYTHONNOUSERSITE')},
                exit=completed.returncode, stdout=completed.stdout,
                stderr=completed.stderr)


def run_raw(argv, timeout=180, library=None, cwd=None):
    argv = list(map(str, argv))
    env = dict(os.environ, PYTHONDONTWRITEBYTECODE='1', PYTHONNOUSERSITE='1')
    env.pop('PYTHONPATH', None)
    if library and library.is_dir():
        current = env.get('LD_LIBRARY_PATH')
        env['LD_LIBRARY_PATH'] = str(library) + (':' + current if current else '')
    completed = subprocess.run(argv, capture_output=True, env=env,
                               timeout=timeout, cwd=cwd)
    return dict(argv=argv, exit=completed.returncode,
                stdout_hex=completed.stdout.hex(),
                stderr=completed.stderr.decode('utf-8', 'replace'))


def ok(row, what):
    assert row['exit'] == 0, (what, row)


def codes(row):
    try:
        return [item.get('code') for item in
                json.loads(row['stdout']).get('diagnostics', [])]
    except (json.JSONDecodeError, TypeError):
        return []


def assert_reject(build, expected, what):
    assert build['exit'] != 0, (what, build)
    assert json.loads(build['stdout'])['status'] == 'error', (what, build)
    found = codes(build)
    assert found and set(found) <= expected, (what, found, build)
    assert not (set(found) & FORBIDDEN), (what, found, build)


def source_hashes(project):
    return {str(path.relative_to(project)): digest(path)
            for path in sorted(project.rglob('*')) if path.is_file()}


def native_observations(text):
    seen, allocations, live = [], [], {}
    for line in text.splitlines():
        fields = line.split(':')
        if fields[0] == 'OBS':
            kind = int(fields[1])
            seen.append(('mark' if kind == 1 else 'probe',
                         int(fields[2]), int(fields[3])))
        elif fields[0] == 'VEC':
            event = int(fields[1])
            identity = fields[2]
            if event == 1:
                assert identity not in live, line
                token = len(allocations)
                allocations.append(token)
                live[identity] = token
            elif event == 5:
                assert identity in live, line
                seen.append(('free', live.pop(identity)))
            else:
                assert identity in live, line
    assert not live, ('still live', live)
    return seen, allocations


def assert_native_vec(case, seen, allocations):
    marks = [item[1] for item in seen if item[0] == 'mark']
    probes = [item[1] for item in seen if item[0] == 'probe']
    frees = [item[1] for item in seen if item[0] == 'free']
    assert marks == VEC_EVENTS[case], (case, marks, seen)
    assert probes == [0], (case, probes, seen)
    assert len(allocations) == VEC_ALLOCATIONS[case], (case, allocations, seen)
    assert sorted(frees) == sorted(allocations), (case, frees, allocations)
    assert len(set(frees)) == len(frees), (case, frees)
    assert seen[-1] == ('probe', 0, VEC_LOG), (case, seen[-1])


def assert_native_unit(seen, allocations):
    marks = [item[1] for item in seen if item[0] == 'mark']
    probes = [item[1] for item in seen if item[0] == 'probe']
    assert marks == UNIT_EVENTS, (marks, seen)
    assert probes == [0], (probes, seen)
    assert not allocations, allocations
    assert seen[-1] == ('probe', 0, UNIT_LOG), seen[-1]


def parse_string_observation(data, metadata):
    width = metadata['target_word_bits'] // 8
    offset, result = 0, {}
    for name in metadata['probes']:
        assert offset + 2 * width <= len(data), ('missing lengths', name)
        length = int.from_bytes(data[offset:offset + width], 'little')
        offset += width
        runes = int.from_bytes(data[offset:offset + width], 'little')
        offset += width
        assert offset + length <= len(data), ('missing string bytes', name)
        result[name] = data[offset:offset + length]
        assert runes == len(STRING_EXPECTED[name].decode('utf-8')), (name, runes)
        offset += length
    assert offset == len(data), ('extra observation bytes', offset, len(data))
    return result


def elf_checks(program):
    readelf = shutil.which('readelf')
    assert readelf, 'readelf is required for ELF checks'
    program_header = run([readelf, '-l', program])
    dynamic = run([readelf, '-d', program])
    ok(program_header, 'readelf program headers')
    ok(dynamic, 'readelf dynamic section')
    assert 'INTERP' not in program_header['stdout'], program_header
    assert 'NEEDED' not in dynamic['stdout'], dynamic
    return dict(program_headers=program_header, dynamic=dynamic)


def main():
    parser = argparse.ArgumentParser()
    for name in ('cli', 'probe', 'root', 'clang', 'runtime',
                 'out'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--string-probe', type=Path, required=True)
    parser.add_argument('--before', type=Path)
    args = parser.parse_args()
    for name in ('cli', 'probe', 'string_probe', 'root', 'clang',
                 'runtime', 'out'):
        setattr(args, name, getattr(args, name).resolve())
    if args.before:
        args.before = args.before.resolve()
    args.out.mkdir(parents=True, exist_ok=True)
    library = next((candidate for candidate in (
        args.cli.parent.parent / 'toolchains/libxml2-legacy-2.13.9/usr/lib',
        args.cli.parent.parent.parent / 'toolchains/libxml2-legacy-2.13.9/usr/lib',
    ) if candidate.is_dir()), None)
    if library is None:
        library = next((Path(entry) for entry in
                        os.environ.get('LD_LIBRARY_PATH', '').split(':')
                        if 'libxml2-legacy' in entry and Path(entry).is_dir()),
                       None)
    vec_observer = args.root / 'tests/native/vec_observer.cpp'
    report = dict(
        task='built-in Vec/string/Unit trait and inherent impl dispatch',
        operation_id='builtin-vec-string-unit-impl-4b99042-20261109',
        status='failed',
        tools={
            'cli': {'path': str(args.cli), 'sha256': digest(args.cli)},
            'ownership_probe': {'path': str(args.probe),
                                'sha256': digest(args.probe)},
            'string_probe': {'path': str(args.string_probe),
                             'sha256': digest(args.string_probe)},
            'clang': {'path': str(args.clang),
                      'version': run([args.clang, '--version'])},
        },
        sanitizer_scope='generated Native programs are not sanitizer-instrumented',
        runs=[],
    )
    cases = args.root / 'tests/generics/builtin-impl'
    try:
        for case in POSITIVE:
            project = cases / case
            manifest = project / 'lang.toml'
            hashes = source_hashes(project)
            row = dict(case=case, kind='check', backend='native',
                       source_sha256=hashes, status='failed')
            report['runs'].append(row)
            row['check'] = check = run(
                [args.cli, 'check', '--project', manifest,
                 '--backend', 'native', '--format', 'json'],
                library=library)
            ok(check, 'check ' + 'native')
            assert json.loads(check['stdout'])['status'] == 'ok', check
            row['status'] = 'passed'

            for opt in (0, 2):
                row = dict(case=case, kind='native', opt=opt,
                           source_sha256=hashes, status='failed')
                report['runs'].append(row)
                native = args.out / case / f'O{opt}'
                shutil.rmtree(native, ignore_errors=True)
                row['build'] = build = run(
                    [args.cli, 'build', '--project', manifest,
                     '--backend', 'native', '--opt', opt,
                     '--out-dir', native / 'cli', '--format', 'json'],
                    library=library)
                ok(build, 'native build')
                assert json.loads(build['stdout'])['status'] == 'ok', build
                row['execute'] = executed = run([native / 'cli/program'],
                                                library=library)
                ok(executed, 'native execute')
                assert not executed['stdout'] and not executed['stderr'], executed
                row['elf'] = elf_checks(native / 'cli/program')
                row['program_sha256'] = digest(native / 'cli/program')
                row['object_sha256'] = digest(native / 'cli/program.o')

                if case in VEC_CASES or case == 'unit':
                    row['probe'] = probed = run(
                        [args.probe, manifest, native / 'probe', opt],
                        library=library)
                    ok(probed, 'native ownership probe')
                    row['probe_result'] = json.loads(probed['stdout'])
                    observe = run(
                        [args.clang, f'-O{opt}', native / 'probe/observe.ll',
                         args.runtime, vec_observer, '-o', native / 'observe'],
                        library=library)
                    row['observe_build'] = observe
                    ok(observe, 'native observe build')
                    row['observe'] = observed = run([native / 'observe'],
                                                    library=library)
                    ok(observed, 'native observe execute')
                    seen, allocations = native_observations(observed['stderr'])
                    if case in VEC_CASES:
                        assert_native_vec(case, seen, allocations)
                    else:
                        assert_native_unit(seen, allocations)
                    row['native_allocations'] = len(allocations)
                    row['native_observations'] = seen
                elif case == 'string':
                    row['probe'] = probed = run(
                        [args.string_probe, manifest, native / 'probe', opt],
                        library=library)
                    ok(probed, 'native string probe')
                    metadata = json.loads(
                        (native / 'probe/metadata.json').read_text())
                    assert metadata['status'] == 'passed', metadata
                    observe = run(
                        [args.clang, f'-O{opt}', native / 'probe/observe.ll',
                         args.runtime, '-o', native / 'observe'],
                        library=library)
                    row['observe_build'] = observe
                    ok(observe, 'native string observe build')
                    row['observe'] = observed = run_raw([native / 'observe'],
                                                        library=library)
                    ok(observed, 'native string observe execute')
                    actual = parse_string_observation(
                        bytes.fromhex(observed['stdout_hex']), metadata)
                    assert set(actual) == set(STRING_EXPECTED), actual.keys()
                    row['string_bytes'] = {}
                    for name, expected in STRING_EXPECTED.items():
                        assert actual[name] == expected, (
                            name, actual[name].hex(), expected.hex())
                        row['string_bytes'][name] = dict(
                            hex=actual[name].hex(), length=len(actual[name]))
                    nir = (native / 'probe/strings.nir').read_text()
                    llvm = (native / 'probe/before.ll').read_text()
                    assert 'retain' not in nir and 'release' not in nir, nir
                    assert 'lang_vec_retain' not in llvm, llvm
                    assert 'lang_vec_release' not in llvm, llvm
                    row['string_no_retain'] = True
                row['status'] = 'passed'

        for case, expected in REJECT.items():
            project = cases / case
            manifest = project / 'lang.toml'
            hashes = source_hashes(project)
            row = dict(case=case, kind='reject-check', backend='native',
                       source_sha256=hashes, status='failed')
            report['runs'].append(row)
            row['check'] = check = run(
                [args.cli, 'check', '--project', manifest,
                 '--backend', 'native', '--format', 'json'],
                library=library)
            assert_reject(check, expected, (case, 'native'))
            row['diagnostic_codes'] = codes(check)
            row['status'] = 'passed'

            fresh = args.out / 'reject' / case / ('native' + '-new')
            shutil.rmtree(fresh, ignore_errors=True)
            row = dict(case=case, kind='reject-fresh', backend='native',
                       source_sha256=hashes, status='failed')
            report['runs'].append(row)
            argv = [args.cli, 'build', '--project', manifest,
                    '--backend', 'native', '--out-dir', fresh,
                    '--format', 'json']
            if 'native' == 'native':
                argv += ['--opt', '0']
            row['build'] = build = run(argv, library=library)
            assert_reject(build, expected, (case, 'native', 'fresh'))
            row['outputs'] = sorted(
                str(path.relative_to(fresh))
                for name in ('program', 'program.o')
                for path in [fresh / name] if path.exists())
            assert not row['outputs'], row
            row['diagnostic_codes'] = codes(build)
            row['status'] = 'passed'

            stale = args.out / 'reject' / case / ('native' + '-old')
            stale.mkdir(parents=True, exist_ok=True)
            names = ('program', 'program.o')
            sentinels = {name: b'previous output ' + name.encode()
                         for name in names}
            for name, content in sentinels.items():
                (stale / name).write_bytes(content)
            before = {name: digest(stale / name) for name in sentinels}
            row = dict(case=case, kind='reject-stale', backend='native',
                       source_sha256=hashes, before_sha256=before,
                       status='failed')
            report['runs'].append(row)
            argv = [args.cli, 'build', '--project', manifest,
                    '--backend', 'native', '--out-dir', stale,
                    '--format', 'json']
            if 'native' == 'native':
                argv += ['--opt', '0']
            row['build'] = build = run(argv, library=library)
            assert_reject(build, expected, (case, 'native', 'stale'))
            row['after_sha256'] = {name: digest(stale / name)
                                   for name in sentinels}
            assert row['after_sha256'] == before, row
            row['diagnostic_codes'] = codes(build)
            row['status'] = 'passed'

        if args.before:
            for case in BEFORE:
                project = args.before / case
                manifest = project / 'lang.toml'
                hashes = source_hashes(project)
                row = dict(case='before-' + case, kind='check',
                           backend='native', source_sha256=hashes,
                           status='failed')
                report['runs'].append(row)
                row['check'] = check = run(
                    [args.cli, 'check', '--project', manifest,
                     '--backend', 'native', '--format', 'json'],
                    library=library)
                ok(check, 'before check ' + 'native')
                assert json.loads(check['stdout'])['status'] == 'ok', check
                row['status'] = 'passed'
                for opt in (0, 2):
                    row = dict(case='before-' + case, kind='native', opt=opt,
                               source_sha256=hashes, status='failed')
                    report['runs'].append(row)
                    native = args.out / 'before' / case / f'O{opt}'
                    shutil.rmtree(native, ignore_errors=True)
                    row['build'] = build = run(
                        [args.cli, 'build', '--project', manifest,
                         '--backend', 'native', '--opt', opt,
                         '--out-dir', native / 'cli', '--format', 'json'],
                        library=library)
                    ok(build, 'before native build')
                    row['execute'] = executed = run(
                        [native / 'cli/program'], library=library)
                    ok(executed, 'before native execute')
                    assert not executed['stdout'] and not executed['stderr'], executed
                    row['elf'] = elf_checks(native / 'cli/program')
                    row['status'] = 'passed'
        report['status'] = 'passed'
    finally:
        (args.out / 'results.json').write_text(
            json.dumps(report, ensure_ascii=False, indent=2) + '\n')
    print(json.dumps(dict(
        status=report['status'], runs=len(report['runs']),
        failed=[(row['case'], row.get('kind'), row.get('backend'))
                for row in report['runs'] if row['status'] != 'passed'],
        report=str(args.out / 'results.json'))))
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    raise SystemExit(main())
