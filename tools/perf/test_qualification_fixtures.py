#!/usr/bin/env python3
"""Headless controls for native workload preparation and admission."""
import contextlib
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
            fixtures.IDENTITIES.write_text(json.dumps(native), encoding='utf-8')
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


if __name__ == '__main__':
    unittest.main()
