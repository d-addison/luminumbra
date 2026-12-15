#!/usr/bin/env python3
"""Deterministic matrix bindings and readiness without engine execution."""
import contextlib
import copy
import io
import json
import math
from pathlib import Path
import re
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import far_budget as budget
import render_contract
import run_far_budget as runner


def preset_oracle(name):
    """FNV-1a of the sorted compact preset JSON, as the native client binds it to a traversal."""
    preset = json.loads((budget.ROOT / 'worlds/atlas/presets' / (name + '.json')).read_text(encoding='utf-8'))
    identity = 14695981039346656037
    for byte in json.dumps(preset, sort_keys=True, separators=(',', ':')).encode('utf-8'):
        identity = ((identity ^ byte) * 1099511628211) & (2**64 - 1)
    return f'{identity:016x}'


def session_hash_compared_to_pin(source):
    """True when the native spec test compares GameSession::PresetContentHash to a preset_identity pin.

    That hash also folds in the dependency manifest, so it is a different value from the
    benchmark identity the matrix and the traversal headers pin (#1877 n2 drift)."""
    fields = set(re.findall(r'result\.(\w+)\s*=\s*session\.PresetContentHash\(\)', source))
    return any(re.search(r'EXPECT_EQ\(\s*\w+\.' + field + r'\s*,\s*spec\.at\("preset_identity"\)', source)
               for field in fields)


class PresetIdentityPins(unittest.TestCase):
    def test_every_traversal_and_matrix_pin_matches_the_preset_oracle(self):
        seen = 0
        for path in sorted((budget.ROOT / 'tools/perf/fixtures').glob('*.traversal')):
            header = dict(line.split(' ', 1) for line in path.read_text(encoding='utf-8').splitlines()
                          if line.split(' ', 1)[0] in ('preset', 'preset_identity'))
            with self.subTest(traversal=path.name):
                self.assertEqual(header['preset_identity'], preset_oracle(header['preset']))
            seen += 1
        self.assertGreaterEqual(seen, 10)
        for world in budget.load_matrix()['worlds']:
            with self.subTest(world=world['id']):
                self.assertEqual(world['preset_identity'], preset_oracle(world['preset']))

    def test_native_spec_test_compares_the_benchmark_identity_not_the_session_hash(self):
        source = (budget.ROOT / 'test/common/FarBudgetWorldSpec_test.cpp').read_text(encoding='utf-8')
        self.assertFalse(session_hash_compared_to_pin(source))
        self.assertIn('Persistence::StableChecksum(', source)
        client = (budget.ROOT / 'src/luminumbra_client/main_client.cpp').read_text(encoding='utf-8')
        self.assertIn('{"preset_identity", Luminumbra::Persistence::StableChecksum(preset.dump())}', client)
        # The pre-fix test shape must be refused.
        old = ('result.preset = session.PresetContentHash();\n'
               'EXPECT_EQ(first.preset, spec.at("preset_identity").get<std::string>())')
        self.assertTrue(session_hash_compared_to_pin(old))


class WorldSpecs(unittest.TestCase):
    def test_reviewed_count_limits_cover_pinned_worlds_with_headroom(self):
        profile = budget.decode(budget.read(budget.ROOT, 'tools/perf/qualification/far-counts.json',
                                            budget.MAX_MATRIX_BYTES))
        self.assertEqual(profile['schema'], 'luminumbra.far_count_budgets.v1')
        self.assertEqual(profile['status'], 'reviewed')
        matrix = budget.load_matrix()
        self.assertEqual(profile['matrix_sha256'], budget.digest(budget.canonical(matrix)))
        measurements = profile['measurements']
        self.assertEqual(set(measurements), set(budget.WORLDS))
        limits = profile['limits']
        self.assertEqual(set(limits), {'refresh', 'V1', 'V2', 'V3', 'V4', 'V5'})
        for world, rows in measurements.items():
            self.assertEqual(rows.keys(), limits.keys(), world)
            for scope, row in rows.items():
                self.assertEqual(row.keys(), limits[scope].keys(), (world, scope))
                for value in row.values():
                    self.assertIs(type(value), int)
                    self.assertGreaterEqual(value, 0)
        for scope, row in limits.items():
            for counter, limit in row.items():
                with self.subTest(scope=scope, counter=counter):
                    peak = max(rows[scope][counter] for rows in measurements.values())
                    self.assertIs(type(limit), int)
                    self.assertEqual(limit, peak + peak // 10)

    def test_edited_camera_observes_recipe_site_throughout_orbit(self):
        world = budget.load_matrix()['worlds'][3]
        manifest = render_contract.traversal_manifest((budget.ROOT / world['script']).read_text(encoding='utf-8'))
        pose = world['pose']
        cameras = [[pose[k] for k in ('x', 'y', 'z', 'yaw', 'pitch')]]
        cameras += [render_contract.camera_sample(manifest, tick)['position'] +
                    [render_contract.camera_sample(manifest, tick)[k] for k in ('yaw', 'pitch')]
                    for tick in range(manifest['expected_ticks'] + 1)]
        for camera in cameras:
            delta = [target - value for target, value in zip((40, 40, 8), camera[:3])]
            yaw, pitch = map(math.radians, camera[3:])
            forward = (math.cos(yaw) * math.cos(pitch), math.sin(pitch), math.sin(yaw) * math.cos(pitch))
            alignment = sum(a * b for a, b in zip(delta, forward)) / math.sqrt(sum(a * a for a in delta))
            self.assertGreater(alignment, math.cos(math.radians(15)), camera)

    def test_recipes_refuse_invalid_shapes_and_values(self):
        matrix = budget.load_matrix()
        mutations = [lambda w: w.update(recipe=None), lambda w: w.update(recipe={}),
                     lambda w: w.update(recipe={'edits': []}),
                     lambda w: w['recipe']['edits'].append({'op': 'dig'}),
                     lambda w: w['recipe'].update(extra=1),
                     lambda w: w['recipe'].update(edits=w['recipe']['edits'] * 3)]
        for key, value in [('op', 'erase'), ('op', []), ('radius', 17), ('radius', 0),
                           ('radius', True), ('radius', float('nan')), ('x', 32001),
                           ('y', -32001), ('z', float('inf')), ('extra', 0)]:
            mutations.append(lambda w, k=key, v=value: w['recipe']['edits'][0].update({k: v}))
        for mutate in mutations:
            broken = copy.deepcopy(matrix)
            mutate(broken['worlds'][3])
            with self.subTest(mutation=mutations.index(mutate)), self.assertRaises(ValueError):
                budget.validate_matrix(broken)
        for index in range(3):
            broken = copy.deepcopy(matrix)
            broken['worlds'][index]['recipe'] = matrix['worlds'][3]['recipe']
            with self.assertRaises(ValueError):
                budget.validate_matrix(broken)

    def test_pose_bounds_and_keys(self):
        for pose in ({}, [], {'x': 1}, dict(x=0, y=0, z=0, yaw=0, pitch=90),
                     dict(x=True, y=0, z=0, yaw=0, pitch=0),
                     dict(x=32001, y=0, z=0, yaw=0, pitch=0),
                     dict(x=0, y=float('nan'), z=0, yaw=0, pitch=0),
                     dict(x=0, y=0, z=0, yaw=0, pitch=0, extra=1)):
            matrix = budget.load_matrix()
            matrix['worlds'][0]['pose'] = pose
            with self.subTest(pose=pose), self.assertRaises(ValueError):
                budget.validate_matrix(matrix)

    def test_headers_oracle_and_ordered_recipe(self):
        matrix = budget.load_matrix()
        for world in matrix['worlds']:
            text = budget.fixture_paths.decode_text(budget.read(budget.ROOT, world['script'], budget.MAX_SCRIPT_BYTES))
            manifest = render_contract.traversal_manifest(text)
            for key in ('seed', 'preset', 'preset_revision', 'preset_identity', 'content_identity'):
                self.assertEqual(manifest[key], world[key])
            preset = json.loads((budget.ROOT / ('worlds/atlas/presets/' + world['preset'] + '.json')).read_text(encoding='utf-8'))
            identity = 14695981039346656037
            for byte in json.dumps(preset, sort_keys=True, separators=(',', ':')).encode('utf-8'):
                identity = ((identity ^ byte) * 1099511628211) & (2**64 - 1)
            self.assertEqual(world['preset_identity'], f'{identity:016x}')
            self.assertEqual(budget.digest(text.encode('utf-8')), world['script_sha256'])
            self.assertIsNotNone(world['pose'])
            if world['id'] == 'edited':
                actions = [dict(op=a['name'], x=a['position'][0], y=a['position'][1],
                                z=a['position'][2], radius=a['radius']) for a in manifest['actions']]
                self.assertEqual(actions, world['recipe']['edits'])
                self.assertTrue(all(a['tick'] > 0 for a in manifest['actions']))
                for edits in (actions[::-1], actions[:-1], [dict(actions[0], radius=4)] + actions[1:]):
                    changed = copy.deepcopy(world)
                    changed['recipe']['edits'] = edits
                    for cell in (c for c in budget.cells(matrix) if c['world'] == 'edited'):
                        with self.assertRaisesRegex(ValueError, 'ordered recipe'):
                            budget.dependencies(changed, cell)
            for key in ('seed', 'preset_revision', 'preset_identity', 'content_identity'):
                changed = dict(world)
                changed[key] = 7 if key in ('seed', 'preset_revision') else '2' * (16 if key == 'preset_identity' else 1)
                cell = next(c for c in budget.cells(matrix) if c['world'] == world['id'] and c['workload'] == 'traversal')
                with self.assertRaisesRegex(ValueError, 'traversal fixture'):
                    budget.dependencies(changed, cell)

    def test_plan_stages_every_script_without_inventing_measurements(self):
        with tempfile.TemporaryDirectory() as directory, contextlib.redirect_stdout(io.StringIO()):
            out = Path(directory) / 'plan'
            self.assertEqual(runner.main(['--out-dir', str(out)]), 3)
            index = json.loads((out / 'index.json').read_bytes())
            for cell in index['cells']:
                world = next(w for w in index['matrix']['worlds'] if w['id'] == cell['world'])
                self.assertEqual(budget.dependencies(world, cell), [], cell['id'])
                self.assertEqual(cell['state'], 'incomplete')
                self.assertNotIn('metrics', cell)
                if cell['workload'] == 'traversal' or cell['world'] == 'edited':
                    script = out / 'work' / cell['id'] / 'workload.traversal'
                    self.assertEqual(budget.digest(script.read_bytes()), world['script_sha256'])

    def test_edit_grammar_accepts_sequences_and_refuses_invalid_actions(self):
        world = budget.load_matrix()['worlds'][3]
        text = (budget.ROOT / world['script']).read_text(encoding='utf-8')
        self.assertEqual(len(render_contract.traversal_manifest(text)['actions']), len(world['recipe']['edits']))
        for candidate in (text.replace('action 280 dig', 'action 0 dig'),
                          text.replace('action 280 dig', 'action 280 save'),
                          text.replace('actions 28', 'actions 0'),
                          text.replace('action 320 dig', 'action 280 dig'),
                          text.replace('8 16 8 5', '8 16 8 17')):
            with self.subTest(candidate=candidate[-80:]), self.assertRaises(ValueError):
                render_contract.traversal_manifest(candidate)


if __name__ == '__main__':
    unittest.main()
