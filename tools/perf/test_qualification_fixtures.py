#!/usr/bin/env python3
"""Headless controls for native workload preparation and admission."""
import contextlib
import copy
import hashlib
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import far_budget
import plan_qualification as planner
import qualification_matrix as qm
import render_contract
import run_qualification as runner
import test_render_contract as controls
import validate_qualification as fixtures
from test_run_far_budget import write_evidence


class NativeFixtures(unittest.TestCase):
    def test_all_traversals_bound_and_executable(self):
        matrix = qm.load_matrix(planner.DEFAULT_MATRIX)
        plan = planner.build_plan(matrix, client='client', out_dir='out', root=planner.ROOT,
                                  python=sys.executable)
        scripted = [entry for entry in plan['cells'] if entry['kind'] == 'traversal']
        self.assertEqual(len(scripted), 12)
        for cell in scripted:
            with self.subTest(cell=cell['id']):
                self.assertEqual(cell['state'], 'ready')
                name = cell['workload']
                command = cell['command']
                script = Path(command[command.index('--traversal') + 1])
                self.assertEqual(script, planner.ROOT / runner.BOUND_TRAVERSAL_SCRIPTS[name])
                self.assertEqual(hashlib.sha256(script.read_bytes()).hexdigest(),
                                 runner.BOUND_TRAVERSAL_SHA256[name])
                manifest = render_contract.traversal_manifest(script.read_text(encoding='utf-8'))
                kind = manifest.get('kind', 'traversal')
                self.assertEqual(command[command.index('--render-benchmark-schema') + 1],
                                 'v3' if kind == 'traversal' else 'v4')
                check = cell['checker_command']
                self.assertEqual(check[check.index('--workload-kind') + 1], kind)
                if kind != 'traversal':
                    self.assertGreater(manifest['actions'][-1]['tick'], 0)
                    self.assertGreater(manifest['commit_and_bake'], manifest['actions'][-1]['tick'])
                    self.assertNotIn('--enforce-floor', check)

    def test_checkpoint_binds_the_identified_edit_and_whole_bake(self):
        for filename in ('cave.traversal', 'far-cave-dense.traversal', 'far-edited.traversal'):
            script = planner.ROOT / 'tools/perf/fixtures' / filename
            manifest = render_contract.traversal_manifest(script.read_text(encoding='utf-8'))
            valid = controls.checkpoint(manifest, 400)
            render_contract.validate_checkpoint(valid, manifest, 400)
            for label, change in (
                    ('missing', lambda c: c.pop('edit')),
                    ('operation', lambda c: c['edit'].update(name='other')),
                    ('position', lambda c: c['edit']['position'].__setitem__(0, 0.0)),
                    ('radius', lambda c: c['edit'].update(radius=1.0)),
                    ('tiles', lambda c: c['tiers'][0].update(tiles=128, bricks=128)),
                    ('bricks', lambda c: c['tiers'][0].update(bricks=8192)),
                    ('empty tile', lambda c: c['tiers'][0].update(bricks=1))):
                with self.subTest(script=filename, field=label):
                    forged = copy.deepcopy(valid)
                    change(forged)
                    with self.assertRaises(ValueError):
                        render_contract.validate_checkpoint(forged, manifest, 400)

    def test_missing_bake_is_not_live_coverage(self):
        world = far_budget.load_matrix()['worlds'][-1]
        script = planner.ROOT / world['script']
        data = controls.workload_artifact('edit', script)
        data['workload'].pop('checkpoint', None)
        with self.assertRaisesRegex(ValueError, 'checkpoint'):
            render_contract.validate_workload(data, render_contract.traversal_manifest(script.read_text(encoding='utf-8')))


class FixtureAdmission(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name).resolve()
        self.matrix = qm.load_matrix(planner.DEFAULT_MATRIX)
        self.budget = far_budget.load_matrix()
        self.candidates = fixtures.load(fixtures.DIRECTORY / 'recording-poses.json')
        self.jobs = self.expand()
        self.build = dict(revision='1' * 40, client_sha256='a' * 64,
                          build_manifest_sha256='b' * 64, systems_config_sha256='c' * 64)

    def expand(self):
        return fixtures.recipes(self.matrix, self.budget, self.candidates, self.root,
                                self.root / 'client', self.root / 'runtime')

    def test_plan_every_cell_without_launch(self):
        output = io.StringIO()
        with mock.patch.object(runner, 'run_client_process') as launch, contextlib.redirect_stdout(output):
            code = fixtures.main(['plan', '--out-dir', str(self.root / 'out')])
            launch.assert_not_called()
        self.assertFalse((self.root / 'out').exists())
        plan = json.loads(output.getvalue())
        self.assertEqual(code, 3 if plan['pending'] else 0)
        self.assertEqual(plan['state'], 'pending_native' if code else 'complete')
        self.assertEqual(set(plan['cells']), runner.canonical_cell_ids() |
                         {cell['id'] for cell in far_budget.cells(self.budget)})
        self.assertEqual(len(plan['cells']), 68)
        checkpoints = 0
        for name, item in plan['cells'].items():
            with self.subTest(name=name):
                command = item['command']
                for flag in ('--hidden-window', '--no-audio', '--render-benchmark', '--save-root'):
                    self.assertEqual(command.count(flag), 1)
                self.assertNotIn('--enforce-floor', command)
                self.assertIn('--traversal' if 'script' in item else '--cam-pos', command)
                if 'checkpoint' in item:
                    checkpoints += 1
                    checkpoint = item['checkpoint']
                    self.assertEqual(checkpoint['tiers'], [1, 2, 3, 4, 5])
                    self.assertEqual(checkpoint['steps'], ['snapshot_commit', 'all_tier_bake'])
                    self.assertIn(checkpoint['edit']['name'], ('dig', 'fill'))
                    self.assertGreaterEqual(checkpoint['edit_frame'], 400)
                    self.assertLess(checkpoint['edit_frame'], checkpoint['frame'])
                    self.assertLess(checkpoint['frame'], 2200)
        self.assertEqual(checkpoints, 20)

    def test_pending_is_distinct_from_missing_or_unexecutable_cell(self):
        native = dict(schema=fixtures.SCHEMA, poses=dict.fromkeys(fixtures.VIEWS),
                      worlds=dict.fromkeys(far_budget.WORLDS), run=None)
        with mock.patch.object(fixtures, 'IDENTITIES', self.root / 'pending.json'):
            fixtures.publish(fixtures.IDENTITIES, native)
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                self.assertEqual(fixtures.main([]), 3)
            self.assertEqual(json.loads(output.getvalue())['state'], 'pending_native')
            self.matrix['workloads'].pop()
            error = io.StringIO()
            with mock.patch.object(qm, 'load_matrix', return_value=self.matrix), contextlib.redirect_stderr(error):
                self.assertEqual(fixtures.main([]), 1)
            self.assertEqual(json.loads(error.getvalue())['state'], 'invalid')
        self.matrix = qm.load_matrix(planner.DEFAULT_MATRIX)
        with mock.patch.object(fixtures.launcher, 'command', return_value=['client']):
            with self.assertRaisesRegex(ValueError, 'unexecutable'):
                self.expand()
        self.budget['worlds'][1].update(content_identity_placeholder=True, blocked_by='placeholder')
        with self.assertRaisesRegex(ValueError, 'placeholder'):
            self.expand()

    def test_changed_and_repinned_script_refused(self):
        for cell in qm.cells(self.matrix):
            if not qm.scripted_kind(cell):
                continue
            with self.subTest(name=cell['workload']):
                script = self.root / cell['script']
                script.parent.mkdir(parents=True, exist_ok=True)
                script.write_bytes((planner.ROOT / cell['script']).read_bytes() + b'\n')
                self.assertIn('SHA-256 mismatch', qm.traversal_snapshot(cell, self.root)[2])
                entry = next(w for w in self.matrix['workloads'] if w['id'] == cell['workload'])
                entry['script_sha256'] = far_budget.digest(script.read_bytes())
                with self.assertRaisesRegex(ValueError, 'noncanonical traversal'):
                    self.expand()
                entry['script_sha256'] = cell['script_sha256']

    def synthetic_run(self):
        # Exercise real receipt, command, digest and matrix binding. Detailed per-frame
        # checks have separate full-length synthetic controls in test_far_budget.
        for key, job in self.jobs.items():
            cell, world = job['cell'], job['world']
            command, _, overrides = job['request']
            workload = fixtures.world_identity(world)
            if job['source']:
                workload['script'] = (planner.ROOT / job['source']['script']).read_text(encoding='utf-8')
            if 'checkpoint' in job['plan']:
                workload['checkpoint'] = controls.checkpoint(job['manifest'], 400)
            data = dict(settings=dict(effective_render=dict(window_mode='headless', window_visible=False)),
                        debug_overrides=dict(active=overrides, declared=overrides), workload=workload,
                        world_content_identity=workload['content_identity'])
            if cell['workload'] in fixtures.VIEWS:
                pose = cell['pose']
                data['camera'] = dict(position=[pose[k] for k in ('x', 'y', 'z')],
                                      yaw=pose['yaw'], pitch=pose['pitch'])
            template = dict(cell, world=world['id'], workload='traversal' if job['source'] else 'settled')
            paths, receipt = write_evidence(self.root, self.budget, template, world, data)
            receipt['command'] = command
            receipt['client'].update(build_revision=self.build['revision'], systems_config_sha256='c' * 64)
            fixtures.publish(paths['receipt'], receipt)

    def ingest(self):
        with mock.patch.object(fixtures.capture, 'validate'), mock.patch.object(far_budget, 'validate_capture'), \
                mock.patch.object(fixtures, 'screenshot_digest', return_value='d' * 64):
            return fixtures.ingest(self.root, self.jobs, self.matrix, self.budget, self.build)

    def test_complete_run_then_placeholder_stale_missing_and_invalid_bakes(self):
        self.synthetic_run()
        matrix, native = self.ingest()
        self.assertFalse(fixtures.validate(matrix, self.budget, native, self.jobs))
        self.assertTrue(all(qm.readiness(c, planner.ROOT)[0] == 'ready' for c in qm.cells(matrix)))
        with self.assertRaisesRegex(ValueError, 'revision'):
            fixtures.validate(matrix, self.budget, native, self.jobs, '2' * 40)
        bad = copy.deepcopy(native)
        bad['worlds']['edited'] = None
        self.assertEqual(fixtures.validate(matrix, self.budget, bad, self.jobs), ['world/edited'])
        bad['worlds']['edited'] = dict(native['worlds']['edited'], content_identity='0')
        with self.assertRaisesRegex(ValueError, 'stale'):
            fixtures.validate(matrix, self.budget, bad, self.jobs)
        bad = copy.deepcopy(native)
        bad['poses']['forest-settled']['x'] += 1
        with self.assertRaisesRegex(ValueError, 'stale'):
            fixtures.validate(matrix, self.budget, bad, self.jobs)
        name = 'edited.quality.3840x1600.traversal'
        for mutate in (lambda c: c.pop('checkpoint'),
                       lambda c: c['checkpoint'].update(committed=False),
                       lambda c: c['checkpoint'].update(frame=2200),
                       lambda c: c['checkpoint'].update(edit_tick=0),
                       lambda c: c['checkpoint'].update(previous_generation=3),
                       lambda c: c['checkpoint']['tiers'].pop(),
                       lambda c: c['checkpoint']['tiers'][0].update(generation=1),
                       lambda c: c['checkpoint']['tiers'][2].update(tiles=0),
                       lambda c: c['checkpoint']['tiers'][4].update(digest='fnv1a64:' + '1' * 16)):
            bad = copy.deepcopy(native)
            mutate(bad['run']['cells'][name])
            with self.assertRaises(ValueError):
                fixtures.validate(matrix, self.budget, bad, self.jobs)
        del native['run']['cells'][name]
        with self.assertRaisesRegex(ValueError, 'native cells'):
            fixtures.validate(matrix, self.budget, native, self.jobs)

    def test_ingestion_publishes_only_after_all_cells_validate(self):
        self.synthetic_run()
        matrix = self.root / 'matrix.json'
        native = self.root / 'native-identities.json'
        fixtures.publish(matrix, self.matrix)
        fixtures.publish(native, fixtures.load(fixtures.IDENTITIES))
        before = [path.read_bytes() for path in (matrix, native)]
        args = ['ingest', '--client', str(self.root / 'client'), '--out-dir', str(self.root),
                '--runtime-root', str(self.root / 'runtime'), '--expected-revision', self.build['revision']]
        last = list(self.jobs.values())[-1]
        retained = fixtures.launcher.paths(self.root, last['cell'])['retained']
        original = retained.read_bytes()
        retained.write_bytes(original + b' ')
        output = io.StringIO()
        with contextlib.ExitStack() as stack:
            for patch in (mock.patch.object(fixtures, 'IDENTITIES', native),
                          mock.patch.object(planner, 'DEFAULT_MATRIX', matrix),
                          mock.patch.object(fixtures, 'native_build', return_value=({}, self.build)),
                          mock.patch.object(fixtures, 'screenshot_digest', return_value='d' * 64),
                          mock.patch.object(fixtures.capture, 'validate'),
                          mock.patch.object(far_budget, 'validate_capture'),
                          contextlib.redirect_stdout(output), contextlib.redirect_stderr(io.StringIO())):
                stack.enter_context(patch)
            self.assertEqual(fixtures.main(args), 1)
            self.assertEqual(before, [path.read_bytes() for path in (matrix, native)])
            retained.write_bytes(original)
            self.assertEqual(fixtures.main(args), 0)
            self.assertEqual(json.loads(output.getvalue())['state'], 'complete')
            self.assertEqual(fixtures.main(['check', '--expected-revision', self.build['revision']]), 0)
            self.assertEqual(fixtures.main(['check', '--expected-revision', '3' * 40]), 1)

    def test_ingest_refuses_wrong_build_and_changed_capture(self):
        self.synthetic_run()
        build = self.build.copy()
        self.build.update(revision='2' * 40)
        with self.assertRaisesRegex(ValueError, 'wrong command or native build'):
            self.ingest()
        self.build = build
        first = next(iter(self.jobs.values()))
        path = fixtures.launcher.paths(self.root, first['cell'])['capture']
        path.write_bytes(path.read_bytes() + b' ')
        with self.assertRaisesRegex(ValueError, 'hash mismatch'):
            self.ingest()


if __name__ == '__main__':
    unittest.main()
