#!/usr/bin/env python3
"""Run the generic move fixtures as Native programs and inspect ownership order."""
import argparse
import hashlib
import json
import os
import shutil
from pathlib import Path
import subprocess
import sys

sys.dont_write_bytecode = True

CASES = ('positive', 'error-before', 'error-after',
         'constrained-positive', 'constrained-errors')
EXPECTED_EVENTS = {
    'positive': None,
    'error-before': [2, 3],
    'error-after': [9, 2, 3],
    'constrained-positive': [1, 2],
    'constrained-errors': [2, 3, 9, 2, 3, 5, 3, 7, 9, 7],
}
EXPECTED_ALLOCATIONS = {
    'constrained-positive': 12,
    'constrained-errors': 7,
}


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(argv, timeout=45):
    argv = list(map(str, argv))
    env = dict(os.environ, PYTHONDONTWRITEBYTECODE='1', PYTHONNOUSERSITE='1')
    env.pop('PYTHONPATH', None)
    completed = subprocess.run(argv, capture_output=True, text=True,
                               env=env, timeout=timeout)
    return dict(argv=argv, exit=completed.returncode,
                stdout=completed.stdout, stderr=completed.stderr)


def check_ok(row):
    assert row['exit'] == 0, row


def native_observations(text):
    """Return ordered observations and allocation tokens from stderr.

    An address may be reused after its allocation is freed, so a free is
    identified by the allocation token it ended, not by the raw pointer.
    """
    seen = []
    allocations = []
    live = {}
    for line in text.splitlines():
        fields = line.split(':')
        if fields[0] == 'OBS':
            seen.append(('obs', int(fields[2]), int(fields[3])))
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


def constrained_shape(observations):
    return [('event', item[1]) if item[0] == 'obs' else ('free', None)
            for item in observations]


def assert_native_order(case, observations, allocations):
    events = [item for item in observations if item[0] == 'obs']
    assert [item[1] for item in events] == (EXPECTED_EVENTS[case] or []), events
    frees = [item for item in observations if item[0] == 'free']
    if case.startswith('constrained-'):
        shape = constrained_shape(observations)
        if case == 'constrained-positive':
            prefix = [('event', 1), ('free', None), ('event', 2)]
        else:
            prefix = [
                ('event', 2), ('event', 3), ('event', 9),
                ('event', 2), ('free', None), ('event', 3),
                ('event', 5), ('free', None), ('free', None),
                ('event', 3), ('event', 7), ('event', 9),
                ('free', None), ('event', 7),
            ]
        assert shape[:len(prefix)] == prefix, observations
        assert all(item == ('free', None) for item in shape[len(prefix):]), \
            observations
        assert len(allocations) == EXPECTED_ALLOCATIONS[case], allocations
        assert len(frees) == len(allocations), observations
        return
    if case == 'positive':
        assert not events and frees, observations
        return
    assert len(frees) == 1, observations
    free_at = observations.index(frees[0])
    if case == 'error-before':
        last_event = max(observations.index(item) for item in events)
        assert free_at > last_event, observations
    else:
        first = observations.index(events[1])
        last = observations.index(events[2])
        assert first < free_at < last, observations


def main():
    parser = argparse.ArgumentParser()
    for name in ('cli', 'probe', 'root', 'clang', 'runtime',
                 'out'):
        parser.add_argument('--' + name, type=Path, required=True)
    args = parser.parse_args()
    for name in ('cli', 'probe', 'root', 'clang', 'runtime',
                 'out'):
        setattr(args, name, getattr(args, name).resolve())
    args.out.mkdir(parents=True, exist_ok=True)
    vec_observer = args.root / 'tests/native/vec_observer.cpp'
    report = dict(task='T07 generic move', status='failed',
                  runs=[], checks=[])
    try:
        for case in CASES:
            manifest = args.root / f'tests/generics/move/{case}/lang.toml'
            sources = {str(path.relative_to(manifest.parent)): digest(path)
                       for path in sorted(manifest.parent.rglob('*'))
                       if path.is_file()}
            if case.startswith('constrained-'):
                checked = run([args.cli, 'check', '--project', manifest,
                               '--backend', 'native', '--format', 'json'])
                row = dict(case=case, backend='native', check=checked,
                           source_sha256=sources, status='failed')
                report['checks'].append(row)
                check_ok(checked)
                assert json.loads(checked['stdout'])['status'] == 'ok', checked
                row['status'] = 'passed'
            for opt in (0, 2):
                row = dict(case=case, opt=opt, source_sha256=sources,
                           status='failed')
                report['runs'].append(row)
                native = args.out / case / f'O{opt}'
                build = run([args.cli, 'build', '--project', manifest,
                             '--backend', 'native', '--opt', opt,
                             '--out-dir', native / 'cli', '--format', 'json'])
                row['build'] = build
                check_ok(build)
                assert json.loads(build['stdout'])['status'] == 'ok', build
                row['execute'] = executed = run([native / 'cli/program'])
                check_ok(executed)
                assert not executed['stdout'] and not executed['stderr'], executed
                row['probe'] = probed = run([args.probe, manifest,
                                             native / 'probe', opt])
                check_ok(probed)
                row['probe_checks'] = json.loads(probed['stdout'])
                observe = run([args.clang, f'-O{opt}', native / 'probe/observe.ll',
                               args.runtime, vec_observer,
                               '-o', native / 'observe'])
                row['observe_build'] = observe
                check_ok(observe)
                row['observe'] = observed = run([native / 'observe'])
                check_ok(observed)
                ordered, allocations = native_observations(observed['stderr'])
                assert_native_order(case, ordered, allocations)
                row['native_allocations'] = len(allocations)
                row['native_order'] = ordered
                if case == 'positive':
                    assert len(allocations) == 3, allocations
                elif not case.startswith('constrained-'):
                    assert len(allocations) == 1, allocations
                row['program_sha256'] = digest(native / 'cli/program')
                row['object_sha256'] = digest(native / 'cli/program.o')
                row['status'] = 'passed'

        # Approved owning inout: this former rejection source is a real
        # constrained generic swap over owning struct values now, so it is
        # checked, built and executed as Native programs instead of rejected.
        owning = (args.root /
                  'tests/generics/move/constrained-reject-owning/lang.toml')
        owning_sources = {str(path.relative_to(owning.parent)): digest(path)
                          for path in sorted(owning.parent.rglob('*'))
                          if path.is_file()}
        checked = run([args.cli, 'check', '--project', owning,
                       '--backend', 'native', '--format', 'json'])
        row = dict(case='constrained-reject-owning', backend='native',
                   check=checked, source_sha256=owning_sources,
                   status='failed')
        report['runs'].append(row)
        check_ok(checked)
        assert json.loads(checked['stdout'])['status'] == 'ok', checked
        row['status'] = 'passed'
        for opt in (0, 2):
            row = dict(case='constrained-reject-owning', opt=opt,
                       source_sha256=owning_sources, status='failed')
            report['runs'].append(row)
            target = args.out / 'constrained-reject-owning' / f'O{opt}'
            shutil.rmtree(target, ignore_errors=True)
            built = run([args.cli, 'build', '--project', owning,
                         '--backend', 'native', '--opt', opt,
                         '--out-dir', target / 'cli', '--format', 'json'])
            row['build'] = built
            check_ok(built)
            assert json.loads(built['stdout'])['status'] == 'ok', built
            row['execute'] = executed = run([target / 'cli/program'])
            check_ok(executed)
            assert not executed['stdout'] and not executed['stderr'], executed
            row['status'] = 'passed'
        report['status'] = 'passed'
    finally:
        (args.out / 'results.json').write_text(
            json.dumps(report, ensure_ascii=False, indent=2) + '\n')
    print(json.dumps(dict(
        status=report['status'], runs=len(report['runs']),
        checks=len(report['checks']),
        failed=[(row['case'], row.get('opt'), row.get('failure'))
                for row in report['runs'] if row['status'] != 'passed'],
        report=str(args.out / 'results.json'))))
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    raise SystemExit(main())
