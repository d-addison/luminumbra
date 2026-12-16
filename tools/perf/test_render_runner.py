#!/usr/bin/env python3
"""Client-process regression tests for the opt-in render measurement runner."""
import argparse
import contextlib
import copy
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

# Resolve sibling modules for direct execution with isolated Python.
sys.path.insert(0, str(Path(__file__).resolve().parent))

import render_crash_capture as crash_capture

import render_contract as contract
import perf
import render_runner_process as process_runner
from test_render_contract import resolve_software_pass_timers


def _atomic_write(path, payload):
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(dir=path.parent, prefix=path.name + '.',
                                         suffix='.tmp', delete=False) as output:
            temporary = Path(output.name)
            output.write(payload)
        os.replace(temporary, path)
    finally:
        if temporary is not None:
            try:
                temporary.unlink(missing_ok=True)
            except OSError:
                pass  # Cleanup must not replace the original write/replace error.


def _retain_process_evidence(receipt, artifact, retained, receipt_path):
    errors = receipt['evidence_errors']
    try:
        payload = artifact.read_bytes()
    except FileNotFoundError:
        receipt['capture_status'] = 'missing'
    except OSError as error:
        receipt['capture_status'] = 'read_error'
        errors.append(f'capture read: {error}')
    else:
        try:
            json.loads(payload)
        except (ValueError, UnicodeError, RecursionError):
            receipt['capture_status'] = 'invalid_json'
        else:
            try:
                _atomic_write(retained, payload)
            except OSError as error:
                receipt['capture_status'] = 'write_error'
                errors.append(f'capture retention: {error}')
            else:
                receipt.update(capture_status='retained', capture_path=str(retained),
                               capture_sha256=hashlib.sha256(payload).hexdigest())
    try:
        _atomic_write(receipt_path, (json.dumps(receipt, indent=2) + '\n').encode('utf-8'))
    except OSError as error:
        errors.append(f'process receipt: {error}')
    if errors:
        try:
            print('Render runner evidence error: ' + '; '.join(errors), file=sys.stderr)
        except (OSError, ValueError):
            pass  # A closed diagnostic stream must not hide a process failure.
    return errors


TIMEOUT_LOG_TAIL_BYTES = 8 * 1024
SURFACE_READY_PHASE = re.compile(r'EnsureSurfaceReadyNear[:/]')


def _report_timeout(receipt, log):
    truncated = False
    try:
        with log.open('rb') as source:
            source.seek(0, os.SEEK_END)
            offset = max(0, source.tell() - TIMEOUT_LOG_TAIL_BYTES)
            truncated = offset > 0
            source.seek(offset)
            payload = source.read(TIMEOUT_LOG_TAIL_BYTES)
    except OSError as error:
        payload = b''
        receipt['evidence_errors'].append(f'timeout log read: {error}')
    tail = payload.decode('utf-8', errors='replace')
    # Phase discovery is limited to the retained raw-byte window. Its first
    # line may be a fragment, so it cannot establish a complete phase record.
    complete_lines = tail.splitlines(keepends=True)
    if truncated:
        complete_lines = complete_lines[1:]
    complete_lines = [line for line in complete_lines if line.endswith('\n')]
    phases = [line for line in complete_lines
              if not receipt.get('log_truncated', False) and SURFACE_READY_PHASE.search(line)]
    last_phase = phases[-1].strip() if phases else None
    receipt.update(log_tail=tail, last_observed_phase=last_phase)
    # Diagnostics are best effort: a closed or failing stderr must not replace
    # the TimeoutExpired or prevent receipt retention.
    try:
        print(f"render runner: timed out after {receipt['timeout_seconds']} s", file=sys.stderr)
        print(tail, file=sys.stderr)
        phase_text = ('(unknown; log retention incomplete)' if receipt.get('log_truncated', False)
                      else last_phase or '(none observed)')
        print('last EnsureSurfaceReadyNear phase: ' + phase_text,
              file=sys.stderr)
    except (OSError, ValueError):
        pass


# Per-client-process limit. ASan builds pass a scaled limit through CMake,
# because the shared boot water settle (#1210) runs about 12x slower there.
PROCESS_TIMEOUT_SECONDS = 180


def _run_process(command, *, cwd, environment, log, artifact, retained, receipt_path,
                 expected_exit=0):
    # Retire only this case's exact outputs, including a repeated invocation in
    # the same runtime root. Never let an earlier capture appear current.
    for path in (artifact, retained, receipt_path, log):
        path.unlink(missing_ok=True)
    receipt = dict(schema='luminumbra.render_runner_process.v1', command=command,
                   cwd=str(cwd), binary_path=command[0], binary_sha256=None,
                   timeout_seconds=PROCESS_TIMEOUT_SECONDS, elapsed_seconds=None, outcome='spawn_error',
                   return_code=None, capture_status='missing', capture_path=None,
                   capture_sha256=None, evidence_errors=[])
    try:
        executable = process_runner.resolve_executable(command[0], cwd, environment)
        command = [str(executable), *command[1:]]
        receipt.update(command=command, binary_path=command[0])
        with process_runner.verified_binary(receipt), process_runner.bounded_log(log, receipt) as output:
            started = time.perf_counter()
            try:
                result = crash_capture.run(command, receipt=receipt,
                                           evidence_parent=receipt_path.parent, expected_exit=expected_exit,
                                           cwd=cwd, env=environment,
                                           stdout=output, stderr=subprocess.STDOUT,
                                           timeout=PROCESS_TIMEOUT_SECONDS, check=False)
                receipt.update(outcome='returned', return_code=result.returncode)
            finally:
                receipt['elapsed_seconds'] = time.perf_counter() - started
    except (subprocess.TimeoutExpired, OSError) as error:
        receipt.update(outcome='timed_out' if isinstance(error, subprocess.TimeoutExpired)
                       else receipt['outcome'], exception_type=type(error).__name__,
                       exception_message=str(error))
        try:
            if isinstance(error, subprocess.TimeoutExpired):
                _report_timeout(receipt, log)
        finally:
            _retain_process_evidence(receipt, artifact, retained, receipt_path)
        raise
    errors = _retain_process_evidence(receipt, artifact, retained, receipt_path)
    return result, errors


def _require_evidence(errors):
    if errors:
        raise RuntimeError('Render runner evidence could not be retained: ' + '; '.join(errors))


class RenderRunnerLogTests(unittest.TestCase):
    """Device-free contracts also collected by the deferred-stack CI suite."""

    def test_timeout_incomplete_retention_suppresses_prefix_phase(self):
        payload = b'EnsureSurfaceReadyNear/generation-drain\r\n'
        for report in (_report_timeout, process_runner.report_timeout):
            for truncated in (False, True):
                with self.subTest(report=report.__module__, truncated=truncated):
                    receipt = dict(timeout_seconds=180, evidence_errors=[], log_truncated=truncated)
                    log = mock.Mock()
                    log.open.return_value = io.BytesIO(payload)
                    diagnostic = io.StringIO()
                    with contextlib.redirect_stderr(diagnostic):
                        report(receipt, log)
                    self.assertEqual(receipt['log_tail'], payload.decode())
                    self.assertEqual(receipt['last_observed_phase'],
                                     None if truncated else payload.decode().strip())
                    if truncated:
                        self.assertIn('unknown; log retention incomplete', diagnostic.getvalue())

    def test_retention_failures_mark_logs_incomplete(self):
        prefix = b'EnsureSurfaceReadyNear/generation-drain\n'
        for failure in ('write', 'short_write', 'flush', 'read'):
            with self.subTest(failure=failure):
                receipt = dict(timeout_seconds=180, evidence_errors=[])
                sink = io.BytesIO()
                blocks = iter((prefix, b'later output', b'discarded output', b''))
                writes = []

                def write(block):
                    writes.append(block)
                    if len(writes) == 2:
                        if failure == 'write':
                            raise OSError('synthetic write failure')
                        if failure == 'short_write':
                            return sink.write(block[:1])
                    return sink.write(block)

                def read_block():
                    block = next(blocks)
                    if failure == 'read' and block == b'later output':
                        raise OSError('synthetic read failure')
                    return block

                output = mock.Mock(wraps=sink)
                output.write.side_effect = write
                if failure == 'flush':
                    output.flush.side_effect = OSError('synthetic flush failure')
                log = mock.Mock()
                log.open.return_value = contextlib.nullcontext(output)
                with mock.patch.object(process_runner, '_log_pipe_reader', return_value=read_block):
                    with process_runner.bounded_log(log, receipt):
                        pass
                self.assertTrue(receipt['log_truncated'])
                self.assertTrue(receipt['evidence_errors'])
                self.assertEqual(receipt['log_bytes_retained'], len(sink.getvalue()))
                self.assertFalse(any('byte cap' in error for error in receipt['evidence_errors']))
                if failure in ('write', 'short_write'):
                    self.assertEqual(writes, [prefix, b'later output'])
                log.open.return_value = io.BytesIO(sink.getvalue())
                with contextlib.redirect_stderr(io.StringIO()):
                    process_runner.report_timeout(receipt, log)
                self.assertIsNone(receipt['last_observed_phase'])

    def test_close_failure_never_replaces_the_process_exception(self):
        class FailingClose:
            def __init__(self):
                self.sink = io.BytesIO()

            def __enter__(self):
                return self.sink

            def __exit__(self, *exc):
                raise OSError('synthetic close flush failure')

        pending = (subprocess.TimeoutExpired(['server'], 1), OSError('synthetic spawn failure'), None)
        for error in pending:
            with self.subTest(error=type(error).__name__):
                receipt = dict(timeout_seconds=180, evidence_errors=[])
                log = mock.Mock()
                log.open.return_value = FailingClose()
                blocks = iter((b'EnsureSurfaceReadyNear/generation-drain\n', b''))
                with mock.patch.object(process_runner, '_log_pipe_reader',
                                       return_value=lambda: next(blocks)):
                    try:
                        with process_runner.bounded_log(log, receipt):
                            if error is not None:
                                raise error
                    except (subprocess.TimeoutExpired, OSError) as raised:
                        self.assertIs(raised, error)
                    else:
                        self.assertIsNone(error)
                self.assertTrue(receipt['log_truncated'])
                self.assertIn('log close: synthetic close flush failure', receipt['evidence_errors'])
                log.open.return_value = io.BytesIO(b'EnsureSurfaceReadyNear/generation-drain\n')
                with contextlib.redirect_stderr(io.StringIO()):
                    process_runner.report_timeout(receipt, log)
                self.assertIsNone(receipt['last_observed_phase'])

    def test_unexpected_drainer_failures_reach_the_receipt(self):
        # Non-OSError failures, such as a write to a closed file, used to end the
        # drainer silently and leave the log marked complete.
        failures = (ValueError('write to closed file'), RuntimeError('synthetic reader failure'))
        for failure in failures:
            for stage in ('read', 'write'):
                with self.subTest(failure=type(failure).__name__, stage=stage):
                    receipt = dict(timeout_seconds=180, evidence_errors=[])
                    sink = io.BytesIO()
                    output = mock.Mock(wraps=sink)
                    if stage == 'write':
                        output.write.side_effect = failure
                    log = mock.Mock()
                    log.open.return_value = contextlib.nullcontext(output)
                    blocks = iter((b'EnsureSurfaceReadyNear/generation-drain\n', b''))

                    def read_block():
                        if stage == 'read':
                            raise failure
                        return next(blocks)

                    with mock.patch.object(process_runner, '_log_pipe_reader', return_value=read_block):
                        with mock.patch.object(process_runner.threading, 'excepthook') as excepthook:
                            with process_runner.bounded_log(log, receipt):
                                pass
                    excepthook.assert_not_called()
                    self.assertTrue(receipt['log_truncated'])
                    self.assertIn(f'log drain: {type(failure).__name__}: {failure}',
                                  receipt['evidence_errors'])


class RenderRunnerTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(dir=OPTIONS.artifacts)
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name).resolve(strict=True)
        # Runtime discovery starts at cwd. Isolate saves and settings; shared asset
        # inputs are read-only, and presets get independent copies for mutations.
        def link_or_copy(source, target):
            try:
                return os.link(source, target)
            except OSError:
                return shutil.copy2(source, target)
        for name in ('data', 'res', 'config'):
            # Do not link the shipping manifest: only the synthetic root's
            # manifest describes these test inputs, and the source stays intact.
            ignore = shutil.ignore_patterns('game-asset-packs.json') if name == 'config' else None
            shutil.copytree(OPTIONS.source / name, self.root / name,
                            copy_function=link_or_copy, ignore=ignore)
        shutil.copy2(OPTIONS.assets / 'config/game-asset-packs.json',
                     self.root / 'config/game-asset-packs.json')
        shutil.copytree(OPTIONS.assets / 'game-assets', self.root / 'game-assets',
                        copy_function=link_or_copy)
        audio = OPTIONS.source / 'assets/audio'
        if audio.is_dir():
            shutil.copytree(audio, self.root / 'assets/audio', copy_function=link_or_copy)
        shutil.copytree(OPTIONS.source / 'worlds/atlas', self.root / 'worlds/atlas')
        self.environment = os.environ.copy()
        for name in list(self.environment):
            if name.startswith(('LUMIN_', 'LUMINUMBRA_')):
                del self.environment[name]
        self.environment.update(XDG_CONFIG_HOME=str(self.root / 'settings'),
                                APPDATA=str(self.root / 'settings'))
        self.script = self.root / 'short.traversal'
        text = (OPTIONS.source / 'tools/perf/fixtures/surface-flight.traversal').read_bytes().decode('utf-8')
        text = text.replace('duration_seconds 60', 'duration_seconds 0.13333333333333333')
        text = text.replace('expected_ticks 1800', 'expected_ticks 4')
        self.script.write_bytes(text.encode('utf-8'))

    def log_path(self, name):
        return OPTIONS.artifacts / (self._testMethodName + '-' + self.root.name + '-' + name + '.log')

    def run_client(self, name, extra=(), environment=None, expected_exit=0, schema='v3',
                   audio=False):
        artifact = self.root / (name + '.json')
        log = self.log_path(name)
        command = [str(OPTIONS.client), *([] if audio else ['--no-audio']), '--no-menu-backdrop',
                   '--hidden-window', '--window-mode', 'windowed', '--allow-software-renderer',
                   '--render-benchmark', str(artifact), '--render-benchmark-schema', schema,
                   '--capture-size', '160x90', '--perf-profile', 'quality',
                   '--render-benchmark-warmup', '2', *extra]
        retained = OPTIONS.artifacts / (self._testMethodName + '-' + self.root.name + '-' + name + '.json')
        receipt_path = retained.with_suffix('.process.json')
        result, evidence_errors = _run_process(
            command, cwd=self.root, environment=environment or self.environment,
            log=log, artifact=artifact, retained=retained, receipt_path=receipt_path,
            expected_exit=expected_exit)
        self.assertEqual(result.returncode, expected_exit, log.read_text(errors='replace', encoding="utf-8")[-6000:])
        if expected_exit:
            self.assertFalse(artifact.exists())
            _require_evidence(evidence_errors)
            return log.read_text(errors='replace', encoding="utf-8")
        # A completed capture alone could hide a mesh/material fallback. Require
        # the real loaders to accept the synthetic inputs on every success path.
        output = log.read_text(errors='replace', encoding="utf-8")
        self.assertIn('Static-model textures registered (3 models).', output)
        for part in ('trunk', 'branches', 'leaves'):
            self.assertIn(f"tree_small_02_{part}.lmesh' (3 verts, 3 indices)", output)
        data = json.loads(artifact.read_bytes())
        _require_evidence(evidence_errors)
        return data

    def validate_contract_fixture(self, data, **arguments):
        # These small synthetic-content runs exercise runner/report plumbing,
        # not native rendering qualification. Keep the retained capture hidden
        # and prove its refusal before checking the remaining contract with an
        # explicitly visible in-memory fixture. Never publish this fixture.
        render = data['settings']['effective_render']
        self.assertEqual(render['window_mode'], 'windowed')
        self.assertIs(render['window_visible'], False)
        with self.assertRaisesRegex(ValueError, 'hidden-window'):
            contract.validate_window_visibility(data)
        if data['schema'] == contract.WORKLOAD_SCHEMA:
            # Verify the captured identity before deriving the fixture identity.
            contract.validate_render_identity(data)
        fixture = copy.deepcopy(data)
        # CI runs these structural checks on llvmpipe. Only the in-memory
        # fixture gets a synthetic adapter. The retained report must fail.
        if data['gl_renderer']['software'] is True:
            self.assertEqual(data['gl_renderer'], dict(data['adapter'], software=True))
            with self.assertRaisesRegex(ValueError, 'software GL renderer'):
                contract.validate(data, data['adapter']['renderer'])
            # llvmpipe cannot resolve per-pass timestamps, so the fixture gets
            # synthetic pass durations. The hardware contract is unchanged.
            resolve_software_pass_timers(fixture)
            fixture['adapter'] = dict(vendor='Fixture', renderer='Synthetic GPU', version='4.5')
            fixture['gl_renderer'] = dict(fixture['adapter'], software=False)
        fixture['settings']['effective_render']['window_visible'] = True
        if fixture['schema'] == contract.WORKLOAD_SCHEMA:
            fixture['render_identity'] = contract.render_identity(fixture['settings'])
        return contract.validate(fixture, fixture['adapter']['renderer'], **arguments)

    def test_traversal_twice(self):
        first = self.run_client('first', ['--traversal', str(self.script)])
        second = self.run_client('second', ['--traversal', str(self.script)])
        for data in (first, second):
            self.assertIn('far_world', data)
            perf.validate_far_world_reporting(data)
            for key, mode in (('requested_mode', 'ladder'), ('effective_mode', 'legacy'),
                              ('refusal', 'ImmutableAuthorityUnavailable')):
                self.assertEqual(data['far_world']['summary'][key], {mode: data['frames']})
            self.assertEqual(data['world_content_identity'], data['workload']['content_identity'])
            self.validate_contract_fixture(data, traversal=self.script)
            self.assertEqual(data['workload']['actual_ticks'], 4)
            self.assertEqual([row['tick'] for row in data['workload']['camera_samples']], [1, 2, 3, 4])
        self.assertEqual(first['workload']['camera_samples'], second['workload']['camera_samples'])
        self.assertEqual(first['workload']['actual_ticks'], second['workload']['actual_ticks'])
        for name in ('first', 'second'):
            output = self.log_path(name).read_text(
                errors='replace', encoding='utf-8')
            self.assertIn('Far world: requested=ladder effective=legacy refusal=ImmutableAuthorityUnavailable', output)
        for name, option in (('separate', ['--render-benchmark-frames', '4']),
                             ('assigned', ['--render-benchmark-frames=4'])):
            with self.subTest(frame_option=name):
                log = self.run_client('traversal-frames-' + name,
                                      ['--traversal', str(self.script), *option], expected_exit=2)
                self.assertIn('Traversal owns the measured duration; '
                              'omit --render-benchmark-frames', log)

    def short_save_load_script(self):
        script = self.root / 'save-load.traversal'
        text = (OPTIONS.source / 'tools/perf/fixtures/save-load.traversal').read_text(encoding='utf-8')
        text = text.split('points ', 1)[0]
        text = text.replace('duration_seconds 60', 'duration_seconds 0.13333333333333333')
        text = text.replace('expected_ticks 1800', 'expected_ticks 4')
        text += ('points 2\npoint 0 8 80 8 0 -6\npoint 4 9 80 8 0 -6\n'
                 'actions 2\naction 1 save 0 0 0 0\naction 2 reload 0 0 0 0\n')
        script.write_bytes(text.encode('utf-8'))
        return script

    def test_v4_save_load_success(self):
        self.validate_save_load_capture(audio=True)

    def assert_shipping_scenario_refusal(self):
        # Unknown names are refused in every binary before its capability check.
        for option in (['--scenario', 'unknown_scenario'], ['--scenario=unknown_scenario']):
            with self.subTest(option=option):
                log = self.log_path('scenario-unknown')
                artifact = self.root / 'scenario-result.json'
                result, errors = _run_process(
                    [str(OPTIONS.client), '--no-audio', *option], cwd=self.root,
                    environment=self.environment, log=log, artifact=artifact,
                    retained=log.with_suffix('.json'),
                    receipt_path=log.with_suffix('.process.json'), expected_exit=2)
                output = log.read_text(encoding='utf-8', errors='replace')
                self.assertEqual(result.returncode, 2, output)
                self.assertIn("Unknown --scenario name 'unknown_scenario'", output)
                self.assertNotIn('requested but this binary was built without', output)
                self.assertFalse(artifact.exists())
                _require_evidence(errors)
        for scenario in ('world_visual_sweep',):
            for option in (['--scenario', scenario], ['--scenario=' + scenario]):
                with self.subTest(option=option):
                    log = self.log_path('scenario-refused')
                    artifact = self.root / 'scenario-result.json'
                    result, errors = _run_process(
                        [str(OPTIONS.client), '--no-audio', *option], cwd=self.root,
                        environment=self.environment, log=log, artifact=artifact,
                        retained=log.with_suffix('.json'),
                        receipt_path=log.with_suffix('.process.json'), expected_exit=6)
                    output = log.read_text(encoding='utf-8', errors='replace')
                    self.assertEqual(result.returncode, 6, output)
                    self.assertIn(
                        f"--scenario '{scenario}' requested but this binary was built without "
                        'the QA scenario harness. Use luminumbra_client_qa_app for scenario runs.',
                        output)
                    self.assertIn(
                        'error: --scenario is not available in luminumbra_client_app; '
                        'use luminumbra_client_qa_app (exit 6)\n', output)
                    self.assertFalse(artifact.exists())
                    _require_evidence(errors)

    def test_stream_radius_refusal(self):
        self.assert_shipping_scenario_refusal()
        flag = '--render-benchmark-stream-radius'
        script = self.short_save_load_script()
        for value in ('', '-1', '13', '0junk', '1e38', '99999999999999999999'):
            for option in ([flag, value], [flag + '=' + value]):
                with self.subTest(option=option):
                    log = self.run_client('radius-refused', ['--traversal', str(script), *option],
                                          expected_exit=2, schema='v4')
                    self.assertIn(flag + ' requires 0..12 chunks', log)
        log = self.run_client('radius-missing', ['--traversal', str(script), flag],
                              expected_exit=2, schema='v4')
        self.assertIn(flag + ' requires 0..12 chunks', log)
        for schema in ('v2', 'v3', 'v5', ''):
            for option in ([flag, '0'], [flag + '=1']):
                with self.subTest(schema=schema, option=option):
                    log = self.run_client('radius-schema', option, expected_exit=2, schema=schema)
                    self.assertIn(flag + ' requires schema v4', log)
        self.assertFalse((self.root / 'worlds/saves').exists())

    def test_v4_no_audio_success(self):
        audio = self.root / 'assets/audio'
        if audio.exists():
            shutil.rmtree(audio)
        self.assertFalse(audio.exists())
        data = self.validate_save_load_capture(audio=False)
        self.assertIn('assets/audio', data['settings']['content_files'])
        self.assertIsNone(data['settings']['content_files']['assets/audio'])

    def validate_save_load_capture(self, audio):
        script = self.save_load_script()
        # Bound both synchronous entry and asynchronous residency. The latter
        # must survive reload, whose settle gate still drains every live queue.
        # Radius 4 retains 81 columns for the unchanged 64-renderable/9-collider
        # entry-readiness minima; a radius-1 surface cannot satisfy those checks.
        overrides = {'cli:--horizon-radius': '4', 'cli:--collision-radius': '4',
                     'cli:--render-benchmark-stream-radius': '4'}
        declaration = self.root / 'save-load-overrides.json'
        declaration.write_text(json.dumps(overrides), encoding='utf-8')
        data = self.run_client('save-load', [
            '--traversal', str(script), '--horizon-radius', '4', '--collision-radius', '4',
            '--render-benchmark-stream-radius', '4', '--declare-render-overrides', str(declaration)],
            schema='v4', audio=audio)
        self.validate_contract_fixture(data, traversal=script)
        self.assertEqual(data['debug_overrides']['active'], overrides)
        self.assertEqual(data['schema'], contract.WORKLOAD_SCHEMA)
        self.assertEqual(data['workload']['actual_ticks'],
                         contract.traversal_manifest(script.read_text(encoding='utf-8'))['expected_ticks'])
        self.assertEqual([(row['name'], row['succeeded']) for row in data['workload']['actions']],
                         [('save', True), ('reload', True)])
        self.assertIsNotNone(data['workload']['reload'])
        return data

    def save_load_script(self):
        # Reload drains residency inside its request frame before advancing the
        # traversal tick. A short held pose and same-chunk motion still require
        # quiescence and resumed-camera evidence without hundreds of idle frames.
        script = self.short_save_load_script()
        text = script.read_text(encoding='utf-8').split('points ', 1)[0]
        text = text.replace('duration_seconds 0.13333333333333333', 'duration_seconds 0.4')
        text = text.replace('expected_ticks 4', 'expected_ticks 12')
        text += ('points 3\npoint 0 8 80 8 0 -6\npoint 6 8 80 8 0 -6\n'
                 'point 12 9 80 8 0 -6\nactions 2\n'
                 'action 1 save 0 0 0 0\naction 2 reload 0 0 0 0\n')
        script.write_bytes(text.encode('utf-8'))
        return script

    def test_escaping_audio_refusal(self):
        bank = self.root / 'data/audio/sfx_main.bank.json'
        document = json.loads(bank.read_bytes())
        event = next(iter(document['events'].values()))
        external = self.root / 'assets/private.mp3'
        external.parent.mkdir(exist_ok=True)
        external.write_bytes(b'outside the audio content tree')
        event['files'] = ['assets/audio/../private.mp3']
        _atomic_write(bank, json.dumps(document).encode('utf-8'))
        log = self.run_client('refused-audio',
                              ['--traversal', str(self.short_save_load_script())],
                              expected_exit=2, schema='v4', audio=True)
        self.assertIn('content reference escapes inventoried trees', log)

    def external_texture_refusal(self, absolute):
        manifest = self.root / 'data/models/trees/tree_textures.json'
        document = json.loads(manifest.read_bytes())
        external = self.root / 'external.ltex'
        shutil.copy2(self.root / document['models'][0]['albedo'], external)
        document['models'][0]['albedo'] = (str(external) if absolute
                                           else 'data/../external.ltex')
        # The fixture may share a hard link with the source; replace its inode.
        _atomic_write(manifest, json.dumps(document).encode('utf-8'))
        log = self.run_client('refused', ['--traversal', str(self.short_save_load_script())],
                              expected_exit=2, schema='v4')
        self.assertIn('content reference escapes inventoried trees', log)
        self.assertNotIn('Traversal owns the measured duration', log)

    def test_absolute_texture_refusal(self):
        self.external_texture_refusal(absolute=True)

    def test_parent_relative_texture_refusal(self):
        self.external_texture_refusal(absolute=False)

    def scene_config_refusal(self, assignment):
        scene = self.root / 'external-scene.json'
        scene.write_text(json.dumps({'moon': 0.75, 'weather': {'type': 'rain'},
                                     'clouds': {'coverage': 0.9}}), encoding='utf-8')
        option = [f'--scene-config={scene}'] if assignment else ['--scene-config', str(scene)]
        log = self.run_client('refused', ['--traversal', str(self.short_save_load_script()),
                                         *option], expected_exit=2, schema='v4')
        self.assertIn('schema v4 refuses --scene-config', log)
        self.assertNotIn('Scene-config loaded:', log)
        self.assertNotIn('Scene-config parse failed:', log)
        self.assertFalse((self.root / 'worlds/saves').exists())

    def test_scene_config_separate_refusal(self):
        self.scene_config_refusal(assignment=False)

    def test_scene_config_assignment_refusal(self):
        self.scene_config_refusal(assignment=True)

    def test_existing_world_option_forms_refusal(self):
        for option in (['--load-world', 'existing-world'], ['--load-world=existing-world'],
                       ['--load-world=']):
            with self.subTest(option=option):
                log = self.run_client('refused', ['--traversal', str(self.short_save_load_script()),
                                                 *option], expected_exit=2, schema='v4')
                self.assertIn('schema v4 refuses --load-world', log)
                self.assertNotIn('Static-model textures registered', log)
                self.assertFalse((self.root / 'worlds/saves').exists())

    def test_traversal_duration_option_forms_refusal(self):
        for option in (['--render-benchmark-frames', '4'], ['--render-benchmark-frames=4']):
            with self.subTest(option=option):
                log = self.run_client('refused', ['--traversal', str(self.script), *option],
                                      expected_exit=2)
                self.assertIn('Traversal owns the measured duration', log)

    def test_capture_option_missing_values_refusal(self):
        for name in ('--render-benchmark-schema', '--capture-size', '--perf-profile',
                     '--traversal', '--declare-render-overrides'):
            for option in ([name, '--no-audio'], [f'{name}=']):
                with self.subTest(option=option):
                    log = self.run_client('refused', option, expected_exit=2)
                    self.assertIn(f'missing value for {name}', log)

    def test_traversal_owner_option_forms_refusal(self):
        for name, value in (('--cam-pos', '1,2,3'), ('--cam-yaw', '10'), ('--cam-pitch', '5'),
                            ('--debug-goto', 'spawn'), ('--profile-fly', '4'),
                            ('--timelapse-frames', '4')):
            for option in ([name, value], [f'{name}={value}']):
                with self.subTest(option=option):
                    log = self.run_client('refused', ['--traversal', str(self.script), *option],
                                          expected_exit=2)
                    self.assertIn('exclusive camera/world ownership', log)

    def test_implicit_creation_failure(self):
        log = self.run_client('missing', ['--world-preset', 'nonexistent_render_test_preset'], expected_exit=2)
        self.assertIn('World open refused', log)
        self.assertIn('nonexistent_render_test_preset', log)

    def test_v2_measured_frame_bounds(self):
        for schema in ('v2', 'v3'):
            for index, count in enumerate(('0', '-1', '18001', '999999999999999999999999',
                                           '4junk', '4.0', '+4', ' 4', '4 ', '')):
                for assigned in (False, True):
                    option = (['--render-benchmark-frames=' + count] if assigned
                              else ['--render-benchmark-frames', count])
                    with self.subTest(schema=schema, count=count, assigned=assigned):
                        log = self.run_client(f'bounded-{schema}-{index}-{int(assigned)}', option,
                                              expected_exit=2, schema=schema)
                        self.assertIn('Render benchmark requires 1..18000 measured frames', log)
            log = self.run_client('missing-' + schema, ['--render-benchmark-frames'],
                                  expected_exit=2, schema=schema)
            self.assertIn('Render benchmark requires 1..18000 measured frames', log)

    def test_isolation_submission_reporting(self):
        declaration = self.root / 'overrides.json'
        declaration.write_text(json.dumps({'cli:--isolation-layers': 'foliage'}), encoding='utf-8')
        data = self.run_client('isolated', ['--render-benchmark-frames', '4',
                                          '--isolation-layers', 'foliage',
                                          '--declare-render-overrides', str(declaration)])
        self.validate_contract_fixture(data)
        self.assertEqual(data['far_world']['summary']['suppressed_frames'], 4)
        self.assertEqual(data['far_world']['summary']['submission_refusal'],
                         {'IsolationSuppressed': 4})
        for row in data['far_world']['frames']:
            self.assertTrue(row['suppressed'])
            self.assertEqual(row['submission_refusal'], 'IsolationSuppressed')
        output = self.log_path('isolated').read_text(
            errors='replace', encoding='utf-8')
        self.assertIn('suppressed=true submission_refusal=IsolationSuppressed', output)

    def test_gl_debug_override_collection(self):
        environment = dict(self.environment, LUMIN_GL_DEBUG='1')
        data = self.run_client('undeclared', ['--render-benchmark-frames', '4'], environment)
        self.assertEqual(data['debug_overrides']['active']['env:LUMIN_GL_DEBUG'], '1')
        with self.assertRaisesRegex(ValueError, 'undeclared'):
            self.validate_contract_fixture(data)
        declaration = self.root / 'overrides.json'
        declaration.write_text(json.dumps({'env:LUMIN_GL_DEBUG': '1'}), encoding="utf-8")
        data = self.run_client('declared', ['--render-benchmark-frames', '4',
                                          '--declare-render-overrides', str(declaration)], environment)
        self.validate_contract_fixture(data)

    def test_embedded_preset_refusal(self):
        original = self.run_client('original', ['--render-benchmark-frames', '4'])
        saves = list((self.root / 'worlds/saves').iterdir())
        self.assertEqual(len(saves), 1)
        saved = saves[0]
        metadata = json.loads((saved / 'world_info.json').read_text(encoding="utf-8"))
        self.assertEqual(metadata['worldType'], 'default')
        loaded = self.run_client('loaded', ['--load-world', saved.name,
                                            '--render-benchmark-frames', '4'])
        for data in (original, loaded):
            self.validate_contract_fixture(data)
        for key in ('preset', 'preset_revision', 'preset_identity', 'content_identity'):
            self.assertEqual(loaded['workload'][key], original['workload'][key])

        manifest = dict(original['workload'])
        manifest['preset_identity'] = f"{int(manifest['preset_identity'], 16) ^ 1:016x}"
        manifest['content_identity'] = str(int(manifest['content_identity']) ^ 1)
        for key in ('preset_identity', 'content_identity'):
            with self.assertRaisesRegex(ValueError, f'workload manifest does not match: {key}'):
                self.validate_contract_fixture(original, workload={key: manifest[key]})

        preset = json.loads((saved / 'preset.json').read_text(encoding="utf-8"))
        preset['generation_params']['terrain']['height_offset'] += 1
        (saved / 'preset.json').write_text(json.dumps(preset), encoding="utf-8")

        def save_bytes():
            return {path.relative_to(saved): None if path.is_dir() else path.read_bytes()
                    for path in saved.rglob('*')}

        before = save_bytes()
        for name, extra in (('altered', ['--render-benchmark-frames', '4']),
                            ('refused', ['--traversal', str(self.script)])):
            with self.subTest(name=name):
                log = self.run_client(name, ['--load-world', saved.name, *extra], expected_exit=2)
                self.assertIn('World open refused: Incompatible world preset: '
                              'saved preset identity does not match.', log)
                self.assertEqual(save_bytes(), before)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--client', type=Path, required=True)
    parser.add_argument('--source', type=Path, required=True)
    parser.add_argument('--assets', type=Path, required=True,
                        help='Synthetic content root containing config/ and game-assets/')
    parser.add_argument('--artifacts', type=Path, required=True)
    parser.add_argument('--process-timeout', type=int, default=PROCESS_TIMEOUT_SECONDS,
                        help='seconds allowed for each client process')
    OPTIONS, remaining = parser.parse_known_args()
    if OPTIONS.process_timeout <= 0:
        parser.error('--process-timeout must be positive')
    PROCESS_TIMEOUT_SECONDS = OPTIONS.process_timeout
    OPTIONS.artifacts.mkdir(parents=True, exist_ok=True)
    unittest.main(argv=[__file__, *remaining])
