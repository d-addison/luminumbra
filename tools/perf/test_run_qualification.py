#!/usr/bin/env python3
"""Tests for the qualification execution runner, its aggregate and exit codes.

The client and checker are fake scripts written into a temporary directory, so no
GPU is needed. Some tests run the real validate_render_capture.py checker.
"""
import contextlib
import copy
import io
import json
import math
import os
import runpy
import shutil
import stat
import subprocess
import sys
import tempfile
import types
import unittest
from pathlib import Path, PureWindowsPath
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import plan_qualification as planner
import qualification_matrix as matrix_lib
import run_qualification as rq
import validate_render_capture as capture_checker
from test_render_contract import checkpoint
from test_plan_qualification import pending_matrix

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/ci"))
from fault_paths import same_path
from hang_guard import HANG_GUARD_SECONDS

MATRIX_PATH = planner.DEFAULT_MATRIX
FIXTURE_PATH = Path(__file__).resolve().parent / 'fixtures' / 'adapter-mismatch.v3.json'
RENDERER = 'NVIDIA GeForce RTX 5070 Ti'
VENDOR = 'NVIDIA Corporation'
VERDICT_SCHEMA = 'luminumbra.render_verdict.v1'
POSE = {'x': 1.0, 'y': 2.0, 'z': 3.0, 'yaw': 4.0, 'pitch': 5.0}
SURFACE_CELL = 'surface-flight.quality.3840x1600'
FOREST_CELL = 'forest-settled.quality.3840x1600'
CAVE_BLOCKED = 'blocked: test producer unavailable'

FAKE_CLIENT = '''#!/usr/bin/env python3
"""Fake render benchmark client; behaviour chosen by FAKE_CLIENT_MODE."""
import json
import os
from pathlib import Path
import sys
import time

mode = os.environ.get('FAKE_CLIENT_MODE', 'ok')
argv = sys.argv[1:]


def value(flag):
    return argv[argv.index(flag) + 1] if flag in argv else None


if mode == 'exit3':
    sys.exit(3)
if mode == 'hang':
    while True:
        time.sleep(1)
artifact = Path(value('--render-benchmark'))
if mode == 'noartifact':
    sys.exit(0)
if mode == 'selfchange':
    with Path(__file__).open('a', encoding='utf-8') as source:
        source.write('\\n# changed during run\\n')
if mode == 'copyfixture':
    artifact.write_bytes(Path(os.environ['FAKE_CLIENT_FIXTURE']).read_bytes())
    sys.exit(0)
width, height = (int(part) for part in value('--capture-size').split('x'))
overlay = (Path(os.environ['APPDATA']) / 'Luminumbra' if os.name == 'nt'
           else Path(os.environ['XDG_CONFIG_HOME']) / 'luminumbra') / 'settings.json'
settings = json.loads(overlay.read_text(encoding='utf-8'))
assert settings['settings_schema_version'] == 2
graphics = settings['user']['graphics']
scale = 1.0 if value('--perf-profile') == 'quality' else 0.67
resolved = dict(base_preset=graphics['base_preset'], preset_revision=graphics['preset_revision'],
                saved_overrides=graphics['overrides'], session_overrides={'render_scale': scale})
payload = {'schema': 'luminumbra.render_benchmark.v3',
           'settings': dict(graphics_preset=graphics['base_preset'], graphics_preset_status='named',
                            effective_render={'graphics': resolved}),
           'profile': {'name': value('--perf-profile')},
           'width': width, 'height': height,
           'warmup_frames': int(value('--render-benchmark-warmup')),
           'adapter': {'vendor': 'NVIDIA Corporation', 'renderer': 'NVIDIA GeForce RTX 5070 Ti',
                       'version': '4.6'}}
if mode == 'software':
    payload['adapter'].update(vendor='Mesa', renderer='llvmpipe')
elif mode == 'wrongadapter':
    payload['adapter'].update(vendor='Intel', renderer='Intel Xe')
if mode != 'missingrenderer':
    payload['gl_renderer'] = dict(payload['adapter'], software=mode == 'software')
if value('--render-benchmark-frames') is not None:
    payload['frames'] = int(value('--render-benchmark-frames'))
if mode != 'nop99':
    p99 = 17.0 if os.environ.get('FAKE_CHECKER_EXIT') == '4' else 12.0
    payload['distribution'] = {'frame_wall_ms': {'p50': 8.0, 'p99': p99,
                                                 'sample_count': 240,
                                                 'unavailable_count': 0}}
if mode == 'wrongprofile':
    other = 'performance' if payload['profile']['name'] == 'quality' else 'quality'
    payload['profile']['name'] = other
if mode == 'wrongsize':
    payload['width'] += 1
if mode == 'wrongwarmup':
    payload['warmup_frames'] += 1
if mode == 'wrongframes':
    payload['frames'] += 1
if mode == 'dumpenv':
    payload['saw_lumin_env'] = any(key.startswith(('LUMIN_', 'LUMINUMBRA_'))
                                   for key in os.environ)
    payload['seen'] = {key: os.environ.get(key)
                       for key in ('HOME', 'APPDATA', 'XDG_CONFIG_HOME')}
artifact.write_text(json.dumps(payload), encoding='utf-8')
sys.exit(0)
'''

FAKE_CHECKER = '''#!/usr/bin/env python3
"""Fake checker: echoes the capture into a floor verdict and exits FAKE_CHECKER_EXIT.

FAKE_CHECKER_VERDICT: auto (default), none, malformed, disagree.
FAKE_CHECKER_TAMPER: profile, adapter, frames, kind, p99 (99.0) or p99_low (11.0)
alters that verdict field.
"""
import json
import os
from pathlib import Path
import sys

argv = sys.argv[1:]
code = int(os.environ.get('FAKE_CHECKER_EXIT', '0'))
mode = os.environ.get('FAKE_CHECKER_VERDICT', 'auto')
tamper = os.environ.get('FAKE_CHECKER_TAMPER', '')
path = Path(argv[argv.index('--verdict-out') + 1])
data = json.loads(Path(argv[0]).read_text(encoding='utf-8'))
frames = data.get('frames')
p99 = data.get('distribution', {}).get('frame_wall_ms', {}).get('p99', 0.0)
preset = argv[argv.index('--graphics-preset') + 1]
fps, limit = (60, 16.67) if preset == 'low' else (120, 8.33)
document = {
    'schema': 'luminumbra.render_verdict.v1',
    'workload_kind': 'fixed_view' if frames is not None else 'traversal',
    'profile': data['profile']['name'],
    'adapter': dict(data['adapter']),
    'gl_renderer': data.get('gl_renderer'),
    'frames': frames,
    'floor': {'limit_ms': 16.67, 'p99_ms': p99,
              'verdict': 'pass' if p99 <= 16.67 else 'fail'},
    'target': dict(graphics_preset=preset, target_fps=fps, limit_ms=limit,
                   p50_ms=8.0, p50_met=True, p99_ms=p99, p99_met=p99 <= limit),
}
if tamper == 'target':
    document['target']['p99_met'] = not document['target']['p99_met']
if code != 0 or mode == 'disagree':
    document['floor']['verdict'] = 'fail'
if tamper == 'profile':
    document['profile'] = 'performance' if document['profile'] == 'quality' else 'quality'
if tamper == 'adapter':
    document['adapter']['renderer'] = 'Mesa llvmpipe'
if tamper == 'frames':
    document['frames'] = (frames or 0) + 1
if tamper == 'p99':
    document['floor']['p99_ms'] = 99.0
if tamper == 'p99_low':
    document['floor']['p99_ms'] = 11.0
if tamper == 'kind':
    document['workload_kind'] = 'fixed_view' if frames is None else 'traversal'
if mode == 'malformed':
    path.write_text('not json', encoding='utf-8')
elif mode != 'none':
    path.write_text(json.dumps(document), encoding='utf-8')
sys.exit(code)
'''


def adapter(renderer=RENDERER):
    return {'vendor': VENDOR, 'renderer': renderer, 'version': '4.6'}


def verdict(value='pass'):
    return {'schema': VERDICT_SCHEMA, 'floor': {'verdict': value},
            'gl_renderer': dict(adapter(), software=False)}


def verdict_for(workload_kind, p99=12.0):
    """A complete checker verdict for a quality traversal capture with the given kind."""
    return {'schema': VERDICT_SCHEMA, 'workload_kind': workload_kind, 'profile': 'quality',
                'adapter': adapter(), 'gl_renderer': dict(adapter(), software=False), 'frames': None,
                'floor': {'limit_ms': rq.render_budget.FLOOR_MS, 'p99_ms': p99, 'verdict': 'pass'},
                'target': {'limit_ms': 8.33}}


def placeholder_bindings():
    """Keep receipt controls isolated while exercising the real script bindings."""
    return mock.patch.dict(rq.BOUND_TRAVERSAL_SCRIPTS)


def confirmed_matrix(matrix):
    """Synthetic native-confirmed universe; never changes committed evidence."""
    matrix = copy.deepcopy(matrix)
    for workload in matrix['workloads']:
        if workload['kind'] == 'fixed_view':
            if workload['pose'] is None:
                workload['pose'] = dict(POSE)
            workload['pose_provenance'] = 'native-confirmed: synthetic evidence'
    return matrix


def passing_results(matrix, renderer=RENDERER):
    """Synthetic all-pass results with a complete adapter, artifact and verdict.

    All traversal evidence uses the canonical scripts and checkpoint schedule.
    """
    results = []
    for cell in matrix_lib.cells(matrix):
        script = cell['script']
        evidence = None
        if script:
            evidence = dict(sha256=cell['script_sha256'], verified=True)
            if matrix_lib.scripted_kind(cell):
                manifest = rq.render_contract.traversal_manifest(
                    (planner.ROOT / script).read_text(encoding='utf-8'))
                evidence['checkpoint'] = checkpoint(manifest, cell['warmup_frames'])
        results.append({
            **matrix_lib.cell_metadata(cell),
            'warmup_frames': cell['warmup_frames'], 'measured_frames': cell['measured_frames'],
            'script': script, 'state': 'pass', 'reason': None, 'adapter': adapter(renderer),
            'artifact': f"cells/{cell['id']}.json", 'verdict': verdict(), 'checker_canonical': True,
            'matrix_canonical': True,
            'gl_debug': {'verified': True, 'client_sha256': 'a' * 64,
                         'verdict': {'schema': rq.GL_DEBUG_SCHEMA, 'verdict': 'pass',
                                     'installed': True, 'error_count': 0, 'malformed_count': 0}},
            'traversal': evidence,
            'client': {'kind': 'native', 'native_build': True, 'sha256_verified': True,
                        'sha256': 'a' * 64, 'build_manifest_client_sha256': 'a' * 64,
                        'reason': None}})
    return results


def index_of(results, cell_id):
    return next(index for index, result in enumerate(results) if result['id'] == cell_id)


def run_python_fixture(command, *, scripts, cwd, env, stdout, stderr, timeout,
                       check, input=b''):
    """Run only explicitly selected fixture scripts without interpreter startup.

    Keep the actual script, arguments, files and checker assertions. Callers opt
    in only when testing qualification logic; process/CLI controls still spawn.
    """
    assert len(command) >= 2
    assert rq.runner.resolve_path(command[0]) == rq.runner.resolve_path(sys.executable)
    index = 1
    while command[index] in ('-I', '-B'):
        index += 1
        assert index < len(command)
    assert Path(command[index]).resolve() in scripts
    assert stderr == subprocess.STDOUT and not check and timeout > 0
    assert env.get('FAKE_CLIENT_MODE') != 'hang'
    previous = Path.cwd()
    output = io.StringIO(newline=os.linesep)
    with mock.patch.object(sys, 'argv', command[index:]), \
            mock.patch.dict(os.environ, env, clear=True), \
            mock.patch.object(sys, 'stdin', io.TextIOWrapper(io.BytesIO(input), encoding='utf-8')), \
            contextlib.redirect_stdout(output), contextlib.redirect_stderr(output):
        try:
            os.chdir(cwd)
            try:
                runpy.run_path(command[index], run_name='__main__')
                code = 0
            except SystemExit as error:
                code = error.code
        finally:
            os.chdir(previous)
            stdout.write(output.getvalue().encode('utf-8'))
    return subprocess.CompletedProcess(command, code)


class PythonFixtureTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name).resolve()
        self.script = self.root / 'fixture.py'
        self.output = io.BytesIO()
        self.kwargs = dict(scripts={self.script}, cwd=self.root,
                           env=dict(os.environ, FIXTURE_VALUE='child', FAKE_CLIENT_MODE='ok'),
                           stdout=self.output, stderr=subprocess.STDOUT, timeout=HANG_GUARD_SECONDS,
                           check=False, input=b'input\r\n\xff')
        self.state = (Path.cwd(), dict(os.environ), sys.argv, sys.stdin, sys.stdout, sys.stderr)

    def assert_restored(self):
        self.assertEqual(Path.cwd(), self.state[0])
        self.assertEqual(dict(os.environ), self.state[1])
        for actual, previous in zip((sys.argv, sys.stdin, sys.stdout, sys.stderr), self.state[2:]):
            self.assertIs(actual, previous)

    def test_fixture_matches_subprocess_output_exit_and_restores_state(self):
        self.script.write_text(
            'import os, sys\n'
            'print(ascii((os.getcwd(), os.environ["FIXTURE_VALUE"], sys.argv[1:], '
            'sys.stdin.buffer.read())), flush=True)\n'
            'print("stderr", file=sys.stderr)\n'
            'sys.exit(int(sys.argv[-1]))\n', encoding='utf-8')
        for code in (0, 3):
            with self.subTest(code=code):
                command = [sys.executable, '-I', '-B', str(self.script), str(code)]
                kwargs = {key: value for key, value in self.kwargs.items()
                          if key not in ('scripts', 'stdout')}
                expected = subprocess.run(command, stdout=subprocess.PIPE, **kwargs)
                self.output.seek(0)
                self.output.truncate()
                actual = run_python_fixture(command, **self.kwargs)
                self.assertEqual(actual.returncode, expected.returncode)
                self.assertEqual(self.output.getvalue(), expected.stdout)
                self.assert_restored()

    def test_fixture_exception_restores_state(self):
        self.script.write_text('raise RuntimeError("fixture failure")\n', encoding='utf-8')
        with self.assertRaisesRegex(RuntimeError, 'fixture failure'):
            run_python_fixture([sys.executable, str(self.script)], **self.kwargs)
        self.assert_restored()

    def test_fixture_refuses_unknown_commands_and_process_cases(self):
        commands = ([], [sys.executable], [sys.executable, '-I', '-B'],
                    [sys.executable, str(self.root / 'unknown.py')],
                    [str(self.root / 'unknown-python'), str(self.script)])
        for command in commands:
            with self.subTest(command=command), self.assertRaises(AssertionError):
                run_python_fixture(command, **self.kwargs)
        for overrides in ({'check': True}, {'stderr': subprocess.PIPE}, {'timeout': 0},
                          {'env': dict(self.kwargs['env'], FAKE_CLIENT_MODE='hang')}):
            with self.subTest(overrides=overrides), self.assertRaises(AssertionError):
                run_python_fixture([sys.executable, str(self.script)],
                                   **dict(self.kwargs, **overrides))
        self.assert_restored()


class RunnerTestBase(unittest.TestCase):
    # Borrow class fixtures unless a test edits them or needs client-relative paths.
    local_runtime = False
    local_matrix = False
    real_checker_processes = False

    @classmethod
    def setUpClass(cls):
        super().setUpClass()
        directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(directory.cleanup)
        cls.shared = Path(directory.name).resolve()
        cls.make_runtime(cls.shared)
        (cls.shared / 'fake_client.py').write_text(FAKE_CLIENT, encoding='utf-8')
        (cls.shared / 'fake_checker.py').write_text(FAKE_CHECKER, encoding='utf-8')
        cls.shared_matrix = cls.write_matrix(cls.shared, with_poses=True)

    def setUp(self):
        def ordinary_run(command, *, receipt, evidence_parent, expected_exit=0, **kwargs):
            return subprocess.run(command, **kwargs)
        capture_patch = mock.patch.object(rq.runner.crash_capture, 'run', side_effect=ordinary_run)
        capture_patch.start()
        self.addCleanup(capture_patch.stop)
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        # Match the runner's canonical output paths when the temporary directory
        # uses a Windows short name or a macOS directory alias.
        self.tmp = Path(self.directory.name).resolve()
        self.runtime_root = self.tmp if self.local_runtime else self.shared
        if self.local_runtime:
            self.make_runtime(self.tmp)
            (self.tmp / 'fake_client.py').write_text(FAKE_CLIENT, encoding='utf-8')
            (self.tmp / 'fake_checker.py').write_text(FAKE_CHECKER, encoding='utf-8')
        self.fake_client = self.runtime_root / 'fake_client.py'
        self.fake_checker = self.runtime_root / 'fake_checker.py'
        self.out = self.tmp / 'out'
        self.matrix_path = (self.write_matrix(self.tmp, with_poses=True) if self.local_matrix
                            else self.shared_matrix)
        self.fixture_scripts = {self.fake_client, self.fake_checker,
                                Path(capture_checker.__file__).resolve(),
                                Path(rq.__file__).with_name('check_gl_debug_log.py').resolve()}
        self.real_scripts = set()
        if self.real_checker_processes:
            self.real_scripts.add(Path(capture_checker.__file__).resolve())
        self.spawn = subprocess.run

        def run_fixture(command, **kwargs):
            if any(str(script) in command for script in self.real_scripts):
                return self.spawn(command, **kwargs)
            return run_python_fixture(command, scripts=self.fixture_scripts, **kwargs)

        fixture_patch = mock.patch.object(rq.subprocess, 'run', side_effect=run_fixture)
        fixture_patch.start()
        self.addCleanup(fixture_patch.stop)

    @staticmethod
    def make_runtime(root):
        for name in rq.RUNTIME_SENTINELS:
            path = root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('fixture', encoding='utf-8')
        config = root / 'data/common/systems.json'
        config.parent.mkdir(parents=True, exist_ok=True)
        config.write_bytes((planner.ROOT / 'data/common/systems.json').read_bytes())

    @staticmethod
    def write_matrix(root, with_poses):
        matrix = json.loads(MATRIX_PATH.read_text(encoding='utf-8'))
        # This fake client has no v4 producer. Exercise the partial-matrix path explicitly.
        for entry in matrix['workloads']:
            if entry['id'] in ('cave-walk', 'edited-world-tour'):
                entry.update(script=None, script_sha256=None, blocked_by=CAVE_BLOCKED.removeprefix('blocked: '))
        if with_poses:
            for workload in matrix['workloads']:
                if workload['kind'] == 'fixed_view':
                    workload['pose'] = dict(POSE)
                    workload.pop('pose_source', None)
                    workload['pose_provenance'] = 'native-confirmed: synthetic evidence'
        path = root / 'matrix.json'
        path.write_text(json.dumps(matrix, indent=2), encoding='utf-8')
        return path

    def argv(self, *extra, matrix=None, checker=True, out=None):
        args = ['--client', str(self.fake_client), '--out-dir', str(out or self.out),
                '--matrix', str(matrix or self.matrix_path)]
        if checker:
            args += ['--checker', str(self.fake_checker)]
        return args + list(extra)

    def run_main(self, args, env=None):
        stdout, stderr = io.StringIO(), io.StringIO()
        base = {'FAKE_CLIENT_MODE': 'ok', 'FAKE_CHECKER_EXIT': '0',
                'FAKE_CHECKER_VERDICT': 'auto'}
        base.update(env or {})
        with mock.patch.dict(os.environ, base), \
                contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            code = rq.main(args)
        return code, stdout.getvalue(), stderr.getvalue()

    def load_qualification(self, out=None):
        path = (out or self.out) / 'qualification.json'
        return json.loads(path.read_text(encoding='utf-8'))

    def cell_of(self, document, cell_id):
        return next(cell for cell in document['cells'] if cell['id'] == cell_id)

    def write_build_manifest(self, client):
        configuration = {key: 'OFF' for key in rq.perf.BUILD_CONFIGURATION_FIELDS}
        configuration.update(build_type='Release', effective_flags_sha256='a' * 64)
        document = {'schema': rq.BUILD_SCHEMA,
                        'compiler': {'id': 'GNU', 'version': '14.2', 'target': 'x86_64'},
                        'configuration': configuration,
                        'system': {'name': 'fixture', 'processor': 'x86_64'},
                        'client': {'sha256': rq.runner.file_sha256(client)}}
        path = self.tmp / 'performance-build.json'
        path.write_text(json.dumps(document), encoding='utf-8')
        return path


class FixtureReuseTests(unittest.TestCase):
    def test_setup_builds_runtime_once_and_keeps_mutable_matrices_separate(self):
        class Fixtures(RunnerTestBase):
            pass

        with mock.patch.object(Fixtures, 'make_runtime', wraps=Fixtures.make_runtime) as build:
            Fixtures.setUpClass()
            self.addCleanup(Fixtures.doClassCleanups)
            first, second = Fixtures(), Fixtures()
            first.local_matrix = True
            for case in (first, second):
                case.setUp()
                self.addCleanup(case.doCleanups)
            self.assertEqual(build.call_count, 1)
        self.assertEqual(first.runtime_root, second.runtime_root)
        self.assertEqual(first.fake_client, second.fake_client)
        self.assertEqual(first.fake_checker, second.fake_checker)
        self.assertNotEqual(first.tmp, second.tmp)
        self.assertNotEqual(first.matrix_path, second.matrix_path)
        self.assertEqual(second.matrix_path, Fixtures.shared_matrix)
        with mock.patch.object(subprocess, 'Popen', side_effect=AssertionError(
                'fixture dispatch started an interpreter')) as spawn:
            result = rq.subprocess.run(
                [sys.executable, str(second.fake_client)], cwd=second.tmp,
                env={'FAKE_CLIENT_MODE': 'exit3'}, stdout=io.BytesIO(),
                stderr=subprocess.STDOUT, timeout=HANG_GUARD_SECONDS, check=False)
        self.assertEqual(result.returncode, 3)
        spawn.assert_not_called()
        original = second.matrix_path.read_bytes()
        first.matrix_path.write_bytes(b'changed')
        self.assertEqual(second.matrix_path.read_bytes(), original)


class DryRunTests(RunnerTestBase):
    def test_preset_dry_run_binds_refresh_and_leaves_settings_untouched(self):
        with mock.patch.object(rq.runner, 'run_process') as launch:
            code, _, err = self.run_main(self.argv(
                '--dry-run', '--preset', 'low', '--declare-refresh', '3440x1440=144'))
        self.assertEqual(code, 0, err)
        launch.assert_not_called()
        self.assertFalse((self.out / 'settings').exists())
        plan = rq.read_json_object(self.out / planner.PLAN_NAME)
        settings = self.out / 'settings'
        self.assertEqual(plan['settings_environment'], rq.isolated_environment(self.out, {}))
        folder = 'Luminumbra' if os.name == 'nt' else 'luminumbra'
        self.assertEqual(Path(plan['settings_overlay_path']), settings / folder / 'settings.json')
        for cell in plan['cells']:
            self.assertEqual(cell['graphics_preset'], 'low')
            self.assertEqual(cell['refresh_hz'], 144 if cell['display'] == '3440x1440' else 143)

    def test_dry_run_writes_plan_and_launches_nothing(self):
        code, out, _ = self.run_main(self.argv('--dry-run'))
        self.assertEqual(code, 0)
        self.assertEqual([path.name for path in self.out.iterdir()],
                         [planner.PLAN_NAME])
        plan = json.loads((self.out / planner.PLAN_NAME).read_text(encoding='utf-8'))
        self.assertEqual(plan['schema'], planner.PLAN_SCHEMA)
        self.assertEqual(plan['cell_count'], 36)
        self.assertEqual(plan['summary'], {'ready': 28, 'unevaluated': 8})
        for cell in plan['cells']:
            if cell['command'] is not None:
                for option in ('--runtime-root', '--save-root'):
                    self.assertEqual(cell['command'].count(option), 1)
                    self.assertTrue(Path(cell['command'][cell['command'].index(option) + 1])
                                    .is_absolute())
        self.assertIn('qualification plan: 36 cells', out)

    def test_dry_run_does_not_touch_existing_aggregate(self):
        self.out.mkdir(parents=True)
        (self.out / 'qualification.json').write_text('keep', encoding='utf-8')
        self.assertEqual(self.run_main(self.argv('--dry-run'))[0], 0)
        self.assertEqual((self.out / 'qualification.json').read_text(encoding='utf-8'),
                         'keep')


class FullMatrixTests(RunnerTestBase):
    def test_full_matrix_with_recorded_poses(self):
        code, out, _ = self.run_main(self.argv())
        self.assertEqual(code, 3)
        document = self.load_qualification()
        self.assertEqual(document['schema'], rq.SCHEMA)
        self.assertEqual(document['summary'], {'pass': 28, 'fail': 0, 'invalid': 0,
                                               'process_failed': 0, 'unevaluated': 8})
        self.assertFalse(document['partial'])
        self.assertTrue(document['harness_complete'])
        self.assertFalse(document['adapter_identical'])  # unevaluated cells have none
        self.assertTrue(document['adapter_matches_qualified'])
        self.assertFalse(document['render_floor_qualified'])
        self.assertFalse(document['expanded_qualified'])
        self.assertEqual(self.cell_of(document, 'cave-walk.quality.3840x1600')['reason'],
                         CAVE_BLOCKED)
        sources = {display['id']: display['refresh_source']
                   for display in document['displays']}
        self.assertEqual(sources, {'3840x1600': 'matrix', '3440x1440': 'undeclared'})
        self.assertIn('pass 28', out)
        self.assertTrue((self.out / 'cells' / f'{SURFACE_CELL}.verdict.json').is_file())
        systems_config = rq.runner.resolve_path(self.runtime_root / 'data/common/systems.json')
        receipts = list((self.out / 'cells').glob('*.process.json'))
        self.assertEqual(len(receipts), 28)
        for path in receipts:
            with self.subTest(receipt=path.name):
                receipt = rq.read_json_object(path)
                command = receipt['command']
                for option in ('--runtime-root', '--save-root'):
                    self.assertEqual(command.count(option), 1)
                    value = command[command.index(option) + 1]
                    self.assertTrue(Path(value).is_absolute())
                    self.assertEqual(receipt[option[2:].replace('-', '_')], value)
                self.assertEqual(Path(receipt['runtime_root']), self.runtime_root.resolve())
                save_root = Path(receipt['save_root'])
                self.assertEqual(save_root, self.out.resolve() / 'work' /
                                 path.name.removesuffix('.process.json') / 'storage')
                self.assertTrue(save_root.is_relative_to(self.out.resolve()))
                self.assertEqual(Path(receipt['cwd']), save_root.parent)
                self.assertEqual(command.count('--systems-config'), 1)
                config_arg = command[command.index('--systems-config') + 1]
                self.assertTrue(Path(config_arg).is_absolute())
                self.assertEqual(config_arg, str(systems_config))
                self.assertEqual(command.count('--declare-render-overrides'), 1)
                declaration = Path(command[command.index('--declare-render-overrides') + 1])
                self.assertEqual(json.loads(declaration.read_text(encoding='utf-8')),
                                 {'cli:--systems-config': config_arg})
                self.assertEqual(receipt['systems_config'],
                                 {'path': str(systems_config),
                                  'sha256': rq.runner.file_sha256(systems_config),
                                  'sha256_verified': True})

    def test_declared_refresh_recorded_but_unevaluated_cells_block(self):
        code, _, _ = self.run_main(self.argv('--declare-refresh', '3440x1440=60'))
        self.assertEqual(code, 3)
        document = self.load_qualification()
        self.assertEqual(document['declared_refresh'], {'3440x1440': 60})
        self.assertFalse(document['render_floor_qualified'])


class SelectionTests(RunnerTestBase):
    def test_unconfirmed_authored_poses_are_reported_without_launch(self):
        pending = self.tmp / 'pending.json'
        pending.write_text(json.dumps(pending_matrix()), encoding='utf-8')
        for workload in ('ground-settled', 'high-altitude-settled', 'cave-air-settled'):
            with self.subTest(workload=workload):
                cell_id = f'{workload}.quality.3840x1600'
                args = ['--client', str(self.fake_client), '--out-dir', str(self.out),
                        '--matrix', str(pending), '--checker', str(self.fake_checker), '--only', cell_id]
                with mock.patch.object(rq.runner, 'run_process') as launch:
                    code, _, err = self.run_main(args)
                self.assertEqual(code, 3, err)
                launch.assert_not_called()
                document = self.load_qualification()
                cell = self.cell_of(document, cell_id)
                self.assertEqual((cell['state'], cell['reason']),
                                 ('unevaluated', 'pose-native-unconfirmed'))
                self.assertIsNone(cell['artifact'])
                self.assertEqual(document['qualification_status'], 'NEEDS-NATIVE-RUN')

    local_matrix = True

    def setUp(self):
        self.local_runtime = self._testMethodName in (
            'test_bare_python_filename_resolves_from_caller_cwd',
            'test_relative_paths_resolve_from_caller_cwd')
        super().setUp()

    def test_missing_expected_traversal_digest_exits_2_without_launch(self):
        matrix = matrix_lib.load_matrix(self.matrix_path)
        entry = next(entry for entry in matrix['workloads'] if entry['id'] == 'surface-flight')
        del entry['script_sha256']
        self.matrix_path.write_text(json.dumps(matrix), encoding='utf-8')
        with mock.patch.object(rq.runner, 'run_process') as launch, \
                mock.patch.object(rq.subprocess, 'run') as checker:
            code, _, error = self.run_main(self.argv('--only', SURFACE_CELL))
        self.assertEqual(code, 2)
        self.assertIn('script_sha256', error)
        self.assertFalse(self.out.exists())
        launch.assert_not_called()
        checker.assert_not_called()

    def test_authored_pose_identity_drift_exits_2_without_launch_or_output(self):
        matrix = matrix_lib.load_matrix(MATRIX_PATH)
        workload = next(item for item in matrix['workloads'] if item['id'] == 'ground-settled')
        workload['pose_source']['sha256'] = '0' * 64
        self.matrix_path.write_text(json.dumps(matrix), encoding='utf-8')
        with mock.patch.object(rq.runner, 'run_process') as launch, \
                mock.patch.object(rq.subprocess, 'run') as checker:
            code, _, error = self.run_main(self.argv('--only', SURFACE_CELL))
        self.assertEqual(code, 2)
        self.assertIn('pose_source SHA-256 mismatch', error)
        self.assertFalse(self.out.exists())
        launch.assert_not_called()
        checker.assert_not_called()

    def test_tampered_traversal_fixture_exits_1_without_launch(self):
        source = self.tmp / 'tampered.traversal'
        source.write_bytes((planner.ROOT / rq.CANONICAL_SURFACE_SCRIPT).read_bytes() + b'\n')
        matrix = matrix_lib.load_matrix(self.matrix_path)
        entry = next(entry for entry in matrix['workloads'] if entry['id'] == 'surface-flight')
        entry['script'] = str(source)
        self.matrix_path.write_text(json.dumps(matrix), encoding='utf-8')
        with mock.patch.object(rq.runner, 'run_process') as launch, \
                mock.patch.object(rq.subprocess, 'run') as checker:
            code, _, _ = self.run_main(self.argv('--only', SURFACE_CELL))
        self.assertEqual(code, 1)
        document = self.load_qualification()
        cell = self.cell_of(document, SURFACE_CELL)
        self.assertEqual((cell['state'], cell['reason']),
                         ('invalid', 'traversal SHA-256 mismatch'))
        self.assertFalse(cell['traversal']['verified'])
        self.assertIsNone(cell['artifact'])
        self.assertFalse(document['render_floor_qualified'])
        self.assertFalse((self.out / 'work' / SURFACE_CELL / 'workload.traversal').exists())
        launch.assert_not_called()
        checker.assert_not_called()

    def test_diagnostic_traversal_uses_its_matrix_digest(self):
        source = self.tmp / 'diagnostic.traversal'
        source.write_bytes((planner.ROOT / rq.CANONICAL_SURFACE_SCRIPT).read_bytes() + b'\n')
        matrix = matrix_lib.load_matrix(self.matrix_path)
        entry = next(entry for entry in matrix['workloads'] if entry['id'] == 'surface-flight')
        entry['script'] = str(source)
        entry['script_sha256'] = rq.runner.file_sha256(source)
        self.matrix_path.write_text(json.dumps(matrix), encoding='utf-8')
        code, _, _ = self.run_main(self.argv('--only', SURFACE_CELL))
        self.assertEqual(code, 0)
        document = self.load_qualification()
        cell = self.cell_of(document, SURFACE_CELL)
        self.assertEqual(cell['state'], 'pass')
        self.assertEqual(cell['traversal'], {'sha256': entry['script_sha256'], 'verified': True})
        self.assertFalse(document['render_floor_qualified'])

    def test_traversal_snapshot_binds_content_and_survives_source_edits(self):
        source = self.tmp / rq.CANONICAL_SURFACE_SCRIPT
        source.parent.mkdir(parents=True, exist_ok=True)
        original = (planner.ROOT / rq.CANONICAL_SURFACE_SCRIPT).read_bytes()
        source.write_bytes(original)
        launch = rq.runner.run_process
        spawn = subprocess.run
        checked_scripts = []

        def run(command, **kwargs):
            if '--verdict-out' in command:
                snapshot = Path(command[command.index('--traversal') + 1])
                self.assertNotEqual(snapshot, source)
                self.assertEqual(snapshot.read_bytes(), original)
                checked_scripts.append(snapshot)
            return spawn(command, **kwargs)

        def run_process(command, **kwargs):
            snapshot = Path(command[command.index('--traversal') + 1])
            self.assertNotEqual(snapshot, source)
            self.assertEqual(snapshot.read_bytes(), original)
            source.write_bytes(original + b'\n')
            return launch(command, **kwargs)

        with mock.patch.object(rq.runner, 'run_process', side_effect=run_process), \
                mock.patch.object(rq.subprocess, 'run', side_effect=run):
            cell = rq.run_cells(matrix_lib.load_matrix(self.matrix_path),
                                client=self.fake_client, out_dir=self.out, root=self.tmp,
                                only=[SURFACE_CELL], checker=self.fake_checker,
                                matrix_canonical=True)[0]
        self.assertEqual(cell['state'], 'pass')
        self.assertEqual(cell['traversal'], {
            'sha256': rq.BOUND_TRAVERSAL_SHA256['surface-flight'], 'verified': True})
        self.assertEqual(source.read_bytes(), original + b'\n')
        self.assertEqual(checked_scripts, [self.out.resolve() / 'work' / SURFACE_CELL /
                                           'workload.traversal'])
        self.assertTrue(rq.canonical_record(cell))
        changed = rq.run_cells(matrix_lib.load_matrix(self.matrix_path),
                               client=self.fake_client, out_dir=self.out, root=self.tmp,
                               only=[SURFACE_CELL], checker=self.fake_checker,
                               matrix_canonical=True)[0]
        self.assertEqual((changed['state'], changed['reason']),
                         ('invalid', 'traversal SHA-256 mismatch'))
        self.assertFalse(rq.canonical_record(changed))

    def test_changed_traversal_snapshot_is_refused(self):
        source = self.tmp / rq.CANONICAL_SURFACE_SCRIPT
        source.parent.mkdir(parents=True, exist_ok=True)
        source.write_bytes((planner.ROOT / rq.CANONICAL_SURFACE_SCRIPT).read_bytes())
        launch = rq.runner.run_process

        def run_process(command, **kwargs):
            completed = launch(command, **kwargs)
            Path(command[command.index('--traversal') + 1]).write_bytes(b'changed')
            return completed

        with mock.patch.object(rq.runner, 'run_process', side_effect=run_process):
            cell = rq.run_cells(matrix_lib.load_matrix(self.matrix_path),
                                client=self.fake_client, out_dir=self.out, root=self.tmp,
                                only=[SURFACE_CELL], checker=self.fake_checker)[0]
        self.assertEqual((cell['state'], cell['reason']),
                         ('invalid', 'traversal changed during execution'))
        self.assertFalse(cell['traversal']['verified'])

    def test_client_and_checker_do_not_leak_resolved_windows_prefixes(self):
        windows = types.SimpleNamespace(**vars(os))
        windows.name = 'nt'
        for resolver, path in ((rq.resolve_client, self.fake_client),
                               (rq.resolve_checker, self.fake_checker)):
            for parent in (r'C:\qualification', r'UNC\server\share\qualification'):
                resolved = PureWindowsPath('\\\\?\\' + parent) / path.name
                expected = (PureWindowsPath(r'C:\qualification') / path.name
                            if parent.startswith('C:') else
                            PureWindowsPath(r'\\server\share\qualification') / path.name)
                with self.subTest(resolver=resolver.__name__, path=resolved), \
                        mock.patch.object(rq.runner, 'os', windows), \
                        mock.patch.object(Path, 'resolve', return_value=resolved):
                    self.assertEqual(resolver(str(path)), str(expected))

    def test_extended_windows_spelling_preserves_canonical_matrix_identity(self):
        matrix = matrix_lib.load_matrix(MATRIX_PATH)
        windows = types.SimpleNamespace(**vars(os))
        windows.name = 'nt'
        ordinary = PureWindowsPath(r'C:\qualification\matrix.json')
        extended = PureWindowsPath(r'\\?\C:\qualification\matrix.json')
        with mock.patch.object(rq.runner, 'os', windows), \
                mock.patch.object(Path, 'resolve', side_effect=[extended, ordinary]):
            self.assertTrue(rq.matrix_identity(matrix, self.matrix_path)['canonical'])

    def test_bare_python_filename_resolves_from_caller_cwd(self):
        previous = os.getcwd()
        os.chdir(self.tmp)
        try:
            args = self.argv('--only', SURFACE_CELL)
            args[1] = 'fake_client.py'
            code, _, _ = self.run_main(args)
        finally:
            os.chdir(previous)
        self.assertEqual(code, 0)
        cell = self.cell_of(self.load_qualification(), SURFACE_CELL)
        self.assertEqual(cell['state'], 'pass')
        receipt = rq.read_json_object(self.out / 'cells' / f'{SURFACE_CELL}.process.json')
        self.assertEqual(receipt['command'][1], str(self.fake_client.resolve()))

    def test_missing_recording_leaves_fixed_views_unrecorded(self):
        pending = self.tmp / 'pending.json'
        pending.write_text(json.dumps(pending_matrix()), encoding='utf-8')
        args = ['--client', str(self.fake_client), '--out-dir', str(self.out), '--matrix', str(pending),
                '--checker', str(self.fake_checker), '--only', FOREST_CELL]
        code, _, _ = self.run_main(args)
        self.assertEqual(code, 3)
        cell = self.cell_of(self.load_qualification(), FOREST_CELL)
        self.assertEqual((cell['state'], cell['reason']), ('unevaluated', 'pose-unrecorded'))
        self.assertFalse((self.out / 'cells' / f'{FOREST_CELL}.json').exists())

    def test_partial_recorded_pose_cell_passes_with_exit_0(self):
        code, _, _ = self.run_main(self.argv('--only', FOREST_CELL))
        self.assertEqual(code, 0)
        document = self.load_qualification()
        self.assertTrue(document['partial'])
        self.assertFalse(document['render_floor_qualified'])
        self.assertFalse(document['harness_complete'])
        self.assertEqual(document['summary']['pass'], 1)

    def test_unknown_only_id_exits_2(self):
        code, _, err = self.run_main(self.argv('--only', 'no-such.quality.3840x1600'))
        self.assertEqual(code, 2)
        self.assertIn('unknown cell id', err)
        self.assertNotIn('Traceback', err)

    def test_malformed_declare_refresh_exits_2(self):
        for value in ('3440x1440', '3440x1440=abc', '3440x1440=0', '3440x1440=1001',
                      '3440x1440=', '=60', 'nope=60', '3440x1440=60.5'):
            with self.subTest(value=value):
                code, _, err = self.run_main(self.argv('--declare-refresh', value))
                self.assertEqual(code, 2)
                self.assertIn('--declare-refresh', err)
                self.assertNotIn('Traceback', err)

    def test_declaration_over_matrix_refresh_exits_2(self):
        code, _, _ = self.run_main(self.argv('--declare-refresh', '3840x1600=60'))
        self.assertEqual(code, 2)

    def test_unwritable_out_dir_exits_2(self):
        blocker = self.tmp / 'blocker'
        blocker.write_text('not a directory', encoding='utf-8')
        code, _, err = self.run_main(self.argv(out=blocker / 'out'))
        self.assertEqual(code, 2)
        self.assertIn('cannot write', err)

    def test_out_dir_file_is_not_reported_as_held_lock(self):
        self.out.write_text('not a directory', encoding='utf-8')
        with mock.patch.object(rq, 'run_cells') as launch:
            code, _, err = self.run_main(self.argv('--only', SURFACE_CELL))
        self.assertEqual(code, 2, err)
        self.assertIn('cannot write', err)
        self.assertNotIn('output directory locked', err)
        launch.assert_not_called()
        self.assertEqual(self.out.read_text(encoding='utf-8'), 'not a directory')

    def test_mkdir_file_exists_error_is_not_reported_as_held_lock(self):
        # Windows can report an obstructing parent file as FileExistsError.
        with mock.patch.object(rq, 'os', types.SimpleNamespace(**vars(os))), \
                mock.patch.object(Path, 'mkdir', side_effect=FileExistsError('blocked parent')), \
                mock.patch.object(rq.os, 'open') as open_file, \
                mock.patch.object(rq, 'run_cells') as launch:
            code, _, err = self.run_main(self.argv('--only', SURFACE_CELL))
        self.assertEqual(code, 2, err)
        self.assertIn('cannot write', err)
        self.assertIn('blocked parent', err)
        self.assertNotIn('output directory locked', err)
        open_file.assert_not_called()
        launch.assert_not_called()
        self.assertFalse(self.out.exists())

    def test_relative_paths_resolve_from_caller_cwd(self):
        previous = os.getcwd()
        os.chdir(self.tmp)
        try:
            args = ['--client', './fake_client.py', '--out-dir', 'rel-out',
                    '--matrix', str(self.matrix_path), '--checker', './fake_checker.py',
                    '--only', SURFACE_CELL]
            code, _, _ = self.run_main(args)
        finally:
            os.chdir(previous)
        self.assertEqual(code, 0)
        out = (self.tmp / 'rel-out').resolve()
        document = json.loads((out / 'qualification.json').read_text(encoding='utf-8'))
        cell = self.cell_of(document, SURFACE_CELL)
        self.assertEqual(cell['state'], 'pass')
        self.assertEqual(cell['artifact'], f'cells/{SURFACE_CELL}.json')
        self.assertTrue((out / cell['artifact']).is_file())
        self.assertFalse(cell['checker_canonical'])
        self.assertFalse(document['render_floor_qualified'])


class ProcessFailureTests(RunnerTestBase):
    def run_surface(self, env, *extra):
        return self.run_main(self.argv('--only', SURFACE_CELL, *extra), env=env)

    def assert_cell(self, state, reason, env, *extra, code=1):
        exit_status, _, _ = self.run_surface(env, *extra)
        self.assertEqual(exit_status, code)
        cell = self.cell_of(self.load_qualification(), SURFACE_CELL)
        self.assertEqual((cell['state'], cell['reason']), (state, reason))
        return cell

    def test_checker_floor_failure_is_fail_and_exit_1(self):
        self.real_scripts.add(self.fake_checker)
        cell = self.assert_cell('fail', 'floor', {'FAKE_CHECKER_EXIT': '4'})
        self.assertEqual(cell['verdict']['floor']['verdict'], 'fail')

    def test_native_client_argv_without_hidden_window_is_refused(self):
        native = self.tmp / 'luminumbra_client_app'
        for command, refused in ((['client', '--no-audio'], True),
                                 (['client', '--no-audio', '--hidden-window'], False)):
            with self.subTest(command=command):
                if refused:
                    with self.assertRaisesRegex(rq.UsageError, '--hidden-window'):
                        rq.require_hidden_window(command)
                    with mock.patch.object(rq.runner, 'run_process') as launch, \
                            self.assertRaisesRegex(rq.UsageError, '--hidden-window'):
                        rq.run_client_process(
                            command, client=native, build_manifest=None,
                            systems_config=self.tmp / 'data/common/systems.json',
                            runtime_root=self.tmp, save_root=self.tmp / 'saves',
                            cwd=self.tmp, environment={}, log=self.tmp / 'x.log',
                            artifact=self.tmp / 'x.json', retained=self.tmp / 'r.json',
                            receipt_path=self.tmp / 'r.process.json', timeout_seconds=1)
                    launch.assert_not_called()
                else:
                    rq.require_hidden_window(command)

    def test_cell_with_native_client_argv_lacking_hidden_window_is_not_launched(self):
        native = Path(self.fake_client).parent / 'luminumbra_client_app'
        native.write_bytes(b'not a real client')
        self.addCleanup(native.unlink)
        build = matrix_lib.build_command

        def without_flag(*args, **kwargs):
            return [word for word in build(*args, **kwargs) if word != '--hidden-window']

        with mock.patch.object(matrix_lib, 'build_command', side_effect=without_flag), \
                mock.patch.object(rq.runner, 'run_process') as launch:
            cell = rq.run_cells(matrix_lib.load_matrix(self.matrix_path), client=native,
                                out_dir=self.out, root=self.tmp, only=[FOREST_CELL],
                                checker=self.fake_checker, matrix_canonical=False)[0]
        launch.assert_not_called()
        self.assertEqual((cell['state'], cell['reason'][:30]), ('process_failed', 'refusing to launch a native cl'))
        self.assertIn('--hidden-window', cell['reason'])

    def test_checker_exit_1_is_invalid(self):
        self.assert_cell('invalid', 'checker exit 1', {'FAKE_CHECKER_EXIT': '1'})

    def test_checker_exit_0_without_verdict_is_invalid(self):
        self.assert_cell('invalid', 'verdict missing/malformed',
                         {'FAKE_CHECKER_VERDICT': 'none'})

    def test_checker_exit_0_with_malformed_verdict_is_invalid(self):
        self.assert_cell('invalid', 'verdict missing/malformed',
                         {'FAKE_CHECKER_VERDICT': 'malformed'})

    def test_checker_exit_0_with_failing_verdict_is_invalid(self):
        self.assert_cell('invalid', 'verdict-disagrees-with-checker',
                         {'FAKE_CHECKER_VERDICT': 'disagree'})

    def test_client_exit_3_is_process_failed(self):
        self.real_scripts.add(self.fake_client)
        self.assert_cell('process_failed', 'exit 3', {'FAKE_CLIENT_MODE': 'exit3'})

    def test_client_without_artifact_is_process_failed(self):
        self.assert_cell('process_failed', 'capture evidence: capture not retained',
                         {'FAKE_CLIENT_MODE': 'noartifact'})

    def test_hang_times_out_and_writes_receipt(self):
        self.real_scripts.add(self.fake_client)
        self.assert_cell('process_failed', 'timed_out', {'FAKE_CLIENT_MODE': 'hang'},
                         '--timeout-seconds', '1')
        receipt = json.loads((self.out / 'cells' / f'{SURFACE_CELL}.process.json')
                             .read_text(encoding='utf-8'))
        self.assertEqual(receipt['outcome'], 'timed_out')
        self.assertEqual(receipt['timeout_seconds'], 1)

    def test_injected_timeout_writes_receipt(self):
        def timeout(command, **kwargs):
            raise subprocess.TimeoutExpired(command, kwargs['timeout'])

        with mock.patch.object(rq.runner.subprocess, 'run', side_effect=timeout):
            self.assert_cell('process_failed', 'timed_out', {}, '--timeout-seconds', '1')
        receipt = json.loads((self.out / 'cells' / f'{SURFACE_CELL}.process.json')
                             .read_text(encoding='utf-8'))
        self.assertEqual(receipt['outcome'], 'timed_out')
        self.assertEqual(receipt['timeout_seconds'], 1)

    def test_missing_client_is_spawn_failed(self):
        self.make_runtime(self.tmp)
        args = ['--client', str(self.tmp / 'missing-client'), '--out-dir', str(self.out),
                '--matrix', str(self.matrix_path), '--checker', str(self.fake_checker),
                '--only', SURFACE_CELL]
        code, _, _ = self.run_main(args)
        self.assertEqual(code, 1)
        cell = self.cell_of(self.load_qualification(), SURFACE_CELL)
        self.assertEqual(cell['state'], 'process_failed')
        self.assertTrue(cell['reason'].startswith('spawn-failed: '), cell['reason'])

    def test_wrong_adapter_fails_qualification_even_when_checker_passes(self):
        code, _, _ = self.run_surface({'FAKE_CLIENT_MODE': 'wrongadapter'})
        self.assertEqual(code, 0)
        document = self.load_qualification()
        cell = self.cell_of(document, SURFACE_CELL)
        self.assertEqual(cell['state'], 'pass')
        self.assertEqual(cell['adapter']['renderer'], 'Intel Xe')
        self.assertFalse(document['adapter_matches_qualified'])
        self.assertFalse(document['render_floor_qualified'])


class CaptureBindingTests(RunnerTestBase):
    def test_preset_capture_must_match_named_revision_and_only_profile_override(self):
        cell = next(cell for cell in matrix_lib.cells(matrix_lib.load_matrix(MATRIX_PATH))
                    if cell['id'] == SURFACE_CELL)
        graphics = dict(base_preset='high', preset_revision=5, saved_overrides={},
                        session_overrides={'render_scale': 1.0})
        data = dict(width=3840, height=1600, warmup_frames=400, profile={'name': 'quality'},
                    settings=dict(graphics_preset='high', graphics_preset_status='named',
                                  effective_render={'graphics': graphics}))
        self.assertIsNone(rq.binding_mismatch(cell, data))
        for change in (lambda d: d.pop('settings'),
                       lambda d: d['settings'].update(graphics_preset_status='detected'),
                       lambda d: d['settings'].update(graphics_preset='ultra'),
                       lambda d: d['settings']['effective_render']['graphics'].update(base_preset='low'),
                       lambda d: d['settings']['effective_render']['graphics'].update(preset_revision=3),
                       lambda d: d['settings']['effective_render']['graphics'].update(
                           saved_overrides={'render_scale': 1.0}),
                       lambda d: d['settings']['effective_render']['graphics'].update(
                           session_overrides={'render_scale': 0.67}),
                       lambda d: d['settings']['effective_render']['graphics'].update(
                           session_overrides={'render_scale': True})):
            changed = copy.deepcopy(data)
            change(changed)
            self.assertEqual(rq.binding_mismatch(cell, changed), 'graphics_preset')

    def test_wrong_profile_is_refused(self):
        self.run_main(self.argv('--only', SURFACE_CELL),
                      env={'FAKE_CLIENT_MODE': 'wrongprofile'})
        cell = self.cell_of(self.load_qualification(), SURFACE_CELL)
        self.assertEqual((cell['state'], cell['reason']),
                         ('invalid', 'capture-does-not-match-cell: profile'))

    def test_wrong_size_is_refused(self):
        self.run_main(self.argv('--only', SURFACE_CELL),
                      env={'FAKE_CLIENT_MODE': 'wrongsize'})
        cell = self.cell_of(self.load_qualification(), SURFACE_CELL)
        self.assertEqual((cell['state'], cell['reason']),
                         ('invalid', 'capture-does-not-match-cell: width'))

    def test_wrong_warmup_is_refused(self):
        self.run_main(self.argv('--only', SURFACE_CELL),
                      env={'FAKE_CLIENT_MODE': 'wrongwarmup'})
        cell = self.cell_of(self.load_qualification(), SURFACE_CELL)
        self.assertEqual((cell['state'], cell['reason']),
                         ('invalid', 'capture-does-not-match-cell: warmup_frames'))

    def test_wrong_frames_is_refused_for_fixed_view(self):
        self.run_main(self.argv('--only', FOREST_CELL),
                      env={'FAKE_CLIENT_MODE': 'wrongframes'})
        cell = self.cell_of(self.load_qualification(), FOREST_CELL)
        self.assertEqual((cell['state'], cell['reason']),
                         ('invalid', 'capture-does-not-match-cell: frames'))


class ArtifactHandlingTests(RunnerTestBase):
    def test_capture_readers_refuse_over_capacity_without_truncating(self):
        path = self.tmp / 'oversized-capture.json'
        # A small patched capacity keeps the file real on every platform; extending a
        # file to the production capacity zero-fills hundreds of MiB on Windows.
        bound = 16 * 1024
        with mock.patch.object(rq, 'MAX_CAPTURE_BYTES', bound):
            with path.open('wb') as output:
                output.write(b'{}')
                output.write(b' ' * (bound + 1 - 2))
            for reader in (rq.read_capture_bytes, rq.capture_file_sha256,
                           lambda path: rq.debug_json(path, capture=True)):
                with self.subTest(reader=reader), self.assertRaisesRegex(
                        rq.UsageError, f'capture evidence exceeds {bound} byte cap'):
                    reader(path)
            self.assertIsNone(rq.read_json_object(path, capture=True))
            self.assertEqual(path.stat().st_size, bound + 1)

    def test_capture_byte_boundary_and_growth_are_bounded(self):
        path = self.tmp / 'growing-capture.json'
        bound = 128
        payload = b'{}' + b' ' * (bound - 2)
        original_fstat = os.fstat
        with mock.patch.object(rq, 'MAX_CAPTURE_BYTES', bound):
            path.write_bytes(payload)
            self.assertEqual(rq.read_capture_bytes(path), payload)
            self.assertEqual(rq.read_json_object(path, capture=True), {})
            for phase in ('open', 'read'):
                with self.subTest(phase=phase):
                    path.write_bytes(payload)

                    def grow(descriptor):
                        info = original_fstat(descriptor)
                        with path.open('ab') as output:
                            output.write(b' ')
                        return original_fstat(descriptor) if phase == 'open' else info

                    with mock.patch.object(os, 'fstat', side_effect=grow), \
                            self.assertRaisesRegex(rq.UsageError, 'capture evidence exceeds 128 byte cap'):
                        rq.read_capture_bytes(path)

    def test_capture_readers_refuse_invalid_and_unreadable_inputs(self):
        path = self.tmp / 'invalid-capture.json'
        for payload in (b'', b'{', b'[]', b'\xff', b'{"value":1}\0ignored',
                        b'[' * 65 + b']' * 65):
            with self.subTest(payload=payload):
                path.write_bytes(payload)
                self.assertIsNone(rq.read_json_object(path, capture=True))
        path.unlink()
        self.assertIsNone(rq.read_json_object(path, capture=True))
        with self.assertRaisesRegex(rq.UsageError, 'cannot read capture evidence'):
            rq.debug_json(path, capture=True)
        path.write_bytes(b'{}')
        with mock.patch.object(os, 'open', side_effect=PermissionError('access denied')):
            with self.assertRaisesRegex(rq.UsageError, 'cannot read capture evidence.*access denied'):
                rq.read_capture_bytes(path)
            self.assertIsNone(rq.read_json_object(path, capture=True))
        for mode in (stat.S_IFDIR, stat.S_IFLNK, stat.S_IFIFO, stat.S_IFCHR):
            with self.subTest(mode=mode):
                info = types.SimpleNamespace(st_mode=mode)
                with mock.patch.object(Path, 'lstat', return_value=info), \
                        mock.patch.object(os, 'open') as opening:
                    with self.assertRaisesRegex(rq.UsageError, 'capture evidence must be a regular file'):
                        rq.read_capture_bytes(path)
                    opening.assert_not_called()
                with mock.patch.object(os, 'fstat', return_value=info):
                    with self.assertRaisesRegex(rq.UsageError, 'capture evidence must be a regular file'):
                        rq.read_capture_bytes(path)
        info = path.lstat()
        changed = types.SimpleNamespace(st_mode=info.st_mode, st_dev=info.st_dev,
                                        st_ino=info.st_ino + 1)
        with mock.patch.object(os, 'fstat', return_value=changed):
            with self.assertRaisesRegex(rq.UsageError, 'capture evidence changed while opening'):
                rq.read_capture_bytes(path)

    # Keep the depth-overflow input below the patched byte cap.
    @mock.patch.object(rq, 'MAX_FILE_BYTES', 256)
    def test_json_object_readers_share_regular_file_byte_and_depth_bounds(self):
        path = self.tmp / 'bounded-evidence.json'
        path.write_bytes(b'\xef\xbb\xbf{"value": 1}')
        self.assertEqual(rq.read_json_object(path), {'value': 1})
        for payload in (b'[]', b'', b'{', b'\xff', b'{"value":1}\0ignored',
                        b'[' * 65 + b']' * 65,
                        b'{}' + b' ' * (rq.MAX_FILE_BYTES - 1)):
            with self.subTest(size=len(payload)):
                path.write_bytes(payload)
                self.assertIsNone(rq.read_json_object(path))
        path.unlink()
        self.assertIsNone(rq.read_json_object(path))
        path.mkdir()
        self.assertIsNone(rq.read_json_object(path))

    def test_unready_cell_retires_capture_verdict_and_receipt(self):
        # Reuse the same output directory after a passing pose-recorded run.
        self.assertEqual(self.run_main(self.argv('--only', FOREST_CELL))[0], 0)
        args = self.argv('--only', FOREST_CELL, matrix=MATRIX_PATH)
        self.assertEqual(self.run_main(args)[0], 3)
        cell = self.cell_of(self.load_qualification(), FOREST_CELL)
        self.assertEqual(cell['state'], 'unevaluated')
        for key in ('artifact', 'adapter', 'verdict', 'client'):
            self.assertIsNone(cell[key])
        for suffix in ('.json', '.verdict.json', '.artifact.json', '.process.json'):
            path = self.out / 'cells' / (FOREST_CELL + suffix)
            self.assertFalse(path.exists())
            self.assertTrue(path.with_name(path.name + '.prev-1').is_file())

    def test_prior_artifact_is_moved_aside_not_overwritten(self):
        cells = self.out / 'cells'
        cells.mkdir(parents=True)
        artifact = cells / f'{SURFACE_CELL}.json'
        artifact.write_text('old capture', encoding='utf-8')
        self.assertEqual(self.run_main(self.argv('--only', SURFACE_CELL))[0], 0)
        self.assertEqual((cells / f'{SURFACE_CELL}.json.prev-1').read_text(encoding='utf-8'),
                         'old capture')
        self.assertIn('adapter', json.loads(artifact.read_text(encoding='utf-8')))
        self.assertEqual(self.run_main(self.argv('--only', SURFACE_CELL))[0], 0)
        self.assertTrue((cells / f'{SURFACE_CELL}.json.prev-2').is_file())
        self.assertFalse((cells / f'{SURFACE_CELL}.json.prev-3').exists())

    def test_prior_aggregate_is_moved_aside_before_launch(self):
        self.out.mkdir(parents=True)
        (self.out / 'qualification.json').write_text('{"render_floor_qualified": true}',
                                                     encoding='utf-8')
        self.assertEqual(self.run_main(self.argv('--only', SURFACE_CELL))[0], 0)
        self.assertEqual(
            (self.out / 'qualification.json.prev-1').read_text(encoding='utf-8'),
            '{"render_floor_qualified": true}')
        self.assertFalse(self.load_qualification()['render_floor_qualified'])

    def test_forced_exception_leaves_unqualified_error_aggregate(self):
        self.out.mkdir(parents=True)
        (self.out / 'qualification.json').write_text('old', encoding='utf-8')
        with mock.patch.object(rq, 'run_cells', side_effect=RuntimeError('boom')):
            code, _, err = self.run_main(self.argv('--only', SURFACE_CELL))
        self.assertEqual(code, 1)
        self.assertIn('boom', err)
        document = self.load_qualification()
        self.assertEqual(document['error'], 'boom')
        self.assertFalse(document['render_floor_qualified'])
        self.assertFalse(document['harness_complete'])
        self.assertFalse(document['expanded_qualified'])
        self.assertFalse((self.out / rq.LOCK_NAME).exists())
        self.assertEqual((self.out / 'qualification.json.prev-1').read_text(encoding='utf-8'),
                         'old')

    def test_lumin_variables_are_not_seen_by_client(self):
        self.real_scripts.add(self.fake_client)
        env = {'FAKE_CLIENT_MODE': 'dumpenv', 'LUMIN_GL_DEBUG': '1',
               'LUMINUMBRA_TEST_FLAG': '1'}
        self.assertEqual(self.run_main(self.argv('--only', SURFACE_CELL), env=env)[0], 0)
        artifact = json.loads((self.out / 'cells' / f'{SURFACE_CELL}.json')
                              .read_text(encoding='utf-8'))
        self.assertIs(artifact['saw_lumin_env'], False)

    def test_client_settings_are_redirected_into_out_dir(self):
        self.real_scripts.add(self.fake_client)
        env = {'FAKE_CLIENT_MODE': 'dumpenv'}
        self.assertEqual(self.run_main(self.argv('--only', SURFACE_CELL), env=env)[0], 0)
        artifact = json.loads((self.out / 'cells' / f'{SURFACE_CELL}.json')
                              .read_text(encoding='utf-8'))
        settings = (self.out / 'settings').resolve()
        self.assertTrue(settings.is_dir())
        for key in ('HOME', 'APPDATA', 'XDG_CONFIG_HOME'):
            self.assertEqual(Path(artifact['seen'][key]).resolve(), settings, key)


class VerdictReconciliationTests(RunnerTestBase):
    def test_target_must_match_selected_preset_and_measured_p99(self):
        for code in ('0', '4'):
            with self.subTest(code=code):
                self.assert_invalid({'FAKE_CHECKER_TAMPER': 'target', 'FAKE_CHECKER_EXIT': code},
                                    'verdict-does-not-match-capture: target')

    def test_preset_targets_are_inclusive_for_both_profiles(self):
        for profile in ('quality', 'performance'):
            for preset, fps, limit in (('high', 120, 8.33), ('ultra', 120, 8.33), ('low', 60, 16.67)):
                with self.subTest(profile=profile, preset=preset):
                    for p99 in (limit, limit + 0.01):
                        target = rq.render_budget.target_block(profile, 7.0, p99, preset)
                        self.assertEqual((target['target_fps'], target['limit_ms']), (fps, limit))
                        self.assertIs(target['p99_met'], p99 == limit)

    def assert_invalid(self, env, reason, cell_id=SURFACE_CELL):
        code, _, _ = self.run_main(self.argv('--only', cell_id), env=env)
        self.assertEqual(code, 1)
        cell = self.cell_of(self.load_qualification(), cell_id)
        self.assertEqual((cell['state'], cell['reason']), ('invalid', reason))

    def test_pass_verdict_with_p99_over_limit_is_invalid(self):
        self.assert_invalid({'FAKE_CHECKER_TAMPER': 'p99'},
                            'verdict-does-not-match-capture: p99_ms')

    def test_verdict_profile_mismatch_is_invalid(self):
        self.assert_invalid({'FAKE_CHECKER_TAMPER': 'profile'},
                            'verdict-does-not-match-capture: profile')

    def test_verdict_adapter_mismatch_is_invalid(self):
        self.assert_invalid({'FAKE_CHECKER_TAMPER': 'adapter'},
                            'verdict-does-not-match-capture: adapter')

    def test_verdict_frames_mismatch_is_invalid_for_fixed_view(self):
        self.assert_invalid({'FAKE_CHECKER_TAMPER': 'frames'},
                            'verdict-does-not-match-capture: frames', cell_id=FOREST_CELL)

    def test_capture_without_frame_wall_p99_is_invalid(self):
        self.assert_invalid({'FAKE_CLIENT_MODE': 'nop99'},
                            'capture-lacks-frame-wall-p99')

    def test_verdict_p99_differing_from_capture_is_invalid_when_in_range(self):
        # Capture p99 is 12.0; the verdict's 11.0 passes the limit, so only reconciliation
        # can reject it.
        self.assert_invalid({'FAKE_CHECKER_TAMPER': 'p99_low'},
                            'verdict-does-not-match-capture: p99_ms')

    def test_verdict_workload_kind_mismatch_is_invalid(self):
        self.assert_invalid({'FAKE_CHECKER_TAMPER': 'kind'},
                            'verdict-does-not-match-capture: workload_kind')

    def test_capture_workload_kind_mismatch_is_invalid(self):
        verdict_document = verdict_for(workload_kind='traversal')
        capture = {'profile': {'name': 'quality'}, 'adapter': adapter(),
                       'frames': None, 'distribution': {'frame_wall_ms': {'p99': 12.0}},
                       'workload': {'kind': 'fixed_view'}}
        reason = rq.verdict_reason(verdict_document, capture, {'kind': 'traversal'})
        self.assertEqual(reason, 'verdict-does-not-match-capture: workload_kind')

    def test_custom_checker_cannot_admit_invalid_renderer_evidence(self):
        for mode, message in (('software', 'software'), ('missingrenderer', 'missing gl_renderer')):
            with self.subTest(mode=mode):
                code, _, _ = self.run_main(self.argv('--only', SURFACE_CELL), {'FAKE_CLIENT_MODE': mode})
                self.assertEqual(code, 1)
                cell = self.cell_of(self.load_qualification(), SURFACE_CELL)
                self.assertEqual(cell['state'], 'invalid')
                self.assertIn(message, cell['reason'])

    def test_reconciled_verdict_passes(self):
        code, _, _ = self.run_main(self.argv('--only', SURFACE_CELL))
        self.assertEqual(code, 0)
        document = self.load_qualification()
        cell = self.cell_of(document, SURFACE_CELL)
        self.assertEqual(cell['state'], 'pass')
        self.assertEqual(cell['verdict']['floor']['p99_ms'], 12.0)
        self.assertFalse(document['render_floor_qualified'])


class CheckCommandTests(unittest.TestCase):
    def setUp(self):
        matrix = matrix_lib.load_matrix(MATRIX_PATH)
        for workload in matrix['workloads']:
            if workload['kind'] == 'fixed_view':
                workload['pose'] = dict(POSE)
                workload.pop('pose_source', None)
                workload['pose_provenance'] = 'native-confirmed: synthetic evidence'
        self.matrix = matrix
        self.cells = {cell['id']: cell for cell in matrix_lib.cells(matrix)}

    def command(self, cell_id):
        return rq.check_command(self.cells[cell_id], matrix=self.matrix,
                                artifact=Path('/out/cells/x.json'),
                                verdict_path=Path('/out/cells/x.verdict.json'),
                                root=planner.ROOT, python='python3',
                                checker=Path('/chk/validate.py'))

    def test_fixed_view_gets_settled_geometry_camera_and_fov_flags(self):
        command = self.command(FOREST_CELL)
        for flag in ('--require-settled', '--require-geometry', '--require-camera-chunk'):
            self.assertEqual(command.count(flag), 1)
        self.assertEqual(command[command.index('--fov') + 1], '45.0')
        self.assertEqual(command[1], str(Path('/chk/validate.py')))
        self.assert_cell_expectations(command, self.cells[FOREST_CELL])

    def test_traversal_gets_no_fixed_view_flags(self):
        command = self.command(SURFACE_CELL)
        for flag in ('--require-settled', '--require-geometry', '--require-camera-chunk',
                     '--fov'):
            self.assertNotIn(flag, command)
        self.assert_cell_expectations(command, self.cells[SURFACE_CELL])

    def assert_cell_expectations(self, command, cell):
        expected = matrix_lib.checker_command(
            cell, artifact=Path('/out/cells/x.json'),
            verdict=Path('/out/cells/x.verdict.json'),
            qualified_renderer=self.matrix['qualified_renderer'],
            root=planner.ROOT, python='python3')
        expected[1] = str(Path('/chk/validate.py'))
        self.assertEqual(command[:len(expected)], expected)
        for option in ('--enforce-floor', '--verdict-out', '--profile', '--workload-kind'):
            self.assertEqual(command.count(option), 1)
        self.assertEqual(command[command.index('--verdict-out') + 1],
                         str(Path('/out/cells/x.verdict.json')))
        for name, value in (('width', cell['width']), ('height', cell['height']),
                            ('warmup-frames', cell['warmup_frames'])):
            self.assertEqual(sum(arg.startswith(f'--{name}=') for arg in command), 1)
            self.assertIn(f'--{name}={value}', command)
        if cell['kind'] == 'fixed_view':
            self.assertEqual(sum(arg.startswith('--frames=') for arg in command), 1)
            self.assertIn(f"--frames={cell['measured_frames']}", command)
        else:
            self.assertFalse(any(arg.startswith('--frames') for arg in command))


class SettingsResetTests(RunnerTestBase):
    def test_runner_applies_each_preset_without_changing_profile_or_world(self):
        for preset, fps in (('ultra', 120), ('low', 60), ('high', 120)):
            with self.subTest(preset=preset):
                cell_id = 'surface-flight.performance.3440x1440'
                code, _, err = self.run_main(self.argv('--only', cell_id, '--preset', preset,
                                                       '--declare-refresh', '3440x1440=144'))
                self.assertEqual(code, 0, err)
                result = self.cell_of(self.load_qualification(), cell_id)
                self.assertEqual((result['graphics_preset'], result['profile'], result['display'],
                                  result['refresh_hz'], result['target_fps']),
                                 (preset, 'performance', '3440x1440', 144, fps))
                self.assertEqual(result['verdict']['target']['p99_met'], preset == 'low')
                data = rq.read_json_object(self.out / result['artifact'])
                self.assertEqual(data['settings']['graphics_preset'], preset)
                self.assertEqual(result['traversal']['sha256'],
                                 rq.BOUND_TRAVERSAL_SHA256['surface-flight'])

    def test_overlay_from_earlier_run_is_removed(self):
        overlay = self.out / 'settings' / 'overlay.cfg'
        overlay.parent.mkdir(parents=True)
        overlay.write_text('stale', encoding='utf-8')
        self.assertEqual(self.run_main(self.argv('--only', SURFACE_CELL))[0], 0)
        self.assertFalse(overlay.exists())
        overlays = list((self.out / 'settings').rglob('settings.json'))
        self.assertEqual(len(overlays), 1)
        self.assertEqual(rq.read_json_object(overlays[0]), matrix_lib.settings_overlay('high'))


class DirectoryLockTests(RunnerTestBase):
    def test_output_directory_file_is_cannot_write_before_lock_creation(self):
        self.out.write_text('not a directory', encoding='utf-8')
        with mock.patch.object(rq, 'os', types.SimpleNamespace(**vars(os))), \
                mock.patch.object(rq.os, 'open') as open_lock:
            code, _, err = self.run_main(self.argv('--only', SURFACE_CELL))
        self.assertEqual(code, 2)
        self.assertIn('cannot write', err)
        self.assertNotIn('output directory locked', err)
        open_lock.assert_not_called()
        self.assertEqual(self.out.read_text(encoding='utf-8'), 'not a directory')

    def test_lock_creation_file_exists_error_without_lock_is_cannot_write(self):
        with mock.patch.object(rq, 'os', types.SimpleNamespace(**vars(os))), \
                mock.patch.object(rq.os, 'open', side_effect=FileExistsError('cannot create')):
            code, _, err = self.run_main(self.argv('--only', SURFACE_CELL))
        self.assertEqual(code, 2)
        self.assertIn('cannot write', err)
        self.assertNotIn('output directory locked', err)
        self.assertFalse((self.out / rq.LOCK_NAME).exists())

    def test_lock_creation_permission_error_is_cannot_write(self):
        with mock.patch.object(rq, 'os', types.SimpleNamespace(**vars(os))), \
                mock.patch.object(rq.os, 'open', side_effect=PermissionError('access denied')):
            code, _, err = self.run_main(self.argv('--only', SURFACE_CELL))
        self.assertEqual(code, 2)
        self.assertIn('cannot write', err)
        self.assertNotIn('output directory locked', err)
        self.assertFalse((self.out / rq.LOCK_NAME).exists())

    def test_held_lock_refuses_without_touching_any_run_files(self):
        self.assertEqual(self.run_main(self.argv('--only', SURFACE_CELL))[0], 0)
        # Exercise resolved diagnostics even when the temp root has no short-name alias.
        lock = self.out / '..' / self.out.name / rq.LOCK_NAME
        lock.write_text('held by another worker', encoding='utf-8')
        before = {path: path.read_bytes() for path in self.out.rglob('*') if path.is_file()}
        with mock.patch.object(rq, 'run_cells') as launch:
            code, _, err = self.run_main(self.argv('--only', SURFACE_CELL,
                                                   out=self.out / '..' / self.out.name))
        self.assertEqual(code, 2)
        launch.assert_not_called()
        self.assertIn(str(lock.resolve()), err)
        self.assertIn('no automatic stale-lock reclaim', err)
        self.assertEqual(before, {path: path.read_bytes() for path in self.out.rglob('*')
                                  if path.is_file()})

    def test_lock_covers_client_checker_and_atomic_publication(self):
        original_run = rq.runner.run_process
        original_write = rq.runner.atomic_write
        observed = []

        def run_process(*args, **kwargs):
            self.assertTrue((self.out / rq.LOCK_NAME).is_file())
            code, _, _ = self.run_main(self.argv('--only', SURFACE_CELL))
            self.assertEqual(code, 2)
            observed.append('client')
            return original_run(*args, **kwargs)

        def atomic_write(path, payload):
            self.assertTrue((self.out / rq.LOCK_NAME).is_file())
            if Path(path).name == rq.QUALIFICATION_NAME:
                observed.append('aggregate')
            return original_write(path, payload)

        with mock.patch.object(rq.runner, 'run_process', side_effect=run_process), \
                mock.patch.object(rq.runner, 'atomic_write', side_effect=atomic_write):
            self.assertEqual(self.run_main(self.argv('--only', SURFACE_CELL))[0], 0)
        self.assertEqual(observed, ['client', 'aggregate'])
        self.assertFalse((self.out / rq.LOCK_NAME).exists())
        self.assertEqual(list(self.out.glob('qualification.json.*.tmp')), [])

    def test_lock_released_after_publication_failure(self):
        original = rq.runner.atomic_write

        def fail_aggregate(path, payload):
            if Path(path).name == rq.QUALIFICATION_NAME:
                raise OSError('publication failed')
            return original(path, payload)

        with mock.patch.object(rq.runner, 'atomic_write', side_effect=fail_aggregate):
            code, _, err = self.run_main(self.argv('--only', SURFACE_CELL))
        self.assertEqual(code, 2)
        self.assertIn('publication failed', err)
        self.assertFalse((self.out / rq.LOCK_NAME).exists())
        self.assertEqual(self.run_main(self.argv('--only', SURFACE_CELL))[0], 0)


class HostEvidenceTests(RunnerTestBase):
    def setUp(self):
        super().setUp()
        self.host = {'os_caption': 'Windows', 'os_version': '10.0',
                     'powershell': '7.4',
                     'gpus': [{'Name': RENDERER, 'DriverVersion': '1.2'}]}
        self.staged_host = self.tmp / 'staged-host.json'
        # Windows PowerShell 5.1 Set-Content emits a UTF-8 BOM.
        self.staged_host.write_text(json.dumps(self.host), encoding='utf-8-sig')
        self.out.mkdir()
        self.previous_qualification = b'previous qualification\n'
        self.previous_host = b'previous host\n'
        (self.out / rq.QUALIFICATION_NAME).write_bytes(self.previous_qualification)
        (self.out / 'host.json').write_bytes(self.previous_host)

    def host_argv(self, *extra, **kwargs):
        return self.argv('--host-record', str(self.staged_host), *extra, **kwargs)

    def assert_previous_pair(self):
        self.assertEqual((self.out / rq.QUALIFICATION_NAME).read_bytes(),
                         self.previous_qualification)
        self.assertEqual((self.out / 'host.json').read_bytes(), self.previous_host)
        self.assertEqual(list(self.out.glob('*.prev-*')), [])

    def assert_current_host(self):
        self.assertEqual(rq.read_json_object(self.out / 'host.json'), self.host)
        self.assertTrue(self.staged_host.exists())
        self.assertFalse((self.out / rq.LOCK_NAME).exists())

    def test_host_published_for_pass_fail_and_unevaluated_exits(self):
        cases = [(0, self.matrix_path, SURFACE_CELL, {}),
                 (1, self.matrix_path, SURFACE_CELL, {'FAKE_CHECKER_EXIT': '4'}),
                 (3, MATRIX_PATH, FOREST_CELL, {})]
        for expected, matrix, cell, env in cases:
            with self.subTest(exit_code=expected):
                (self.out / 'host.json').write_bytes(self.previous_host)
                code, _, err = self.run_main(self.host_argv('--only', cell, matrix=matrix),
                                            env=env)
                self.assertEqual(code, expected, err)
                self.assert_current_host()
                self.assertEqual(rq.exit_code(self.load_qualification()['summary']), expected)

    def test_host_published_with_fail_closed_error_record(self):
        with mock.patch.object(rq, 'run_cells', side_effect=RuntimeError('boom')):
            code, _, err = self.run_main(self.host_argv('--only', SURFACE_CELL))
        self.assertEqual(code, 1, err)
        self.assertEqual(self.load_qualification()['error'], 'boom')
        self.assert_current_host()

    def test_missing_or_invalid_host_refuses_without_changing_pair(self):
        documents = [None, [], {}, dict(self.host, os_version=''),
                     dict(self.host, powershell=7), dict(self.host, gpus=[]),
                     dict(self.host, gpus=[{'Name': RENDERER}]),
                     dict(self.host, gpus=[None]), dict(self.host, extra=float('nan'))]
        for document in documents:
            with self.subTest(document=document):
                self.staged_host.write_text(json.dumps(document), encoding='utf-8')
                with mock.patch.object(rq, 'run_cells') as launch:
                    code, _, err = self.run_main(self.host_argv('--only', SURFACE_CELL))
                self.assertEqual(code, 2, err)
                self.assertIn('--host-record', err)
                launch.assert_not_called()
                self.assert_previous_pair()
                self.assertFalse((self.out / rq.LOCK_NAME).exists())
        for content in (b'not JSON', b'\xff'):
            self.staged_host.write_bytes(content)
            self.assertEqual(self.run_main(self.host_argv('--only', SURFACE_CELL))[0], 2)
            self.assert_previous_pair()
        self.staged_host.unlink()
        self.assertEqual(self.run_main(self.host_argv('--only', SURFACE_CELL))[0], 2)
        self.assert_previous_pair()

    def test_preflight_and_lock_refusals_preserve_pair(self):
        for extra in (('--only', 'unknown-cell'), ('--timeout-seconds', '0'),
                      ('--build-manifest', str(self.tmp / 'absent.json'))):
            with self.subTest(extra=extra):
                self.assertEqual(self.run_main(self.host_argv(*extra))[0], 2)
                self.assert_previous_pair()
        lock = self.out / rq.LOCK_NAME
        lock.write_text('held', encoding='utf-8')
        with mock.patch.object(rq, 'run_cells') as launch:
            self.assertEqual(self.run_main(self.host_argv('--only', SURFACE_CELL))[0], 2)
        launch.assert_not_called()
        self.assert_previous_pair()
        self.assertEqual(lock.read_text(encoding='utf-8'), 'held')

    def test_dry_run_preserves_pair_and_publishes_separate_host(self):
        with mock.patch.object(rq, 'run_cells') as launch:
            code, _, err = self.run_main(self.host_argv(
                '--dry-run', '--runtime-root', str(self.tmp / 'missing-runtime')))
        self.assertEqual(code, 2, err)
        self.assertIn('runtime root missing', err)
        launch.assert_not_called()
        self.assert_previous_pair()
        self.assertFalse((self.out / 'host-dryrun.json').exists())
        self.assertFalse((self.out / rq.LOCK_NAME).exists())
        with mock.patch.object(rq, 'run_cells') as launch:
            self.assertEqual(self.run_main(self.host_argv('--dry-run'))[0], 0)
        launch.assert_not_called()
        self.assert_previous_pair()
        self.assertEqual(rq.read_json_object(self.out / 'host-dryrun.json'), self.host)

    def test_both_records_publish_under_lock_and_competing_run_refuses(self):
        original_write = rq.runner.atomic_write
        observed = []

        def write(path, payload):
            if path.name in ('host.json', rq.QUALIFICATION_NAME):
                self.assertTrue((self.out / rq.LOCK_NAME).is_file())
                before = {p.name: p.read_bytes() for p in self.out.iterdir() if p.is_file()}
                with mock.patch.object(rq, 'run_cells') as launch:
                    code, _, err = self.run_main(self.host_argv('--only', SURFACE_CELL))
                self.assertEqual(code, 2, err)
                launch.assert_not_called()
                self.assertEqual(before, {p.name: p.read_bytes() for p in self.out.iterdir()
                                          if p.is_file()})
                observed.append(path.name)
            return original_write(path, payload)

        for fail_closed in (False, True):
            with self.subTest(fail_closed=fail_closed):
                observed.clear()
                with contextlib.ExitStack() as stack:
                    stack.enter_context(mock.patch.object(rq.runner, 'atomic_write',
                                                           side_effect=write))
                    if fail_closed:
                        stack.enter_context(mock.patch.object(rq, 'run_cells',
                                                               side_effect=RuntimeError('boom')))
                    code, _, err = self.run_main(self.host_argv('--only', SURFACE_CELL))
                self.assertEqual(code, 1 if fail_closed else 0, err)
                self.assertEqual(observed, ['host.json', rq.QUALIFICATION_NAME])
                self.assert_current_host()
                self.assertEqual(list(self.out.glob('*.tmp')), [])

    def test_execution_uses_validated_host_snapshot(self):
        original_run = rq.run_cells

        def run(*args, **kwargs):
            self.staged_host.write_text('changed after validation', encoding='utf-8')
            return original_run(*args, **kwargs)

        with mock.patch.object(rq, 'run_cells', side_effect=run):
            self.assertEqual(self.run_main(self.host_argv('--only', SURFACE_CELL))[0], 0)
        self.assert_current_host()

    def test_publication_failures_do_not_leave_new_host_without_aggregate(self):
        original_write = rq.runner.atomic_write
        for failing in ('host.json', rq.QUALIFICATION_NAME):
            for prior_host in (False, True):
                with self.subTest(failing=failing, prior_host=prior_host):
                    host_path = self.out / 'host.json'
                    if prior_host:
                        host_path.write_bytes(self.previous_host)
                    else:
                        host_path.unlink(missing_ok=True)

                    def write(path, payload):
                        self.assertTrue((self.out / rq.LOCK_NAME).is_file())
                        if path.name == failing:
                            raise OSError('publication failed')
                        return original_write(path, payload)

                    with mock.patch.object(rq.runner, 'atomic_write', side_effect=write):
                        code, _, err = self.run_main(self.host_argv('--only', SURFACE_CELL))
                    self.assertEqual(code, 2, err)
                    self.assertIn('publication failed', err)
                    self.assertFalse((self.out / rq.LOCK_NAME).exists())
                    self.assertFalse((self.out / rq.QUALIFICATION_NAME).exists())
                    if prior_host:
                        self.assertEqual(host_path.read_bytes(), self.previous_host)
                    else:
                        self.assertFalse(host_path.exists())

    def test_hostless_publications_retire_host_under_lock(self):
        original_write = rq.runner.atomic_write
        host_path = self.out / 'host.json'
        observed = []

        def write(path, payload):
            if path.name == rq.QUALIFICATION_NAME:
                self.assertTrue((self.out / rq.LOCK_NAME).is_file())
                self.assertFalse(host_path.exists())
                with mock.patch.object(rq, 'run_cells') as launch:
                    self.assertEqual(self.run_main(self.argv('--only', SURFACE_CELL))[0], 2)
                launch.assert_not_called()
                observed.append(path.name)
            return original_write(path, payload)

        cases = [(0, self.matrix_path, SURFACE_CELL, {}, False),
                 (1, self.matrix_path, SURFACE_CELL, {'FAKE_CHECKER_EXIT': '4'}, False),
                 (3, MATRIX_PATH, FOREST_CELL, {}, False),
                 (1, self.matrix_path, SURFACE_CELL, {}, True)]
        for expected, matrix, cell, env, fail_closed in cases:
            with self.subTest(exit_code=expected, fail_closed=fail_closed):
                host_path.write_bytes(self.previous_host)
                observed.clear()
                with contextlib.ExitStack() as stack:
                    stack.enter_context(mock.patch.object(rq.runner, 'atomic_write',
                                                           side_effect=write))
                    if fail_closed:
                        stack.enter_context(mock.patch.object(rq, 'run_cells',
                                                               side_effect=RuntimeError('boom')))
                    code, _, err = self.run_main(self.argv('--only', cell, matrix=matrix), env)
                self.assertEqual(code, expected, err)
                self.assertEqual(observed, [rq.QUALIFICATION_NAME])
                self.assertFalse(host_path.exists())
                self.assertFalse((self.out / rq.LOCK_NAME).exists())

    def test_hostless_publication_failure_restores_host_under_lock(self):
        original_write = rq.runner.atomic_write
        host_path = self.out / 'host.json'
        observed = []

        def write(path, payload):
            self.assertTrue((self.out / rq.LOCK_NAME).is_file())
            if path.name == rq.QUALIFICATION_NAME:
                self.assertFalse(host_path.exists())
                observed.append('aggregate')
                raise OSError('publication failed')
            if path == host_path:
                self.assertFalse(host_path.exists())
                self.assertEqual(payload, self.previous_host)
                observed.append('restore')
            result = original_write(path, payload)
            if same_path(path, host_path):
                self.assertTrue((self.out / rq.LOCK_NAME).is_file())
                self.assertEqual(host_path.read_bytes(), self.previous_host)
                with mock.patch.object(rq, 'run_cells') as launch:
                    code, _, err = self.run_main(self.argv('--only', SURFACE_CELL))
                self.assertEqual(code, 2, err)
                launch.assert_not_called()
            return result

        with mock.patch.object(rq.runner, 'atomic_write', side_effect=write):
            code, _, err = self.run_main(self.argv('--only', SURFACE_CELL,
                                                   out=self.out / '..' / self.out.name))
        self.assertEqual(code, 2, err)
        self.assertEqual(observed, ['aggregate', 'restore'])
        self.assertEqual(host_path.read_bytes(), self.previous_host)
        self.assertFalse((self.out / rq.LOCK_NAME).exists())

    def test_deep_host_json_refuses_before_decode_or_execution(self):
        prefix = json.dumps(self.host)[:-1] + ', "extra": '
        for opening, closing in (('[', ']'), ('{"nested":', '}')):
            with self.subTest(opening=opening):
                self.staged_host.write_text(prefix + opening * 2000 + '0'
                                            + closing * 2000 + '}', encoding='utf-8')
                original_loads = rq.json.loads

                def loads(payload, *args, **kwargs):
                    self.assertNotIn('"extra"', str(payload))
                    return original_loads(payload, *args, **kwargs)

                with mock.patch.object(rq.json, 'loads', side_effect=loads), \
                        mock.patch.object(rq, 'run_cells') as launch:
                    code, _, err = self.run_main(self.host_argv('--only', SURFACE_CELL))
                self.assertEqual(code, 2, err)
                self.assertIn('depth', err)
                launch.assert_not_called()
                self.assert_previous_pair()
                self.assertFalse((self.out / rq.LOCK_NAME).exists())

    @mock.patch.object(rq, 'MAX_FILE_BYTES', 1024)
    def test_oversized_staged_host_refuses_without_modifying_pair(self):
        content = json.dumps(self.host).encode('utf-8')
        self.staged_host.write_bytes(content + b' ' * (rq.MAX_FILE_BYTES + 1 - len(content)))
        with mock.patch.object(rq, 'run_cells') as launch:
            code, _, err = self.run_main(self.host_argv('--only', SURFACE_CELL))
        self.assertEqual(code, 2, err)
        self.assertIn('byte cap', err)
        launch.assert_not_called()
        self.assert_previous_pair()

    def test_host_json_depth_boundary_and_escaped_brackets(self):
        prefix = json.dumps(self.host)[:-1] + ', "extra": '
        for depth in (rq.MAX_HOST_JSON_DEPTH, rq.MAX_HOST_JSON_DEPTH + 1):
            with self.subTest(depth=depth):
                # The host object itself accounts for one container level.
                self.staged_host.write_text(prefix + '[' * (depth - 1) + '0'
                                            + ']' * (depth - 1) + '}', encoding='utf-8')
                if depth == rq.MAX_HOST_JSON_DEPTH:
                    self.assertIsNotNone(rq.load_host_record(self.staged_host))
                else:
                    with self.assertRaisesRegex(rq.UsageError, 'depth'):
                        rq.load_host_record(self.staged_host)
        note = ('[{' * 2000) + '"escaped quote" \\ ' + ('}]' * 2000)
        self.host['extra'] = note
        self.staged_host.write_text(json.dumps(self.host), encoding='utf-8-sig')
        self.assertEqual(json.loads(rq.load_host_record(self.staged_host)), self.host)

    # Ordinary process receipts must also fit this shared host/receipt bound.
    @mock.patch.object(rq, 'MAX_FILE_BYTES', 16384)
    def test_host_reads_accept_exact_byte_cap(self):
        content = json.dumps(self.host).encode('utf-8')
        payload = content + b' ' * (rq.MAX_FILE_BYTES - len(content))
        self.staged_host.write_bytes(payload)
        self.assertEqual(json.loads(rq.load_host_record(self.staged_host)), self.host)
        host_path = self.out / 'host.json'
        host_path.write_bytes(payload)
        code, _, err = self.run_main(self.host_argv('--only', SURFACE_CELL))
        self.assertEqual(code, 0, err)
        self.assert_current_host()

    @mock.patch.object(rq, 'MAX_FILE_BYTES', 16384)
    def test_non_ascii_host_near_cap_publishes_and_round_trips(self):
        self.host['extra'] = ''
        empty = json.dumps(self.host, ensure_ascii=False, separators=(',', ':')).encode('utf-8')
        self.host['extra'] = 'é' * ((rq.MAX_FILE_BYTES - len(empty) - 1) // 2)
        content = json.dumps(self.host, ensure_ascii=False, separators=(',', ':')).encode('utf-8')
        self.staged_host.write_bytes(content)
        self.assertLessEqual(len(content), rq.MAX_FILE_BYTES)
        self.assertGreaterEqual(len(content), rq.MAX_FILE_BYTES - 2)
        code, _, err = self.run_main(self.host_argv('--only', SURFACE_CELL))
        self.assertEqual(code, 0, err)
        host_path = self.out / 'host.json'
        published = host_path.read_bytes()
        self.assertLessEqual(len(published), rq.MAX_FILE_BYTES)
        self.assertIn('é'.encode('utf-8'), published)
        self.assert_current_host()
        # Use the published record as both staged input and the previous host.
        code, _, err = self.run_main(self.argv('--host-record', str(host_path),
                                               '--only', SURFACE_CELL))
        self.assertEqual(code, 0, err)
        self.assert_current_host()
        self.assertEqual(host_path.read_bytes(), published)
        code, _, err = self.run_main(self.argv('--only', SURFACE_CELL))
        self.assertEqual(code, 0, err)
        self.assertFalse(host_path.exists())

    @mock.patch.object(rq, 'MAX_FILE_BYTES', 1024)
    def test_serialized_host_over_cap_refuses_before_execution(self):
        self.host['extra'] = ''
        empty = json.dumps(self.host, separators=(',', ':')).encode('utf-8')
        self.host['extra'] = 'x' * (rq.MAX_FILE_BYTES - len(empty))
        content = json.dumps(self.host, separators=(',', ':')).encode('utf-8')
        self.assertEqual(len(content), rq.MAX_FILE_BYTES)
        self.staged_host.write_bytes(content)
        # The terminating newline makes the published record exceed the cap.
        with mock.patch.object(rq, 'run_cells') as launch:
            code, _, err = self.run_main(self.host_argv('--only', SURFACE_CELL))
        self.assertEqual(code, 2, err)
        self.assertIn('byte cap', err)
        launch.assert_not_called()
        self.assert_previous_pair()
        self.assertFalse((self.out / rq.LOCK_NAME).exists())

    @mock.patch.object(rq, 'MAX_FILE_BYTES', 1024)
    def test_host_growth_after_stat_is_bounded(self):
        original_fstat = os.fstat
        for candidate in (self.staged_host, self.out / 'host.json'):
            with self.subTest(candidate=candidate.name):
                candidate.write_text(json.dumps(self.host), encoding='utf-8')
                identity = candidate.stat()

                def fstat(descriptor):
                    info = original_fstat(descriptor)
                    if (info.st_dev, info.st_ino) == (identity.st_dev, identity.st_ino):
                        with candidate.open('ab') as output:
                            output.write(b' ' * (rq.MAX_FILE_BYTES + 1 - info.st_size))
                    return info

                with mock.patch.object(os, 'fstat', side_effect=fstat), \
                        mock.patch.object(rq, 'run_cells') as launch:
                    code, _, err = self.run_main(self.host_argv('--only', SURFACE_CELL))
                self.assertEqual(code, 2, err)
                self.assertIn('byte cap', err)
                launch.assert_not_called()
                self.assertEqual((self.out / rq.QUALIFICATION_NAME).read_bytes(),
                                 self.previous_qualification)
                self.assertFalse((self.out / rq.LOCK_NAME).exists())
                candidate.write_text(json.dumps(self.host), encoding='utf-8')

    @mock.patch.object(rq, 'MAX_FILE_BYTES', 1024)
    def test_oversized_previous_host_refuses_hostful_and_hostless_runs(self):
        host_path = self.out / 'host.json'
        with host_path.open('wb') as output:
            output.truncate(rq.MAX_FILE_BYTES + 1)
        for hostful in (False, True):
            with self.subTest(hostful=hostful):
                argv = self.host_argv if hostful else self.argv
                with mock.patch.object(rq, 'run_cells') as launch:
                    code, _, err = self.run_main(argv('--only', SURFACE_CELL))
                self.assertEqual(code, 2, err)
                self.assertIn('byte cap', err)
                launch.assert_not_called()
                self.assertEqual(host_path.stat().st_size, rq.MAX_FILE_BYTES + 1)
                self.assertEqual((self.out / rq.QUALIFICATION_NAME).read_bytes(),
                                 self.previous_qualification)
                self.assertEqual(list(self.out.glob('*.prev-*')), [])
                self.assertFalse((self.out / rq.LOCK_NAME).exists())

    def test_nonregular_hosts_refuse_before_open_or_execution(self):
        original_lstat = Path.lstat
        original_open = Path.open
        original_os_open = os.open
        for candidate in (self.staged_host, self.out / 'host.json'):
            for mode in (stat.S_IFLNK, stat.S_IFDIR, stat.S_IFCHR, stat.S_IFIFO):
                for hostful in ((True,) if candidate == self.staged_host else (False, True)):
                    with self.subTest(candidate=candidate.name, mode=mode, hostful=hostful):
                        # Model filesystem types without symlink or device privileges.
                        inspected = []

                        def lstat(path, *args, **kwargs):
                            if path == candidate:
                                inspected.append(path)
                                return mock.Mock(st_mode=mode | 0o600)
                            return original_lstat(path, *args, **kwargs)

                        def open_file(path, *args, **kwargs):
                            self.assertNotEqual(path, candidate)
                            return original_open(path, *args, **kwargs)

                        def os_open(path, *args, **kwargs):
                            self.assertNotEqual(Path(path), candidate)
                            return original_os_open(path, *args, **kwargs)

                        argv = self.host_argv if hostful else self.argv
                        with mock.patch.object(Path, 'lstat', lstat), \
                                mock.patch.object(Path, 'open', open_file), \
                                mock.patch.object(rq.os, 'open', os_open), \
                                mock.patch.object(rq, 'run_cells') as launch:
                            code, _, err = self.run_main(argv(
                                '--only', SURFACE_CELL, out=self.out / '..' / self.out.name))
                        self.assertEqual(code, 2, err)
                        self.assertIn('regular file', err)
                        self.assertEqual(inspected, [candidate])
                        launch.assert_not_called()
                        self.assert_previous_pair()
                        self.assertFalse((self.out / rq.LOCK_NAME).exists())


class RuntimeRootTests(RunnerTestBase):
    local_runtime = True

    def test_package_root_is_independent_of_output_and_working_directory(self):
        package = self.tmp / 'package'
        self.make_runtime(package)
        client = package / 'bin/client.py'
        client.parent.mkdir()
        client.write_text(FAKE_CLIENT, encoding='utf-8')
        self.fixture_scripts.add(client.resolve())
        checkout = self.tmp / 'checkout'
        self.make_runtime(checkout)
        previous = Path.cwd()
        try:
            os.chdir(checkout)
            for out in (self.tmp / 'external-output', checkout / 'build/qualification-native'):
                with self.subTest(out=out):
                    args = self.argv('--only', SURFACE_CELL, out=out)
                    args[1] = str(client)
                    code, _, _ = self.run_main(args)
                    self.assertEqual(code, 0)
                    receipt = rq.read_json_object(out / 'cells' / f'{SURFACE_CELL}.process.json')
                    self.assertEqual(Path(receipt['runtime_root']), package.resolve())
                    self.assertEqual(Path(receipt['systems_config']['path']),
                                     package.resolve() / 'data/common/systems.json')
                    self.assertEqual(Path(receipt['save_root']),
                                     out.resolve() / 'work' / SURFACE_CELL / 'storage')
                    self.assertEqual(Path(receipt['cwd']),
                                     out.resolve() / 'work' / SURFACE_CELL)
        finally:
            os.chdir(previous)

    def test_explicit_runtime_root_is_used_without_ancestor_fallback(self):
        runtime = self.tmp / 'explicit-runtime'
        self.make_runtime(runtime)
        for option in (['--runtime-root', str(runtime)], [f'--runtime-root={runtime}']):
            with self.subTest(option=option):
                code, _, _ = self.run_main(self.argv('--only', SURFACE_CELL, *option))
                self.assertEqual(code, 0)
                receipt = rq.read_json_object(self.out / 'cells' / f'{SURFACE_CELL}.process.json')
                self.assertEqual(receipt['runtime_root'], str(runtime.resolve()))
                self.assertEqual(receipt['systems_config']['path'],
                                 str(runtime.resolve() / 'data/common/systems.json'))
        for root in (Path('relative'), self.tmp / 'missing-runtime', self.tmp / 'incomplete'):
            with self.subTest(root=root), \
                    mock.patch.object(rq.runner, 'run_process') as launch:
                code, _, _ = self.run_main(self.argv('--only', SURFACE_CELL,
                                                      '--runtime-root', str(root)))
                self.assertEqual(code, 1)
                self.assertFalse(self.load_qualification()['render_floor_qualified'])
                self.assertIn('runtime', self.load_qualification()['error'])
                launch.assert_not_called()

    def test_missing_runtime_files_refuse_without_ancestor_fallback(self):
        for name in rq.RUNTIME_SENTINELS:
            path = self.tmp / name
            original = path.read_bytes()
            path.unlink()
            try:
                with self.subTest(name=name), \
                        mock.patch.object(rq.runner, 'run_process') as launch:
                    code, _, _ = self.run_main(self.argv('--only', SURFACE_CELL,
                                                          '--runtime-root', str(self.tmp)))
                    self.assertEqual(code, 1)
                    self.assertIn('runtime root missing', self.load_qualification()['error'])
                    self.assertFalse(self.load_qualification()['render_floor_qualified'])
                    launch.assert_not_called()
            finally:
                path.write_bytes(original)

    def test_discovery_does_not_fall_back_to_working_directory(self):
        with mock.patch.object(rq.runner, 'run_process') as launch:
            args = self.argv('--only', SURFACE_CELL)
            args[1] = sys.executable
            code, _, _ = self.run_main(args)
        self.assertEqual(code, 1)
        self.assertIn('runtime root missing', self.load_qualification()['error'])
        self.assertFalse(self.load_qualification()['render_floor_qualified'])
        launch.assert_not_called()


class SystemsConfigTests(RunnerTestBase):
    local_runtime = True

    def setUp(self):
        super().setUp()
        (self.tmp / 'data/common/systems.json').unlink()

    def run_fixed_view(self):
        return rq.run_cells(matrix_lib.load_matrix(self.matrix_path), client=self.fake_client,
                            out_dir=self.out, root=self.tmp, only=[FOREST_CELL],
                            checker=self.fake_checker, matrix_canonical=False)[0]

    def test_missing_config_prevents_launch(self):
        with mock.patch.object(rq.runner, 'run_process',
                               return_value=(subprocess.CompletedProcess([], 0), [])) as launch:
            cell = self.run_fixed_view()
        launch.assert_not_called()
        self.assertEqual(cell['state'], 'process_failed')
        self.assertIn('systems.json', cell['reason'])
        self.assertIsNone(cell['artifact'])
        self.assertFalse((self.out / 'cells' / f'{FOREST_CELL}.check.log').exists())

    def test_changed_or_removed_config_is_refused(self):
        systems_config = self.tmp / 'data/common/systems.json'
        systems_config.parent.mkdir(parents=True, exist_ok=True)
        original = rq.runner.subprocess.run
        for change in ('replace', 'remove'):
            with self.subTest(change=change):
                systems_config.write_text('{}', encoding='utf-8')
                before = rq.runner.file_sha256(systems_config)

                def run_process(*args, **kwargs):
                    result = original(*args, **kwargs)
                    if change == 'replace':
                        systems_config.write_text('{"render": {}}', encoding='utf-8')
                    else:
                        systems_config.unlink()
                    return result

                with mock.patch.object(rq.runner.subprocess, 'run', side_effect=run_process):
                    cell = self.run_fixed_view()
                self.assertEqual(cell['state'], 'process_failed')
                self.assertIn('systems configuration SHA-256 changed', cell['reason'])
                receipt = rq.read_json_object(self.out / 'cells' / f'{FOREST_CELL}.process.json')
                self.assertEqual(receipt['systems_config'],
                                 {'path': str(rq.runner.resolve_path(systems_config)),
                                  'sha256': before, 'sha256_verified': False})
                self.assertFalse((self.out / 'cells' / f'{FOREST_CELL}.check.log').exists())


class ClientIdentityTests(RunnerTestBase):
    local_runtime = True

    def receipt(self):
        return rq.read_json_object(self.out / 'cells' / f'{SURFACE_CELL}.process.json')

    def test_client_receipt_finalization_holds_all_process_output_locks(self):
        cells = self.out / 'cells'
        cells.mkdir(parents=True)
        artifact = self.tmp / 'capture.json'
        retained = cells / 'capture.artifact.json'
        receipt_path = cells / 'capture.process.json'
        log = self.tmp / 'client.log'
        outputs = (artifact, retained, receipt_path, log)
        kwargs = dict(cwd=self.tmp, environment=os.environ.copy(), log=log,
                      artifact=artifact, retained=retained, receipt_path=receipt_path)
        original_write = rq.runner.atomic_write
        publications = []

        def snapshot():
            return {path: path.read_bytes() if path.exists() else None for path in outputs}

        def publish(path, payload):
            if path == receipt_path and 'client' in json.loads(payload):
                before = snapshot()
                for output in outputs:
                    with self.assertRaises(FileExistsError):
                        with rq.runner._output_locks((output,)):
                            self.fail('process output unlocked during client finalization')
                with self.assertRaises(FileExistsError):
                    rq.runner.run_process([sys.executable], **kwargs)
                self.assertEqual(snapshot(), before)
                publications.append(json.loads(payload)['outcome'])
            return original_write(path, payload)

        def run():
            return rq.run_client_process(
                [sys.executable], client=self.fake_client, build_manifest=None,
                systems_config=self.tmp / 'data/common/systems.json',
                runtime_root=self.tmp, save_root=self.tmp / 'saves', **kwargs)

        for outcome in ('returned', 'timed_out', 'spawn_error'):
            error = (subprocess.TimeoutExpired([sys.executable], 180) if outcome == 'timed_out'
                     else OSError('fixture launch refused'))

            def launch(command, **spawn_kwargs):
                artifact.write_bytes(b'{}')
                if outcome != 'returned':
                    raise error
                return subprocess.CompletedProcess(command, 0)

            with self.subTest(outcome=outcome), \
                    mock.patch.object(rq.runner, 'atomic_write', side_effect=publish), \
                    mock.patch.object(rq.runner.subprocess, 'run', side_effect=launch), \
                    contextlib.redirect_stderr(io.StringIO()):
                if outcome == 'returned':
                    completed, errors, identity = run()
                    self.assertEqual(completed.returncode, 0)
                    self.assertEqual(errors, [])
                    self.assertTrue(identity['sha256_verified'])
                else:
                    with self.assertRaises(type(error)) as caught:
                        run()
                    self.assertIs(caught.exception, error)
                receipt = rq.read_json_object(receipt_path)
                self.assertEqual(receipt['outcome'], outcome)
                self.assertTrue(receipt['client']['sha256_verified'])
                self.assertTrue(receipt['systems_config']['sha256_verified'])
                with rq.runner._output_locks(outputs):
                    before = snapshot()
                    with self.assertRaises(FileExistsError):
                        run()
                    self.assertEqual(snapshot(), before)
        self.assertEqual(publications, ['returned', 'timed_out', 'spawn_error'])

    def test_unverified_interpreter_identity_is_refused(self):
        original = rq.runner.run_process
        for status in ('changed', 'pending', None):
            for clear_hash in (False, True):
                with self.subTest(status=status, clear_hash=clear_hash):
                    def run_process(*args, **kwargs):
                        result = original(*args, **kwargs)
                        receipt = rq.read_json_object(kwargs['receipt_path'])
                        receipt['binary_identity_status'] = status
                        if clear_hash:
                            receipt['binary_sha256'] = None
                        kwargs['receipt_path'].write_text(json.dumps(receipt), encoding='utf-8')
                        return result

                    with mock.patch.object(rq.runner, 'run_process', side_effect=run_process):
                        code, _, _ = self.run_main(self.argv('--only', SURFACE_CELL))
                    self.assertEqual(code, 1)
                    cell = self.load_qualification()['cells'][0]
                    self.assertEqual(cell['state'], 'process_failed')
                    self.assertEqual(cell['reason'], 'capture evidence: process receipt unsuccessful')
                    self.assertIsNone(cell['artifact'])
                    self.assertFalse((self.out / 'cells' / f'{SURFACE_CELL}.check.log').exists())

    def test_script_receipt_hashes_client_separately_from_interpreter(self):
        self.real_scripts.add(self.fake_client)
        self.assertEqual(self.run_main(self.argv('--only', SURFACE_CELL))[0], 0)
        receipt = self.receipt()
        self.assertEqual(receipt['binary_sha256'], rq.runner.file_sha256(sys.executable))
        self.assertEqual(receipt['client']['sha256'], rq.runner.file_sha256(self.fake_client))
        self.assertNotEqual(receipt['client']['sha256'], receipt['binary_sha256'])
        self.assertTrue(receipt['client']['sha256_verified'])
        self.assertFalse(receipt['client']['native_build'])
        self.assertEqual(receipt['capture_path'], f'cells/{SURFACE_CELL}.artifact.json')
        document = self.load_qualification()
        self.assertFalse(document['render_floor_qualified'])
        self.assertIn('client_not_native_build', document['render_floor_qualified_reasons'])

    def test_client_code_changed_during_execution_is_refused(self):
        self.real_scripts.add(self.fake_client)
        before = rq.runner.file_sha256(self.fake_client)
        code, _, _ = self.run_main(self.argv('--only', SURFACE_CELL),
                                   env={'FAKE_CLIENT_MODE': 'selfchange'})
        self.assertEqual(code, 1)
        receipt = self.receipt()
        self.assertEqual(receipt['client']['sha256'], before)
        self.assertFalse(receipt['client']['sha256_verified'])
        self.assertNotEqual(before, rq.runner.file_sha256(self.fake_client))
        self.assertIn('client SHA-256', self.load_qualification()['cells'][0]['reason'])
        self.assertEqual((self.shared / 'fake_client.py').read_text(encoding='utf-8'), FAKE_CLIENT)


class MatrixIdentityTests(RunnerTestBase):
    local_matrix = True

    def test_identical_copy_of_committed_matrix_is_still_custom(self):
        self.matrix_path.write_bytes(MATRIX_PATH.read_bytes())
        self.assertEqual(self.run_main(self.argv('--only', SURFACE_CELL))[0], 0)
        document = self.load_qualification()
        self.assertEqual(document['matrix']['sha256'], document['matrix']['canonical_sha256'])
        self.assertFalse(document['matrix']['canonical'])
        self.assertTrue(all(not cell['matrix_canonical'] for cell in document['cells']))
        self.assertFalse(document['render_floor_qualified'])
        self.assertIn('non_canonical_matrix', document['render_floor_qualified_reasons'])

    def test_custom_pose_matrix_marks_every_cell_noncanonical(self):
        code, _, _ = self.run_main(self.argv())
        self.assertEqual(code, 3)
        document = self.load_qualification()
        self.assertNotEqual(document['matrix']['sha256'],
                            document['matrix']['canonical_sha256'])
        self.assertTrue(all(not cell['matrix_canonical'] for cell in document['cells']))
        self.assertIn('non_canonical_matrix', document['render_floor_qualified_reasons'])

    def test_default_matrix_hash_is_computed_from_repo_file(self):
        identity = rq.matrix_identity(matrix_lib.load_matrix(MATRIX_PATH))
        self.assertTrue(identity['canonical'])
        self.assertEqual(identity['sha256'], identity['canonical_sha256'])


class RealCheckerTests(RunnerTestBase):
    real_checker_processes = True

    @classmethod
    def setUpClass(cls):
        super().setUpClass()
        matrix = matrix_lib.load_matrix(MATRIX_PATH)
        for workload in matrix['workloads']:
            if workload['kind'] == 'fixed_view':
                workload['pose'] = dict(POSE)
                workload.pop('pose_source', None)
                workload['pose_provenance'] = 'native-confirmed: synthetic evidence'
        data, matrix = cls.positive_documents(matrix)
        cls.positive_fixture = cls.shared / 'positive-control.json'
        cls.positive_fixture.write_text(json.dumps(data), encoding='utf-8')
        cls.positive_matrix = cls.shared / 'positive-matrix.json'
        cls.positive_matrix.write_text(json.dumps(matrix), encoding='utf-8')

    @staticmethod
    def positive_documents(matrix):
        """Use the committed measurement fixture with a matching adapter/report pose.

        All timing samples/distributions remain exactly the committed fixture's.
        The fixture is synthetic and is never native performance evidence.
        """
        data = json.loads(FIXTURE_PATH.read_text(encoding='utf-8'))
        data['settings'].update(graphics_preset='high', graphics_preset_status='named')
        data['settings']['effective_render']['graphics'] = dict(
            base_preset='high', preset_revision=5, saved_overrides={},
            session_overrides={'render_scale': 1.0})
        data['adapter']['renderer'] = RENDERER
        data['gl_renderer']['renderer'] = RENDERER
        display = next(item for item in matrix['displays'] if item['id'] == '3840x1600')
        data.update(width=display['width'], height=display['height'],
                    internal_width=display['width'], internal_height=display['height'])
        data['profile'].update(width=display['width'], height=display['height'])
        position = [POSE[key] for key in ('x', 'y', 'z')]
        view = capture_checker.camera_view(position, POSE['yaw'], POSE['pitch'])
        inverse = capture_checker.inverse_view(view)
        scale = 1 / math.tan(math.radians(45) / 2)
        projection = [scale / (data['width'] / data['height']), 0, 0, 0,
                      0, scale, 0, 0, 0, 0, -1, -1, 0, 0, -0.2, 0]
        data.update(camera={'position': position, 'yaw': POSE['yaw'], 'pitch': POSE['pitch'],
                                'fov': 45.0},
                    capture_context={'time_of_day_at_report': 0.04,
                                         'last_world_streaming_position': position},
                    streaming={'terrain_draws': 1, 'generation_pending': 0,
                                   'meshing_pending': 0, 'terrain_uploads_pending': 0},
                    camera_chunk={'resident': True},
                    render_uniforms={
                        'matrix_layout': 'column_major', 'observation': 'report_time_shader_state',
                        'geometry': {'available': True, 'view': view, 'projection': projection},
                        'instanced_static_mesh': {'available': True, 'view': view,
                                                   'projection': projection},
                        'lighting': {'available': True, 'u_viewPos': position,
                                  'u_inverseView': inverse,
                                  'u_sun.direction': [math.sin(0.04 * 2 * math.pi),
                                                      -math.cos(0.04 * 2 * math.pi), 0]}})
        matrix.update(warmup_frames=data['warmup_frames'],
                      fixed_view_measured_frames=data['frames'])
        matrix_lib.validate_matrix(matrix)
        return data, matrix

    def positive_control(self):
        self.matrix_path = self.positive_matrix
        return self.positive_fixture, FOREST_CELL

    def test_real_checker_and_runner_accept_committed_fixture_positive_control(self):
        fixture, cell_id = self.positive_control()
        code, _, _ = self.run_main(self.argv('--only', cell_id, checker=False),
                                   env={'FAKE_CLIENT_MODE': 'copyfixture',
                                        'FAKE_CLIENT_FIXTURE': str(fixture)})
        self.assertEqual(code, 0)
        document = self.load_qualification()
        cell = self.cell_of(document, cell_id)
        self.assertEqual(cell['state'], 'pass')
        self.assertTrue(cell['checker_canonical'])
        capture = json.loads(fixture.read_text(encoding='utf-8'))
        self.assertEqual(cell['distribution'], capture['distribution'])
        self.assertEqual(cell['verdict']['frames'], len(capture['frame_samples']))
        expected = rq.render_budget.evaluate(capture, graphics_preset='high')
        self.assertFalse(expected['target']['p99_met'])
        self.assertEqual(cell['verdict'], expected)
        self.assertEqual(rq.read_json_object(self.out / 'cells' / f'{cell_id}.verdict.json'),
                         expected)
        self.assertFalse(document['render_floor_qualified'])
        self.assertEqual(document['qualification_status'], 'NEEDS-NATIVE-RUN')

    def run_real(self, fixture):
        env = {'FAKE_CLIENT_MODE': 'copyfixture', 'FAKE_CLIENT_FIXTURE': str(fixture)}
        args = self.argv('--only', SURFACE_CELL, checker=False)
        return self.run_main(args, env=env)

    def test_committed_fixture_is_refused_by_capture_binding(self):
        code, _, _ = self.run_real(FIXTURE_PATH)
        self.assertEqual(code, 1)
        cell = self.cell_of(self.load_qualification(), SURFACE_CELL)
        self.assertEqual((cell['state'], cell['reason']),
                         ('invalid', 'capture-does-not-match-cell: width'))

    def test_real_checker_refuses_bound_adapter_mismatch_fixture(self):
        data = json.loads(FIXTURE_PATH.read_text(encoding='utf-8'))
        data['settings'] = rq.read_json_object(self.positive_fixture)['settings']
        data.update(width=3840, height=1600, warmup_frames=400)
        bound = self.tmp / 'bound-fixture.json'
        bound.write_text(json.dumps(data), encoding='utf-8')
        code, _, _ = self.run_real(bound)
        self.assertEqual(code, 1)
        cell = self.cell_of(self.load_qualification(), SURFACE_CELL)
        self.assertEqual(cell['state'], 'invalid')
        # Exact reason: argparse usage errors exit 2 and must not satisfy this test.
        self.assertEqual(cell['reason'], 'checker exit 1')
        self.assertTrue(cell['checker_canonical'])
        log = (self.out / 'cells' / f'{SURFACE_CELL}.check.log').read_text(encoding='utf-8')
        self.assertIn('"verdict": "FAIL"', log)
        self.assertNotIn('usage:', log)


class BuildManifestTests(RealCheckerTests):
    # The real checker CLI controls run in RealCheckerTests and the native
    # qualifying control below. Inherited reconciliation cases reuse its code.
    real_checker_processes = False

    @classmethod
    def setUpClass(cls):
        super().setUpClass()
        cls.native_image = cls.shared / ('native-client.exe' if os.name == 'nt'
                                         else 'native-client')
        # One immutable real image for all evidence variants. Only the identity
        # mutation control needs a private copy; this image is never executed.
        shutil.copy2(sys.executable, cls.native_image)
        cls.native_image.chmod(0o755)

    def test_positive_fixture_reuse_performs_no_writes(self):
        with mock.patch.object(Path, 'write_text') as text, \
                mock.patch.object(Path, 'write_bytes') as binary:
            first = self.positive_control()
            second = self.positive_control()
        self.assertEqual(first, second)
        self.assertEqual(first, (self.positive_fixture, FOREST_CELL))
        self.assertEqual(self.matrix_path, self.positive_matrix)
        text.assert_not_called()
        binary.assert_not_called()

    def test_invalid_manifests_refused_before_run(self):
        path = self.write_build_manifest(self.fake_client)
        valid = rq.read_json_object(path)
        defects = [dict(valid, schema='wrong'), dict(valid, client={'sha256': 'xyz'}),
                   dict(valid, compiler={}), dict(valid, configuration={}),
                   dict(valid, revision='ab12'),
                   dict(valid, system={}), {key: value for key, value in valid.items()
                                           if key != 'client'}]
        for document in defects:
            with self.subTest(document=document):
                path.write_text(json.dumps(document), encoding='utf-8')
                with mock.patch.object(rq, 'run_cells') as launch:
                    code, _, err = self.run_main(self.argv('--build-manifest', str(path)))
                self.assertEqual(code, 2)
                self.assertIn('--build-manifest', err)
                launch.assert_not_called()
                self.assertFalse(self.out.exists())

    def test_matching_manifest_cannot_qualify_forged_python_client(self):
        path = self.write_build_manifest(self.fake_client)
        code, _, _ = self.run_main(self.argv('--only', SURFACE_CELL,
                                             '--build-manifest', str(path)))
        self.assertEqual(code, 0)
        client = self.load_qualification()['cells'][0]['client']
        self.assertTrue(client['sha256_verified'])
        self.assertEqual(client['sha256'], client['build_manifest_client_sha256'])
        self.assertEqual(client['reason'], 'client_not_native_build')
        self.assertFalse(client['native_build'])
        # Even grant the forged capture every other prerequisite, including all 36
        # cells and the canonical checker: its client evidence still blocks qualification.
        matrix = confirmed_matrix(matrix_lib.load_matrix(MATRIX_PATH))
        results = passing_results(matrix)
        for result in results:
            result['client'] = client
            result['gl_debug']['client_sha256'] = client['sha256']
        with placeholder_bindings(), mock.patch.object(
                matrix_lib, 'load_matrix', return_value=matrix):
            document = rq.aggregate(matrix, results, partial=False,
                                    declared_refresh={'3440x1440': 60})
        self.assertFalse(document['render_floor_qualified'])
        self.assertIn('client_not_native_build', document['render_floor_qualified_reasons'])

    def test_suffixless_script_is_never_a_native_build(self):
        client = self.tmp / 'renamed-client'
        client.write_text(FAKE_CLIENT, encoding='utf-8')
        self.fixture_scripts.add(client.resolve())
        client.chmod(0o755)
        path = self.write_build_manifest(client)
        args = self.argv('--only', SURFACE_CELL, '--build-manifest', str(path),
                         '--runtime-root', str(self.runtime_root))
        args[1] = str(client)
        original_run = subprocess.run

        def run(command, **kwargs):
            # Execute the suffixless fixture portably while identity checks and
            # receipt hashing still see the original client path.
            if same_path(Path(command[0]), client.resolve()):
                command = [sys.executable] + command
            return original_run(command, **kwargs)

        with mock.patch.object(rq.runner.subprocess, 'run', side_effect=run):
            code, _, err = self.run_main(args)
        self.assertEqual(code, 0, err)
        cell = self.load_qualification()['cells'][0]
        self.assertEqual(cell['state'], 'pass')
        self.assertEqual(cell['client']['reason'], 'client_not_native_build')
        self.assertEqual(cell['client']['kind'], 'script')
        self.assertTrue(cell['client']['sha256_verified'])
        self.assertFalse(cell['client']['native_build'])

    def test_mz_prefixed_command_scripts_are_never_native(self):
        for suffix in ('.cmd', '.bat', '.CMD', '.exe'):
            with self.subTest(suffix=suffix):
                client = self.tmp / ('client' + suffix)
                client.write_bytes(b'MZ&@echo off\r\n' + b' ' * 256)
                client.chmod(0o755)
                self.assertFalse(rq.native_executable(client))

    def test_native_image_with_script_suffix_is_refused(self):
        for suffix in ('.cmd', '.bat', '.py', '.sh', '.ps1'):
            with self.subTest(suffix=suffix):
                client = self.native_image.with_suffix(suffix)
                self.native_image.rename(client)
                try:
                    self.assertFalse(rq.native_executable(client))
                finally:
                    client.rename(self.native_image)

    def native_control(self, manifest_mode='match', mutate=False, capture_mode='private',
                       receipt_defect=None, mutate_checked_capture=False, debug_mode='pass',
                       capture_bytes=None, debug_capture_bytes=None, real_checkers=False,
                       revision=None):
        client = self.native_image
        if mutate:
            client = self.tmp / self.native_image.name
            shutil.copy2(self.native_image, client)
        runtime_root = self.runtime_root
        if debug_mode == 'config':
            # Only this variant edits runtime data; leave the class fixture intact.
            runtime_root = self.tmp / 'changed-runtime'
            self.make_runtime(runtime_root)
        path = self.write_build_manifest(client)
        if manifest_mode == 'mismatch' or revision is not None:
            document = rq.read_json_object(path)
            if manifest_mode == 'mismatch':
                document['client']['sha256'] = '0' * 64
            if revision is not None:
                document['revision'] = revision
            path.write_text(json.dumps(document), encoding='utf-8')
        fixture, cell_id = self.positive_control()
        original = rq.runner.run_process
        self.native_launch_environments = []

        def native_process(command, **kwargs):
            def emit_capture(argv, **spawn_kwargs):
                debug = spawn_kwargs['env'].get('LUMIN_GL_DEBUG') == '1'
                self.native_launch_environments.append(dict(spawn_kwargs['env']))
                self.assertEqual(Path(argv[0]), client.resolve())
                capture = Path(argv[argv.index('--render-benchmark') + 1])
                self.assertEqual(capture, kwargs['artifact'])
                public = self.out / 'cells' / f'{cell_id}.json'
                self.assertNotEqual(capture, public)
                target = capture if capture_mode == 'private' else public
                target.write_bytes(fixture.read_bytes())
                if debug:
                    data = json.loads(target.read_bytes())
                    declaration = Path(argv[argv.index('--declare-render-overrides') + 1])
                    declared = json.loads(declaration.read_bytes())
                    self.assertEqual(declared, {'cli:--systems-config': str(runtime_root / 'data/common/systems.json'),
                                                'env:LUMIN_GL_DEBUG': '1'})
                    data['debug_overrides'] = {'active': declared, 'declared': declared}
                    if debug_mode == 'schema':
                        data['schema'] = 'other'
                    if debug_mode == 'kind':
                        data['workload']['kind'] = 'traversal'
                    if debug_mode in ('seed', 'preset_revision'):
                        data['workload'][debug_mode] += 1
                    if debug_mode in ('preset', 'preset_identity', 'content_identity'):
                        data['workload'][debug_mode] = {
                            'preset': 'different-preset', 'preset_identity': 'f' * 16,
                            'content_identity': '123456789'}[debug_mode]
                    if debug_mode == 'camera':
                        data['camera']['position'][0] += 1
                    if debug_mode == 'override':
                        data['debug_overrides']['active'] = {}
                    if debug_mode == 'invalidcapture':
                        data.pop('frame_samples')
                    target.write_text(json.dumps(data), encoding='utf-8')
                    log = spawn_kwargs['stdout']
                    if debug_mode != 'missing':
                        log.write(b'GL KHR_debug output installed (synchronous)\n')
                    if debug_mode == 'error':
                        log.write(b'[GL][API][Error][HIGH] id=1 failure\n')
                    if debug_mode == 'malformed':
                        log.write(b'[GL][bad record\n')
                    if debug_mode == 'unreadable':
                        log.write(b'\xff\n')
                    if debug_mode == 'no-capture':
                        target.unlink()
                    if debug_mode == 'wrongadapter':
                        data = json.loads(target.read_bytes())
                        data['adapter']['renderer'] = 'other'
                        target.write_text(json.dumps(data), encoding='utf-8')
                    if debug_mode in ('partialcapture', 'emptycapture', 'deepcapture'):
                        target.write_bytes({'partialcapture': b'{', 'emptycapture': b'',
                                            'deepcapture': b'[' * 65 + b']' * 65}[debug_mode])
                    if debug_mode in ('measured-artifact', 'measured-retained'):
                        measured = public if debug_mode == 'measured-artifact' else (
                            self.out / 'cells' / f'{cell_id}.artifact.json')
                        with measured.open('ab') as output:
                            output.write(b'\n')
                    if debug_mode == 'timeout':
                        raise subprocess.TimeoutExpired(argv, 1)
                    if debug_mode == 'spawn':
                        raise OSError('debug launch refused')
                    if debug_mode == 'exit':
                        return subprocess.CompletedProcess(argv, 3)
                size = debug_capture_bytes if debug and debug_capture_bytes is not None else capture_bytes
                if size is not None:
                    with target.open('ab') as output:
                        output.write(b' ' * (size - output.tell()))
                if mutate:
                    with client.open('ab') as output:
                        output.write(b'changed')
                return subprocess.CompletedProcess(argv, 0)

            # Only native client execution is simulated here. Receipt retention and
            # hashing execute normally; checker scripts run below.
            with mock.patch.object(rq.runner.subprocess, 'run', side_effect=emit_capture):
                result = original(command, **kwargs)
            if receipt_defect is not None:
                receipt = rq.read_json_object(kwargs['receipt_path'])
                receipt.update(receipt_defect)
                kwargs['receipt_path'].write_text(json.dumps(receipt), encoding='utf-8')
            if kwargs['environment'].get('LUMIN_GL_DEBUG') == '1':
                malformed = {'receipt-list': b'[]', 'receipt-partial': b'{'}
                if debug_mode == 'receipt-large':
                    # Keep a valid receipt so only the byte guard can refuse it.
                    payload = kwargs['receipt_path'].read_bytes()
                    self.assertLessEqual(len(payload), rq.MAX_FILE_BYTES)
                    malformed[debug_mode] = payload + b' ' * (rq.MAX_FILE_BYTES + 1 - len(payload))
                if debug_mode in malformed:
                    kwargs['receipt_path'].write_bytes(malformed[debug_mode])
            return result

        args = self.argv('--only', cell_id, '--runtime-root', str(runtime_root), checker=False)
        args[1] = str(client)
        if manifest_mode != 'missing':
            args += ['--build-manifest', str(path)]
        original_checker = rq.check_command

        def checker_command(*command_args, **kwargs):
            command = original_checker(*command_args, **kwargs)
            if debug_mode == 'config':
                with (runtime_root / 'data/common/systems.json').open('ab') as output:
                    output.write(b'\n')
            if mutate_checked_capture:
                # Whitespace preserves every parsed field and verdict, but changes ownership.
                with kwargs['artifact'].open('ab') as output:
                    output.write(b'\n')
            return command

        # These cases test evidence reconciliation, using the actual checker code
        # without repeatedly starting Python. The qualifying control retains both
        # checker subprocesses, including the debug checker's binary stdin pipe.
        scripts = {Path(capture_checker.__file__).resolve(),
                   Path(rq.__file__).with_name('check_gl_debug_log.py').resolve()}
        checker_context = (mock.patch.object(rq.subprocess, 'run', self.spawn) if real_checkers else
                           mock.patch.object(rq.subprocess, 'run', side_effect=
                               lambda command, **kwargs: run_python_fixture(
                                   command, scripts=scripts, **kwargs)))
        with checker_context, \
                mock.patch.object(rq.runner, 'run_process', side_effect=native_process), \
                mock.patch.object(rq, 'check_command', side_effect=checker_command):
            code, _, _ = self.run_main(args)
        document = self.load_qualification()
        receipt = rq.read_json_object(self.out / 'cells' / f'{cell_id}.process.json')
        return code, document['cells'][0], receipt

    def test_render_cell_retains_candidate_build_and_config_identity(self):
        revision = '1' * 40
        code, cell, receipt = self.native_control(revision=revision)
        self.assertEqual(code, 0)
        self.assertEqual(cell['client']['build_revision'], revision)
        self.assertEqual(cell['client']['systems_config_sha256'], receipt['systems_config']['sha256'])
        self.assertTrue(receipt['systems_config']['sha256_verified'])

    @mock.patch.object(rq, 'MAX_FILE_BYTES', 16384)
    def test_measured_and_debug_captures_over_host_cap_are_accepted(self):
        size = rq.MAX_FILE_BYTES + 1
        code, cell, _ = self.native_control(capture_bytes=size)
        self.assertEqual(code, 0)
        self.assertEqual(cell['state'], 'pass')
        self.assertEqual(cell['adapter'], dict(adapter(), version='4.5 synthetic fixture'))
        self.assertTrue(rq.gl_debug_passes(cell['gl_debug'], cell['client']))
        for suffix in ('.json', '.artifact.json', '.debug.artifact.json'):
            path = self.out / 'cells' / (cell['id'] + suffix)
            self.assertEqual(path.stat().st_size, size)
            with self.assertRaisesRegex(rq.UsageError, f'host evidence exceeds {rq.MAX_FILE_BYTES} byte cap'):
                rq.read_host_bytes(path)
            self.assertIsNone(rq.read_json_object(path))
        self.assertTrue(cell['client']['native_build'])
        self.assertTrue(cell['client']['sha256_verified'])
        self.assertTrue(cell['checker_canonical'])

    def test_over_capacity_captures_fail_closed_with_clear_reason(self):
        bound = 16 * 1024
        with mock.patch.object(rq, 'MAX_CAPTURE_BYTES', bound):
            code, cell, _ = self.native_control(capture_bytes=bound + 1)
            self.assertEqual(code, 1)
            self.assertEqual(cell['state'], 'process_failed')
            self.assertIn(f'capture evidence exceeds {bound} byte cap', cell['reason'])
            self.assertIsNone(cell['artifact'])
            self.assertFalse((self.out / 'cells' / (cell['id'] + '.json')).exists())
            retained = self.out / 'cells' / (cell['id'] + '.artifact.json')
            self.assertEqual(retained.stat().st_size, bound + 1)
            code, cell, _ = self.native_control(debug_capture_bytes=bound + 1)
            self.assertEqual(code, 0)
            self.assertEqual(cell['state'], 'pass')
            self.assertIn(f'capture evidence exceeds {bound} byte cap', cell['gl_debug']['reason'])
            self.assertFalse(rq.gl_debug_passes(cell['gl_debug'], cell['client']))
            self.assertFalse(rq.cell_qualifies(cell))

    def test_manifest_bound_native_control_can_qualify(self):
        code, cell, receipt = self.native_control(real_checkers=True)
        self.assertEqual(code, 0)
        self.assertEqual(cell['state'], 'pass')
        self.assertTrue(cell['checker_canonical'])
        client = cell['client']
        self.assertEqual(client, receipt['client'])
        self.assertEqual(client['sha256'], receipt['binary_sha256'])
        self.assertEqual(receipt['capture_status'], 'retained')
        self.assertEqual(receipt['capture_path'], f"cells/{cell['id']}.artifact.json")
        digest = rq.runner.file_sha256(self.out / cell['artifact'])
        self.assertEqual(receipt['capture_sha256'], digest)
        self.assertEqual(rq.runner.file_sha256(self.out / receipt['capture_path']), digest)
        self.assertTrue(client['sha256_verified'])
        self.assertTrue(client['native_build'])
        self.assertEqual(len(self.native_launch_environments), 2)
        self.assertNotIn('LUMIN_GL_DEBUG', self.native_launch_environments[0])
        self.assertEqual(self.native_launch_environments[1]['LUMIN_GL_DEBUG'], '1')
        self.assertTrue(rq.gl_debug_passes(cell['gl_debug'], client))
        matrix = confirmed_matrix(matrix_lib.load_matrix(MATRIX_PATH))
        results = passing_results(matrix)
        for result in results:
            result['client'] = client
            result['gl_debug']['client_sha256'] = client['sha256']
        with placeholder_bindings(), mock.patch.object(
                matrix_lib, 'load_matrix', return_value=matrix):
            document = rq.aggregate(matrix, results, partial=False,
                                    declared_refresh={'3440x1440': 60})
        self.assertTrue(document['render_floor_qualified'])
        self.assertFalse(document['expanded_qualified'])

    @mock.patch.object(rq, 'MAX_FILE_BYTES', 16384)
    def test_separate_debug_pass_requires_installed_clean_matching_evidence(self):
        fixture_before = self.positive_fixture.read_bytes()
        copy_patch = mock.patch.object(shutil, 'copy2', wraps=shutil.copy2)
        copies = copy_patch.start()
        self.addCleanup(copy_patch.stop)
        for mode in ('missing', 'error', 'malformed', 'unreadable', 'no-capture',
                     'wrongadapter', 'timeout', 'spawn', 'exit', 'partialcapture',
                     'emptycapture', 'deepcapture', 'config', 'schema', 'kind',
                     'override', 'invalidcapture', 'seed', 'preset', 'preset_revision',
                     'preset_identity', 'content_identity', 'camera',
                     'receipt-list', 'receipt-partial', 'receipt-large'):
            with self.subTest(mode=mode):
                code, cell, _ = self.native_control(debug_mode=mode)
                self.assertEqual(code, 0)
                self.assertEqual(cell['state'], 'pass')
                self.assertEqual(len(self.native_launch_environments), 2)
                self.assertIsNotNone(cell['gl_debug']['reason'])
                self.assertFalse(rq.gl_debug_passes(cell['gl_debug'], cell['client']))
                self.assertFalse(rq.cell_qualifies(cell))
        copies.assert_not_called()
        self.assertEqual(self.positive_fixture.read_bytes(), fixture_before)

    def test_debug_pass_cannot_change_measured_capture_or_retention(self):
        for mode in ('measured-artifact', 'measured-retained'):
            with self.subTest(mode=mode):
                code, cell, _ = self.native_control(debug_mode=mode)
                self.assertEqual(code, 1)
                self.assertEqual(cell['state'], 'invalid')
                self.assertEqual(cell['reason'], 'capture evidence: debug pass changed measured bytes')
                self.assertFalse(rq.cell_qualifies(cell))

    def test_public_artifact_without_owned_capture_is_refused(self):
        code, cell, receipt = self.native_control(capture_mode='public')
        self.assertEqual(code, 1)
        self.assertEqual(cell['state'], 'process_failed')
        self.assertEqual(cell['reason'], 'capture evidence: capture not retained')
        self.assertEqual(receipt['capture_status'], 'missing')
        self.assertTrue((self.out / cell['artifact']).is_file())
        self.assertFalse((self.out / 'cells' / f"{cell['id']}.check.log").exists())
        self.assertFalse(self.load_qualification()['render_floor_qualified'])

    def test_receipt_hash_must_match_checked_artifact(self):
        code, cell, receipt = self.native_control(receipt_defect={'capture_sha256': '0' * 64})
        self.assertEqual(code, 1)
        self.assertEqual(cell['state'], 'process_failed')
        self.assertEqual(cell['reason'], 'capture evidence: retained hash mismatch')
        self.assertEqual(receipt['capture_status'], 'retained')
        self.assertIsNone(cell['artifact'])
        self.assertFalse((self.out / 'cells' / f"{cell['id']}.check.log").exists())

    def test_unverified_native_identity_is_refused(self):
        for status in ('changed', 'pending', None):
            with self.subTest(status=status):
                code, cell, receipt = self.native_control(
                    receipt_defect={'binary_identity_status': status})
                self.assertEqual(code, 1)
                self.assertEqual(cell['state'], 'process_failed')
                self.assertEqual(cell['reason'], 'capture evidence: process receipt unsuccessful')
                self.assertIsNone(cell['artifact'])
                self.assertFalse((self.out / 'cells' / f"{cell['id']}.check.log").exists())
                self.assertFalse(self.load_qualification()['render_floor_qualified'])

    def test_capture_changed_before_checker_is_refused(self):
        code, cell, receipt = self.native_control(mutate_checked_capture=True)
        self.assertEqual(code, 1)
        self.assertEqual(cell['state'], 'invalid')
        self.assertEqual(cell['reason'], 'capture evidence: checked hash mismatch')
        self.assertNotEqual(rq.runner.file_sha256(self.out / cell['artifact']),
                            receipt['capture_sha256'])

    def test_native_manifest_missing_or_mismatched_blocks_qualification(self):
        for mode, reason in (('missing', 'build_manifest_missing'),
                             ('mismatch', 'client_build_hash_mismatch')):
            with self.subTest(mode=mode):
                code, cell, receipt = self.native_control(mode)
                self.assertEqual(code, 0)
                self.assertEqual(cell['state'], 'pass')
                self.assertTrue(receipt['client']['sha256_verified'])
                self.assertFalse(cell['client']['native_build'])
                self.assertEqual(cell['client']['reason'], reason)

    def test_native_binary_changed_during_run_is_refused(self):
        shared_digest = rq.runner.file_sha256(self.native_image)
        code, cell, receipt = self.native_control(mutate=True)
        self.assertEqual(code, 1)
        self.assertEqual(cell['state'], 'process_failed')
        self.assertEqual(receipt['binary_identity_status'], 'changed')
        self.assertIsNone(receipt['binary_sha256'])
        self.assertTrue(receipt['evidence_errors'])
        self.assertFalse(receipt['client']['sha256_verified'])
        self.assertFalse(receipt['client']['native_build'])
        self.assertEqual(rq.runner.file_sha256(self.native_image), shared_digest)


class AggregateTests(unittest.TestCase):
    def test_combining_preset_runs_never_qualifies(self):
        with placeholder_bindings():
            results = self.baseline()
            results[0].update(graphics_preset='low', target_fps=60, target_ms=16.67)
            self.assertFalse(self.aggregate(results)['render_floor_qualified'])

    def test_inconsistent_preset_target_never_qualifies(self):
        with placeholder_bindings():
            results = self.baseline()
            results[0]['target_ms'] = 16.67
            self.assertFalse(self.aggregate(results)['render_floor_qualified'])

    def test_unconfirmed_pose_cannot_qualify_even_with_passing_results(self):
        with placeholder_bindings():
            baseline = self.baseline()
            self.assertEqual(self.aggregate(baseline)['qualification_status'], 'QUALIFIED')
            for provenance in ('needs native confirmation', 'unknown',
                               'native-confirmed:', 'native-confirmed: \n'):
                with self.subTest(provenance=provenance):
                    matrix = copy.deepcopy(self.matrix)
                    matrix['workloads'][0]['pose_provenance'] = provenance
                    # Treat this fixture as the committed universe: otherwise a
                    # custom-matrix refusal could hide a missing confirmation gate.
                    with mock.patch.object(matrix_lib, 'load_matrix', return_value=matrix):
                        document = self.aggregate(passing_results(matrix), matrix=matrix)
                    self.assertTrue(document['matrix']['canonical'])
                    self.assertFalse(document['render_floor_qualified'])
                    self.assertEqual(document['qualification_status'], 'NEEDS-NATIVE-RUN')
                    self.assertIn('poses_not_native_confirmed',
                                  document['render_floor_qualified_reasons'])

    def test_missing_failed_or_mismatched_debug_evidence_never_qualifies(self):
        matrix = matrix_lib.load_matrix(MATRIX_PATH)
        for defect in ('missing', 'unverified', 'identity', 'schema', 'verdict',
                       'installed', 'error_count', 'malformed_count'):
            with self.subTest(defect=defect):
                results = passing_results(matrix)
                debug = results[0]['gl_debug']
                if defect == 'missing':
                    results[0].pop('gl_debug')
                elif defect == 'unverified':
                    debug['verified'] = False
                elif defect == 'identity':
                    debug['client_sha256'] = 'b' * 64
                else:
                    debug['verdict'][defect] = {'schema': 'other', 'verdict': 'fail',
                                                'installed': False, 'error_count': 1,
                                                'malformed_count': 1}[defect]
                with placeholder_bindings():
                    document = rq.aggregate(matrix, results, partial=False,
                                            declared_refresh={'3440x1440': 60})
                self.assertFalse(document['render_floor_qualified'])

    def test_changed_or_unverified_traversal_bytes_never_qualify(self):
        with placeholder_bindings():
            for evidence in (None, {'sha256': '0' * 64, 'verified': True},
                             {'sha256': rq.BOUND_TRAVERSAL_SHA256['surface-flight'],
                              'verified': False}):
                with self.subTest(evidence=evidence):
                    results = self.baseline()
                    results[index_of(results, SURFACE_CELL)]['traversal'] = evidence
                    self.assertFalse(self.aggregate(results)['render_floor_qualified'])

    def setUp(self):
        self.matrix = confirmed_matrix(matrix_lib.load_matrix(MATRIX_PATH))
        canonical = mock.patch.object(matrix_lib, 'load_matrix', return_value=self.matrix)
        canonical.start()
        self.addCleanup(canonical.stop)
        self.declared = {'3440x1440': 60}

    def aggregate(self, results, partial=False, declared=None, matrix=None):
        return rq.aggregate(matrix or self.matrix, results, partial=partial,
                            declared_refresh=self.declared if declared is None else declared)

    def baseline(self, matrix=None):
        """Assert the positive control qualifies before introducing a defect."""
        results = passing_results(matrix or self.matrix)
        self.assertTrue(self.aggregate(results, matrix=matrix)['render_floor_qualified'])
        return results

    def test_all_pass_with_declared_refresh_is_qualified(self):
        with placeholder_bindings():
            document = self.aggregate(passing_results(self.matrix))
        self.assertEqual(document['summary']['pass'], 36)
        self.assertTrue(document['render_floor_qualified'])
        self.assertTrue(document['harness_complete'])
        self.assertTrue(document['adapter_identical'])
        self.assertTrue(document['adapter_matches_qualified'])
        self.assertFalse(document['expanded_qualified'])
        self.assertEqual(document['expanded_qualified_reason'], rq.EXPANDED_REASON)
        self.assertEqual(document['displays'][1],
                         {'id': '3440x1440', 'refresh_hz': 60,
                          'refresh_source': 'operator'})
        self.assertEqual(document['displays'][0]['refresh_source'], 'matrix')

    def test_changed_fixed_view_pose_and_provenance_never_qualify(self):
        for field, value in (('pose', dict(POSE, x=POSE['x'] + 1.0)),
                             ('pose_provenance', 'easier custom view')):
            with self.subTest(field=field), placeholder_bindings():
                matrix = copy.deepcopy(self.matrix)
                matrix['workloads'][0][field] = value
                document = self.aggregate(passing_results(matrix), matrix=matrix)
                self.assertFalse(document['render_floor_qualified'])
                self.assertIn('non_canonical_matrix',
                              document['render_floor_qualified_reasons'])
                self.assertNotEqual(document['matrix']['sha256'],
                                    document['matrix']['canonical_sha256'])

    def test_client_identity_absent_or_forged_never_qualifies(self):
        for defect in (None, {'kind': 'script'}, {'sha256_verified': False},
                       {'build_manifest_client_sha256': '0' * 64}):
            with self.subTest(defect=defect), placeholder_bindings():
                results = self.baseline()
                if defect is None:
                    results[0].pop('client')
                else:
                    results[0]['client'].update(defect)
                self.assertFalse(self.aggregate(results)['render_floor_qualified'])

    def test_one_differing_adapter_breaks_identity(self):
        with placeholder_bindings():
            results = self.baseline()
            results[5]['adapter'] = adapter('Mesa llvmpipe')
            document = self.aggregate(results)
        self.assertFalse(document['adapter_identical'])
        self.assertFalse(document['adapter_matches_qualified'])
        self.assertFalse(document['render_floor_qualified'])

    def test_one_cell_adapter_none_breaks_identity_and_qualification(self):
        with placeholder_bindings():
            results = self.baseline()
            results[3] = dict(results[3], adapter=None)
            document = self.aggregate(results)
        self.assertFalse(document['adapter_identical'])
        self.assertFalse(document['render_floor_qualified'])

    def test_timing_verdict_requires_hardware_evidence(self):
        for missing in (False, True):
            with self.subTest(missing=missing), placeholder_bindings():
                results = self.baseline()
                evidence = results[4]['verdict']
                if missing:
                    del evidence['gl_renderer']
                else:
                    evidence['gl_renderer']['software'] = True
                self.assertFalse(self.aggregate(results)['render_floor_qualified'])

    def test_one_cell_verdict_none_breaks_qualification(self):
        with placeholder_bindings():
            results = self.baseline()
            results[4] = dict(results[4], verdict=None)
            document = self.aggregate(results)
        self.assertTrue(document['adapter_identical'])
        self.assertFalse(document['render_floor_qualified'])

    def test_one_cell_artifact_none_breaks_qualification(self):
        with placeholder_bindings():
            results = self.baseline()
            results[6] = dict(results[6], artifact=None)
            document = self.aggregate(results)
        self.assertFalse(document['render_floor_qualified'])

    def test_one_cell_verdict_not_pass_breaks_qualification(self):
        with placeholder_bindings():
            results = self.baseline()
            results[7] = dict(results[7], verdict=verdict('fail'))
            self.assertFalse(self.aggregate(results)['render_floor_qualified'])

    def test_empty_adapter_field_breaks_qualification(self):
        with placeholder_bindings():
            results = self.baseline()
            results[2] = dict(results[2], adapter={'vendor': '', 'renderer': RENDERER,
                                                       'version': '4.6'})
            self.assertFalse(self.aggregate(results)['render_floor_qualified'])

    def test_one_cell_not_pass_breaks_qualification(self):
        with placeholder_bindings():
            results = self.baseline()
            results[0] = dict(results[0], state='fail', reason='floor')
            document = self.aggregate(results)
        self.assertEqual(document['summary']['fail'], 1)
        self.assertFalse(document['render_floor_qualified'])
        self.assertTrue(document['harness_complete'])

    def test_invalid_cell_breaks_harness_completeness(self):
        with placeholder_bindings():
            results = self.baseline()
            results[0] = dict(results[0], state='invalid', reason='checker exit 1')
            document = self.aggregate(results)
        self.assertFalse(document['harness_complete'])
        self.assertFalse(document['render_floor_qualified'])

    def test_undeclared_display_breaks_qualification(self):
        with placeholder_bindings():
            results = self.baseline()
            document = self.aggregate(results, declared={})
        self.assertEqual(document['displays'][1]['refresh_source'], 'undeclared')
        self.assertIsNone(document['displays'][1]['refresh_hz'])
        self.assertFalse(document['render_floor_qualified'])

    def test_partial_run_is_never_qualified(self):
        with placeholder_bindings():
            results = self.baseline()
            document = self.aggregate(results, partial=True)
        self.assertTrue(document['partial'])
        self.assertFalse(document['harness_complete'])
        self.assertFalse(document['render_floor_qualified'])

    def test_missing_canonical_cell_breaks_qualification(self):
        with placeholder_bindings():
            results = self.baseline()
            document = self.aggregate(results[1:])
        self.assertEqual(document['summary']['pass'], 35)
        self.assertFalse(document['render_floor_qualified'])

    def test_unevaluated_cells_allowed_for_harness_but_not_qualification(self):
        with placeholder_bindings():
            results = self.baseline()
            results[1] = dict(results[1], state='unevaluated', reason='pose-unrecorded',
                              adapter=None, artifact=None, verdict=None)
            document = self.aggregate(results)
        self.assertTrue(document['harness_complete'])
        self.assertFalse(document['render_floor_qualified'])

    def test_two_cell_matrix_never_qualifies(self):
        small = copy.deepcopy(self.matrix)
        small['workloads'] = [w for w in small['workloads'] if w['id'] == 'surface-flight']
        small['displays'] = small['displays'][:1]
        with placeholder_bindings():
            self.baseline()
            document = self.aggregate(passing_results(small), matrix=small)
        self.assertEqual(document['summary']['pass'], 2)
        self.assertTrue(document['harness_complete'])
        self.assertFalse(document['render_floor_qualified'])

    def test_non_canonical_qualified_renderer_never_qualifies(self):
        with placeholder_bindings():
            self.baseline()
            matrix = copy.deepcopy(self.matrix)
            matrix['qualified_renderer'] = 'Mesa llvmpipe'
            document = self.aggregate(passing_results(matrix, renderer='Mesa llvmpipe'),
                                      matrix=matrix)
        self.assertEqual(document['summary']['pass'], 36)
        self.assertTrue(document['adapter_identical'])
        self.assertFalse(document['render_floor_qualified'])

    def test_fixed_view_with_short_warmup_and_frames_never_qualifies(self):
        with placeholder_bindings():
            results = self.baseline()
            index = index_of(results, FOREST_CELL)
            results[index] = dict(results[index], warmup_frames=2, measured_frames=4)
            document = self.aggregate(results)
        self.assertEqual(document['summary']['pass'], 36)
        self.assertFalse(document['render_floor_qualified'])

    def test_cave_walk_recorded_as_fixed_view_never_qualifies(self):
        with placeholder_bindings():
            results = self.baseline()
            index = index_of(results, 'cave-walk.quality.3840x1600')
            results[index] = dict(results[index], kind='fixed_view', measured_frames=240,
                                  script=None)
            self.assertFalse(self.aggregate(results)['render_floor_qualified'])

    def test_surface_flight_with_other_script_never_qualifies(self):
        with placeholder_bindings():
            results = self.baseline()
            index = index_of(results, SURFACE_CELL)
            results[index] = dict(results[index],
                                  script='tools/perf/fixtures/other.traversal')
            self.assertFalse(self.aggregate(results)['render_floor_qualified'])

    def test_traversals_carrying_surface_script_never_qualify(self):
        # Real cave and edited digests cannot authorize a different script path.
        with placeholder_bindings():
            results = self.baseline()
            for result in results:
                if result['workload'] in ('cave-walk', 'edited-world-tour'):
                    result['script'] = rq.CANONICAL_SURFACE_SCRIPT
            document = self.aggregate(results)
        self.assertEqual(document['summary']['pass'], 36)
        self.assertFalse(document['render_floor_qualified'])

    def test_scripted_record_requires_checkpoint(self):
        results = self.baseline()
        results[index_of(results, 'cave-walk.quality.3840x1600')]['traversal'].pop('checkpoint')
        self.assertFalse(self.aggregate(results)['render_floor_qualified'])

    def test_unbound_traversals_never_qualify(self):
        with mock.patch.dict(rq.BOUND_TRAVERSAL_SCRIPTS, {'cave-walk': None}):
            document = self.aggregate(passing_results(self.matrix))
        self.assertEqual(document['summary']['pass'], 36)
        self.assertFalse(document['render_floor_qualified'])

    def test_traversal_records_rebound_to_surface_flight_never_qualify(self):
        # Ids still name cave-walk / edited-world-tour, so the record is not bound to its id.
        with placeholder_bindings():
            results = self.baseline()
            for result in results:
                if result['workload'] in ('cave-walk', 'edited-world-tour'):
                    result['workload'] = 'surface-flight'
                    result['script'] = rq.CANONICAL_SURFACE_SCRIPT
            document = self.aggregate(results)
        self.assertEqual(document['summary']['pass'], 36)
        self.assertFalse(document['render_floor_qualified'])

    def test_result_from_replacement_checker_never_qualifies(self):
        with placeholder_bindings():
            results = self.baseline()
            results[0] = dict(results[0], checker_canonical=False)
            document = self.aggregate(results)
        self.assertFalse(document['render_floor_qualified'])
        self.assertFalse(self.cell_of_document(document, results[0]['id'])['checker_canonical'])

    def test_cells_carry_canonical_fields(self):
        document = self.aggregate(passing_results(self.matrix))
        cell = self.cell_of_document(document, FOREST_CELL)
        self.assertEqual((cell['kind'], cell['warmup_frames'], cell['measured_frames']),
                         ('fixed_view', 400, 240))
        cell = self.cell_of_document(document, SURFACE_CELL)
        self.assertEqual((cell['kind'], cell['script']),
                         ('traversal', 'tools/perf/fixtures/surface-flight.traversal'))

    def cell_of_document(self, document, cell_id):
        return next(cell for cell in document['cells'] if cell['id'] == cell_id)

    def test_matrix_refresh_is_not_overridden(self):
        matrix = copy.deepcopy(self.matrix)
        matrix['displays'][0]['refresh_hz'] = 100
        document = rq.aggregate(matrix, passing_results(matrix), partial=False,
                                declared_refresh={})
        self.assertEqual(document['displays'][0]['refresh_hz'], 100)
        self.assertEqual(document['displays'][0]['refresh_source'], 'matrix')


if __name__ == '__main__':
    unittest.main()
