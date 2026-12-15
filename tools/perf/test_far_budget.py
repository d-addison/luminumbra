#!/usr/bin/env python3
"""Synthetic controls for matrix completeness and frame-attributed measurements."""
import copy
import contextlib
import io
import math
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import far_budget as budget
import render_contract
import test_render_contract as controls
from test_perf import default_binding, far_capture, update_far_summary
from test_render_contract import budget_artifact
from test_fixture_hash import directory_link, remove_directory_link


def receipt_evidence(root):
    """Synthetic reporter files, with real source hashing and process custody.

    Native dependency readiness and render measurements are mocked separately;
    this fixture cannot represent a qualified native run.
    """
    import run_far_budget as runner
    from test_run_far_budget import write_evidence

    matrix = budget.load_matrix()
    verdict = {'schema': budget.render_budget.VERDICT_SCHEMA,
               'gl_renderer': controls.artifact()['gl_renderer'],
               'floor': {'verdict': 'pass', 'limit_ms': budget.render_budget.FLOOR_MS, 'p99_ms': 1}}
    # Keep these repeated custody fixtures small. Only the counters consumed
    # by the independent ceiling check are relevant to the mocked summaries.
    work = {key: {'max': value} for key, value in
            [('build_attempts', 1), ('upload_attempts', 1), ('upload_bytes', 20)]}
    phase = dict(combined_resident_peak_bytes=150,
                 work={k: {'max': v['max'] * 5} for k, v in work.items()},
                 tiers=[dict(tier=i, work=work, memory_peaks=dict(total_bytes=30, peak_bytes=40))
                        for i in range(1, 6)])
    checked = dict(metrics=dict(phases=dict(cold_or_settling=phase, measured=phase),
                                fills=[{'elapsed_from_origin_ms': 12}]),
                   verdict=verdict, state='complete', reasons=[])
    results = []
    for cell in budget.cells(matrix):
        world = next(world for world in matrix['worlds'] if world['id'] == cell['world'])
        text = (budget.ROOT / world['script']).read_text(encoding='utf-8')
        overrides = {'cli:--systems-config': str(root / 'runtime/data/common/systems.json')}
        selected, _ = write_evidence(root, matrix, cell, world, {'workload': {'script': text},
            'debug_overrides': {'active': overrides, 'declared': overrides}})
        snapshots = {key: path.read_bytes() for key, path in selected.items() if key != 'log'}
        results.append(dict(cell, run_kind='production', **copy.deepcopy(checked),
            fixture_sha256=budget.fixture_identity(world),
            capture_sha256=budget.digest(snapshots['capture']),
            process=runner.custody(root, cell, snapshots),
            sources={key: dict(path=selected[key].relative_to(root).as_posix(),
                              sha256=budget.digest(payload)) for key, payload in snapshots.items()}))
    index = runner.build_index(matrix, results)
    index.update(matrix=matrix, evidence_root=str(root))
    payload = budget.canonical(index)
    (root / 'baseline.json').write_bytes(payload)
    (root / 'index.json').write_bytes(payload)
    approval = dict(schema=budget.APPROVAL_SCHEMA, revision='1' * 40,
        profile_id='synthetic-reviewed-profile', limits_sha256='d' * 64,
        matrix_sha256=budget.digest(budget.canonical(matrix)), baseline_sha256=budget.digest(payload),
        client_sha256='a' * 64, build_manifest_sha256='b' * 64, systems_config_sha256='c' * 64)
    limits = dict(schema='luminumbra.far_budget_limits.v1', status='reviewed', run_kind='production',
                  matrix_sha256=approval['matrix_sha256'], baseline_sha256=approval['baseline_sha256'],
                  profile_id=approval['profile_id'],
                  tiers=[dict(tier=i, resident_bytes=40, builds=1, uploads=1, upload_bytes=20)
                         for i in range(1, 6)],
                  global_caps=dict(resident_bytes=150, builds=5, uploads=5, upload_bytes=100))
    (root / 'limits.json').write_bytes(budget.canonical(limits))
    approval['limits_sha256'] = budget.digest(budget.canonical(limits))
    section = dict(status='pass', evidence='index.json', baseline='baseline.json', limits='limits.json',
        approval_sha256=budget.digest(budget.canonical(approval)),
        **{key: approval[key] for key in ('profile_id', 'limits_sha256', 'baseline_sha256')})
    return matrix, approval, section, index, checked


@contextlib.contextmanager
def synthetic_receipt_measurements(matrix, checked):
    # Only native readiness/measurement is substituted. All file reads, matrix
    # completeness, source hashes, custody and candidate binding remain real.
    with mock.patch.object(budget, 'load_matrix', return_value=matrix), \
            mock.patch.object(budget, 'dependencies', return_value=[]), \
            mock.patch.object(budget, 'evaluate', return_value=checked):
        yield


class FarBudgetReceiptTests(unittest.TestCase):
    def setUp(self):
        self.storage = tempfile.TemporaryDirectory()
        self.addCleanup(self.storage.cleanup)
        self.root = Path(self.storage.name)
        self.matrix, self.approval, self.section, self.index, self.checked = receipt_evidence(self.root)
        self.measurements = synthetic_receipt_measurements(self.matrix, self.checked)
        self.measurements.__enter__()
        self.addCleanup(self.measurements.__exit__, None, None, None)

    def qualify(self):
        budget.qualify_receipt(self.section, self.root, self.approval, self.approval['revision'])

    def write_index(self):
        (self.root / 'index.json').write_bytes(budget.canonical(self.index))

    def test_offline_proposal_and_reviewed_enforcement(self):
        import run_far_budget as runner

        def run(mode, name, *options):
            argv = [mode, '--evidence-root', str(self.root), '--out-dir', str(self.root / name), *options]
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()), \
                    mock.patch.object(runner, 'launch_cell', side_effect=AssertionError('offline')):
                return runner.main(argv)

        profile = ['--profile-id', self.approval['profile_id']]
        self.assertIn(b'| Global | 150 | 5 | 5 | 100 |', budget.review(self.index))
        self.assertEqual(run('propose', 'proposal', *profile), 0)
        proposed = budget.decode((self.root / 'proposal/proposal.json').read_bytes())
        reviewed = budget.decode((self.root / 'limits.json').read_bytes())
        self.assertEqual(proposed, dict(reviewed, status='proposed'))
        approval = self.root / 'approval.json'
        options = ['--budget', str(self.root / 'limits.json'), '--budget-approval', str(approval),
                   '--expected-revision', self.approval['revision']]
        self.assertEqual(run('enforce', 'no-approval', *options[:2], *options[-2:]), 2)
        self.assertFalse((self.root / 'no-approval').exists())
        for name, limits, expected in [('proposal-only', proposed, 2), ('within', reviewed, 0)]:
            self.install(limits)
            approval.write_bytes(budget.canonical(self.approval))
            self.assertEqual(run('enforce', name, *options), expected)
        self.assertFalse((self.root / 'proposal-only/verdict.json').exists())
        self.assertEqual(budget.decode((self.root / 'within/verdict.json').read_bytes())['violations'], [])
        self.assertEqual(run('enforce', 'diagnostic', *options, '--calibration'), 2)
        self.assertFalse((self.root / 'diagnostic').exists())
        reviewed['tiers'][3]['upload_bytes'] -= 1
        self.install(reviewed)
        self.assertEqual(run('enforce', 'stale-review', *options), 2)
        approval.write_bytes(budget.canonical(self.approval))
        self.assertEqual(run('enforce', 'over', *options), 1)
        verdict = budget.decode((self.root / 'over/verdict.json').read_bytes())
        self.assertEqual(verdict['state'], 'fail')
        self.assertIn('edited.performance.3440x1440.traversal measured V4 upload_bytes: 20 > 19',
                      verdict['violations'])
        # Editing the summary alone must never produce a looser proposal or a pass.
        self.index['cells'][-1]['metrics'] = {}
        self.write_index()
        self.assertEqual(run('propose', 'tampered', *profile), 2)
        self.assertEqual(run('enforce', 'tampered', *options), 2)
        self.assertFalse((self.root / 'tampered').exists())

    def test_each_world_can_trip_residency_and_streaming_from_real_frame_counters(self):
        limits = budget.reviewed_limits((self.root / 'limits.json').read_bytes(), self.approval,
                                        self.approval['revision'], self.matrix)
        for world in budget.WORLDS:
            cell = next(c for c in self.index['cells'] if c['world'] == world)
            data = budget_artifact()
            cell['metrics'] = budget.measurements(data)
            self.assertEqual(budget._overages(self.index, limits), [])
            rows = data['far_budget']['frames']
            cold, measured = rows[0], rows[-1]
            cold['tiers'][0]['memory']['peak_bytes'] = 41
            measured['tiers'][4]['work']['build_attempts'] = 2
            # Failure even though successful uploads have not increased. Peak
            # work in different frames must not be summed into the global cap.
            cold['tiers'][2]['work']['upload_attempts'] = 2
            measured['tiers'][4]['work'].update(upload_attempts=2, upload_bytes=21)
            cell['metrics'] = budget.measurements(data)
            failures = budget._overages(self.index, limits)
            for reason in ('cold_or_settling V1 resident_bytes: 41 > 40', 'measured V5 builds: 2 > 1',
                           'measured V5 uploads: 2 > 1', 'measured global upload_bytes: 101 > 100'):
                self.assertIn(cell['id'] + ' ' + reason, failures)
            proposed = budget.propose_limits(self.index, 'a' * 64, 'control')
            self.assertEqual(proposed['global_caps']['uploads'], 6)
            self.assertEqual(proposed['tiers'][0]['resident_bytes'], 41)
            self.assertEqual(proposed['tiers'][4]['builds'], 2)
            cell['metrics'] = self.checked['metrics']

    def test_reviewed_limits_accept_equal_and_refuse_one_over_in_both_phases(self):
        self.qualify()
        # Vary the reviewed file while keeping all source and evidence hashes fixed.
        limits = budget.decode((self.root / 'limits.json').read_bytes())
        for tier in (None, 0, 4):
            for key in ('resident_bytes', 'builds', 'uploads', 'upload_bytes'):
                changed = copy.deepcopy(limits)
                caps = changed['global_caps'] if tier is None else changed['tiers'][tier]
                caps[key] -= 1
                self.install(changed)
                with self.subTest(tier=tier, key=key), self.assertRaisesRegex(ValueError, key):
                    self.qualify()

    def install(self, limits):
        payload = budget.canonical(limits)
        (self.root / 'limits.json').write_bytes(payload)
        self.approval['limits_sha256'] = budget.digest(payload)
        self.section.update(limits_sha256=self.approval['limits_sha256'],
                            approval_sha256=budget.digest(budget.canonical(self.approval)))

    def test_even_rehashed_proposals_and_malformed_limits_are_refused(self):
        limits = budget.decode((self.root / 'limits.json').read_bytes())
        for mutate in (lambda d: d.update(status='proposed'), lambda d: d.pop('status'),
                       lambda d: d.update(run_kind='calibration'), lambda d: d['tiers'].pop(),
                       lambda d: d['tiers'].reverse(), lambda d: d['tiers'][0].update(builds=True),
                       lambda d: d['tiers'][0].update(resident_bytes=-1),
                       lambda d: d['global_caps'].update(upload_bytes=100.0),
                       lambda d: d['global_caps'].pop('uploads'), lambda d: d.update(extra=0),
                       lambda d: d.update(baseline_sha256='0' * 64)):
            changed = copy.deepcopy(limits)
            mutate(changed)
            self.install(changed)
            with self.subTest(change=changed), self.assertRaises(ValueError):
                self.qualify()

    def test_complete_synthetic_aggregation_requires_all_sources(self):
        self.qualify()
        self.index['cells'][0]['sources']['retained']['sha256'] = '0' * 64
        self.write_index()
        with self.assertRaisesRegex(ValueError, 'source identity'):
            self.qualify()

    def test_source_root_accepts_canonical_spelling_under_selected_alias(self):
        alias = self.root / 'selected-alias'
        directory_link(alias, self.root)
        try:
            budget.qualify_receipt(self.section, alias, self.approval, self.approval['revision'])
        finally:
            remove_directory_link(alias)

    def test_missing_budget_evidence_cannot_pass(self):
        for key in ('evidence', 'baseline', 'limits', 'approval_sha256', 'profile_id', 'limits_sha256', 'baseline_sha256'):
            with self.subTest(key=key):
                section = dict(self.section)
                section.pop(key)
                with self.assertRaises(ValueError):
                    budget.qualify_receipt(section, self.root, self.approval, self.approval['revision'])
        for key in self.approval:
            approval = dict(self.approval)
            approval.pop(key)
            with self.subTest(approval=key), self.assertRaises(ValueError):
                budget.qualify_receipt(self.section, self.root, approval, '1' * 40)
        with self.assertRaises(ValueError):
            budget.qualify_receipt(self.section, self.root, None, '1' * 40)

    def test_profile_or_revision_mismatch_fails(self):
        for key in ('profile_id', 'limits_sha256', 'baseline_sha256', 'approval_sha256'):
            section = dict(self.section, **{key: '0' * 64})
            with self.subTest(key=key), self.assertRaises(ValueError):
                budget.qualify_receipt(section, self.root, self.approval, '1' * 40)
        for revision in (None, '', '1234', '2' * 40):
            with self.subTest(revision=revision), self.assertRaises(ValueError):
                budget.qualify_receipt(self.section, self.root, self.approval, revision)
        for key in budget.APPROVAL_HASHES:
            approval = dict(self.approval, **{key: '0' * 64})
            section = dict(self.section, approval_sha256=budget.digest(budget.canonical(approval)))
            with self.subTest(approval=key), self.assertRaises(ValueError):
                budget.qualify_receipt(section, self.root, approval, '1' * 40)

    def test_qualification_requires_production_index_and_cells(self):
        for target in (self.index, self.index['cells'][1]):
            for value in ('calibration', 'unknown', None):
                target['run_kind'] = value
                self.write_index()
                with self.subTest(value=value), self.assertRaisesRegex(ValueError, 'production'):
                    self.qualify()
            target['run_kind'] = 'production'

    def test_headless_timing_only_allows_far_counter_review_within_floor(self):
        cell = self.index['cells'][-1]
        cell['verdict']['schema'] = budget.HEADLESS_TIMING
        cell['verdict']['floor']['verdict'] = 'unqualified'
        budget.validate_index(self.index, self.matrix, allow_headless=True)
        self.write_index()
        with self.assertRaisesRegex(ValueError, 'timing check failed'):
            self.qualify()
        cell['verdict']['floor']['p99_ms'] = budget.render_budget.FLOOR_MS + 0.01
        with self.assertRaisesRegex(ValueError, 'timing check failed'):
            budget.validate_index(self.index, self.matrix, allow_headless=True)

    def test_owner_approval_cannot_turn_calibration_into_a_production_baseline(self):
        payload = budget.canonical(dict(self.index, run_kind='calibration'))
        (self.root / 'baseline.json').write_bytes(payload)
        self.approval['baseline_sha256'] = budget.digest(payload)
        self.section.update(baseline_sha256=self.approval['baseline_sha256'],
                            approval_sha256=budget.digest(budget.canonical(self.approval)))
        with self.assertRaisesRegex(ValueError, 'production'):
            self.qualify()

    def test_single_failed_cell_blocks_acceptance(self):
        baseline = copy.deepcopy(self.index)
        for position in range(32):
            for state in ('fail', 'invalid', 'incomplete', 'unevaluated'):
                self.index = copy.deepcopy(baseline)
                self.index['cells'][position]['state'] = state
                self.write_index()
                with self.subTest(position=position, state=state), self.assertRaises(ValueError):
                    self.qualify()

    def test_omitted_duplicate_reordered_empty_and_failed_timing_cells_refuse(self):
        baseline = copy.deepcopy(self.index)
        cases = [[], baseline['cells'][:-1], baseline['cells'] + baseline['cells'][:1],
                 list(reversed(baseline['cells']))]
        duplicate = copy.deepcopy(baseline['cells'])
        duplicate[-1] = duplicate[0]
        cases.append(duplicate)
        for cells in cases:
            self.index['cells'] = cells
            self.write_index()
            with self.assertRaises(ValueError):
                self.qualify()
        self.index = baseline
        self.index['cells'][-1]['verdict']['floor']['verdict'] = 'fail'
        self.write_index()
        with self.assertRaisesRegex(ValueError, 'timing check failed'):
            self.qualify()

    def test_malformed_or_unapproved_floor_summary_refuses(self):
        actual = self.index['cells'][0]
        original = copy.deepcopy(actual['verdict'])
        for key, value in [('verdict', 'unevaluated'), ('limit_ms', 100), ('p99_ms', True),
                           ('p99_ms', -1), ('p99_ms', None), ('p99_ms', 10**400)]:
            actual['verdict'] = copy.deepcopy(original)
            actual['verdict']['floor'][key] = value
            self.write_index()
            with self.subTest(key=key, value=value), self.assertRaisesRegex(ValueError, 'timing check failed'):
                self.qualify()
        for value in (None, {}, {'schema': 'unknown', 'floor': original['floor']}):
            actual['verdict'] = value
            self.write_index()
            with self.subTest(verdict=value), self.assertRaises(ValueError):
                self.qualify()

    def test_source_refusals_and_unavailable_dependencies(self):
        baseline = copy.deepcopy(self.index)
        for key in ('fixture_sha256', 'capture_sha256', 'process', 'sources'):
            self.index = copy.deepcopy(baseline)
            self.index['cells'][0].pop(key)
            self.write_index()
            with self.subTest(key=key), self.assertRaises(ValueError):
                self.qualify()
        self.index = baseline
        self.write_index()
        with mock.patch.object(budget, 'dependencies', return_value=['commit/all-tier bake unavailable']):
            with self.assertRaisesRegex(ValueError, 'dependency unavailable'):
                self.qualify()
        for state in ('fail', 'incomplete'):
            with mock.patch.object(budget, 'evaluate', return_value=dict(self.checked, state=state)):
                with self.assertRaisesRegex(ValueError, 'timing/coverage'):
                    self.qualify()
        with mock.patch.object(budget, 'read', side_effect=PermissionError('denied')):
            with self.assertRaises(PermissionError):
                self.qualify()

    def test_partial_unknown_and_escaping_evidence_refuses(self):
        for path in ('index.json', 'baseline.json'):
            saved = (self.root / path).read_bytes()
            for payload in (b'{', b'[]', b'', b'{"x":NaN}'):
                (self.root / path).write_bytes(payload)
                with self.subTest(path=path, payload=payload), self.assertRaises(ValueError):
                    self.qualify()
            (self.root / path).write_bytes(saved)
        for reference in ('../index.json', 'C:index.json', '/index.json', '.', ''):
            with self.subTest(reference=reference), self.assertRaises(ValueError):
                budget.qualify_receipt(dict(self.section, evidence=reference), self.root,
                                       self.approval, '1' * 40)
        for source_root in ('', 'relative', str(self.root.parent)):
            self.index['evidence_root'] = source_root
            self.write_index()
            with self.subTest(source_root=source_root), self.assertRaises(ValueError):
                self.qualify()

    def test_unknown_approval_metadata_and_stale_matrix_refuse(self):
        for key, value in [('schema', 'unknown'), ('profile_id', ''), ('profile_id', 'legacy'),
                           ('profile_id', 'development'), ('profile_id', 'unavailable'),
                           ('profile_id', 'x' * 129), ('profile_id', []), ('limits_sha256', 'bad'),
                           ('limits_sha256', 1e38), ('extra', True)]:
            approval = dict(self.approval, **{key: value})
            with self.subTest(key=key, value=value), self.assertRaises(ValueError):
                budget.validate_approval(approval, '1' * 40)
        baseline = copy.deepcopy(self.index)
        for key, value in [('schema', 'unknown'), ('state', 'incomplete'), ('group_count', True),
                           ('group_count', 0), ('matrix_sha256', '0' * 64), ('matrix', {})]:
            self.index = dict(baseline, **{key: value})
            self.write_index()
            with self.subTest(index=key), self.assertRaises(ValueError):
                self.qualify()
        self.index = copy.deepcopy(baseline)
        # Python equality alone considers 400 and 400.0 identical; matrix
        # identity still covers the reporter's exact canonical representation.
        self.index['matrix']['warmup_frames'] = 400.0
        self.write_index()
        with self.assertRaisesRegex(ValueError, 'stale far budget evidence matrix'):
            self.qualify()

    def test_rehashed_process_override_and_native_identity_mismatch_refuse(self):
        import run_far_budget as runner
        actual = self.index['cells'][0]
        cell = budget.cells(self.matrix)[0]
        selected = runner.paths(self.root, cell)
        original = selected['receipt'].read_bytes()
        mutations = [lambda r: r['command'].append('--far-budget-unreviewed'),
                     lambda r: r['command'].append('--far-ladder-diagnostics'),
                     lambda r: r['client'].update(sha256_verified=False),
                     lambda r: r.update(outcome='timed_out'),
                     lambda r: r['systems_config'].update(sha256='0' * 64),
                     lambda r: r['client'].update(build_manifest_sha256='0' * 64),
                     lambda r: r.update(return_code=1), lambda r: r.pop('client_path')]
        for mutate in mutations:
            receipt = budget.decode(original)
            mutate(receipt)
            payload = budget.canonical(receipt)
            selected['receipt'].write_bytes(payload)
            actual['sources']['receipt']['sha256'] = budget.digest(payload)
            # Rehashing and editing all index claims must not confer approval.
            try:
                actual['process'] = runner.custody(self.root, cell, {
                    key: path.read_bytes() for key, path in selected.items() if key != 'log'})
            except ValueError:
                pass
            self.write_index()
            with self.subTest(mutation=mutations.index(mutate)), self.assertRaises((ValueError, KeyError)):
                self.qualify()

    def test_rehashed_override_maps_require_exact_systems_declaration(self):
        import run_far_budget as runner
        cell = budget.cells(self.matrix)[0]
        actual = self.index['cells'][0]
        selected = runner.paths(self.root, cell)
        original = budget.decode(selected['capture'].read_bytes())
        expected = original['debug_overrides']['active']
        variants = [None, [], {}, {'active': expected}, {'declared': expected},
                    {'active': {}, 'declared': {}},
                    {'active': expected, 'declared': expected, 'unknown': {}},
                    {'active': None, 'declared': None}]
        for override in ({**expected, 'LUMIN_TREE_IMPOSTORS': '0'},
                         {**expected, 'cli:--far-ladder-diagnostics': 'true'},
                         {'cli:--systems-config': 'other.json'}):
            variants.extend([{'active': override, 'declared': override},
                             {'active': override, 'declared': expected},
                             {'active': expected, 'declared': override}])
        for overrides in variants:
            data = dict(original, debug_overrides=overrides)
            payload = budget.canonical(data)
            selected['capture'].write_bytes(payload)
            selected['retained'].write_bytes(payload)
            receipt = budget.decode(selected['receipt'].read_bytes())
            receipt['capture_sha256'] = budget.digest(payload)
            selected['receipt'].write_bytes(budget.canonical(receipt))
            snapshots = {key: selected[key].read_bytes() for key in ('capture', 'retained', 'receipt')}
            actual['capture_sha256'] = budget.digest(payload)
            actual['process'] = runner.custody(self.root, cell, snapshots)
            for key, snapshot in snapshots.items():
                actual['sources'][key]['sha256'] = budget.digest(snapshot)
            self.write_index()
            with self.subTest(overrides=overrides), self.assertRaisesRegex(ValueError, 'capture overrides'):
                self.qualify()

    def test_source_paths_missing_files_wrong_types_and_changed_summaries_refuse(self):
        actual = self.index['cells'][0]
        baseline = copy.deepcopy(actual)
        for source in (None, {}, dict(path='../escape', sha256='a' * 64),
                       dict(path='C:escape', sha256='a' * 64)):
            actual['sources']['capture'] = source
            self.write_index()
            with self.subTest(source=source), self.assertRaises(ValueError):
                self.qualify()
        self.index['cells'][0] = baseline
        self.write_index()
        source = self.root / baseline['sources']['capture']['path']
        payload = source.read_bytes()
        source.unlink()
        with self.assertRaises(FileNotFoundError):
            self.qualify()
        source.mkdir()
        with self.assertRaises(ValueError):
            self.qualify()
        source.rmdir()
        source.write_bytes(payload)
        with mock.patch.object(budget, 'evaluate', return_value=dict(self.checked, metrics={'changed': True})):
            with self.assertRaisesRegex(ValueError, 'summary differs'):
                self.qualify()

    def test_approval_does_not_make_partial_baseline_complete(self):
        self.index['cells'].pop()
        payload = budget.canonical(self.index)
        (self.root / 'baseline.json').write_bytes(payload)
        self.approval['baseline_sha256'] = budget.digest(payload)
        self.section.update(baseline_sha256=self.approval['baseline_sha256'],
                            approval_sha256=budget.digest(budget.canonical(self.approval)))
        with self.assertRaisesRegex(ValueError, 'every matrix cell'):
            self.qualify()

    def test_rehashed_partial_and_wrong_type_captures_refuse(self):
        import run_far_budget as runner
        for position, payloads in ((0, (b'{', b'[]', b'null', b'1', b'"text"')),
                                   (1, (b'{"workload":[]}', b'{"workload":null}',
                                        b'{"workload":{"script":"changed"}}'))):
            cell = budget.cells(self.matrix)[position]
            actual = self.index['cells'][position]
            selected = runner.paths(self.root, cell)
            originals = {key: selected[key].read_bytes() for key in ('capture', 'retained', 'receipt')}
            original_summary = copy.deepcopy(actual)
            for payload in payloads:
                selected['capture'].write_bytes(payload)
                selected['retained'].write_bytes(payload)
                receipt = budget.decode(originals['receipt'])
                receipt['capture_sha256'] = budget.digest(payload)
                selected['receipt'].write_bytes(budget.canonical(receipt))
                snapshots = {key: selected[key].read_bytes() for key in originals}
                actual['capture_sha256'] = budget.digest(payload)
                actual['process'] = runner.custody(self.root, cell, snapshots)
                for key, snapshot in snapshots.items():
                    actual['sources'][key]['sha256'] = budget.digest(snapshot)
                self.write_index()
                with self.subTest(position=position, payload=payload), self.assertRaises(ValueError):
                    self.qualify()
            for key, original in originals.items():
                selected[key].write_bytes(original)
            self.index['cells'][position] = original_summary
            self.write_index()


def synthetic_capture(directory):
    data = budget_artifact()
    data['far_world'] = far_capture()['far_world']
    data['far_world']['diagnostics_binding'] = default_binding()
    for overrides in data['debug_overrides'].values():
        overrides['cli:--systems-config'] = str(directory / 'runtime/data/common/systems.json')
    text = '''luminumbra.traversal.v1
 duration_seconds 0.13333333333333333
 tick_rate 30
 speed_mps 8
 seed 424242
 preset default
 preset_revision 9
 preset_identity 94470a731111cfd6
 content_identity 16529643185356425388
 expected_ticks 4
 cold_cache true
 points 2
 point 8 80 8 0 -6
 point 488 80 8 0 -6
'''
    path = directory / 'workload.traversal'
    path.write_bytes(text.encode('utf-8'))
    manifest = render_contract.traversal_manifest(text)
    data['workload'].update({key: value for key, value in manifest.items() if key != 'path'})
    data['workload'].update(kind='traversal', script=text, actual_ticks=4,
        measured_duration_seconds=0.001,
        camera_samples=[render_contract.camera_sample(manifest, tick) for tick in range(1, 5)])
    matrix = budget.load_matrix()
    matrix.update(warmup_frames=2, measured_frames=4)
    cell = budget.cells(budget.load_matrix())[1]
    world = matrix['worlds'][0]
    width, height = map(int, cell['display'].split('x'))
    data.update(width=width, height=height, internal_width=width, internal_height=height)
    data['profile'].update(width=width, height=height)
    return data, matrix, cell, world, path


def enable_calibration(data):
    for overrides in data['debug_overrides'].values():
        overrides['cli:--far-ladder-diagnostics'] = 'true'
    authority = controls.session_authority()
    data['far_world']['diagnostics_binding'].update(enabled=True, attempted=True, attached=True,
                                                   epoch=authority['world_epoch'])
    for row in data['far_world']['frames']:
        row.update(authority)
    for row in data['far_budget']['frames']:
        row.update(world_epoch=authority['world_epoch'], target_serial=authority['target_serial'],
                   bake_generation=authority['committed_generation'])


class FarBudgetTests(unittest.TestCase):
    def test_headless_scripted_worlds_measure_without_qualifying_the_render_floor(self):
        matrix = budget.load_matrix()
        cells = budget.cells(matrix)
        matrix['warmup_frames'] = 2  # Short synthetic warmup from workload_artifact.
        for world in matrix['worlds'][2:]:
            script = budget.ROOT / world['script']
            kind = 'edit' if world['id'] == 'edited' else 'cave'
            data = budget_artifact(controls.workload_artifact(kind, script))
            data.update(width=3840, height=1600, internal_width=3840, internal_height=1600)
            data['profile'].update(width=3840, height=1600)
            data['settings']['effective_render'].update(
                width=3840, height=1600, window_mode='headless', window_visible=False,
                graphics=dict(base_preset='high', preset_revision=4, saved_overrides={},
                              session_overrides=dict(render_scale=1.0)))
            data['render_identity'] = render_contract.render_identity(data['settings'])
            template = far_capture()['far_world']['frames'][0]
            data['far_world'] = dict(diagnostics_binding=default_binding(), frames=[
                dict(template, frame=row['frame']) for row in data['frame_samples']])
            update_far_summary(data)
            with self.assertRaisesRegex(ValueError, 'headless'):
                render_contract.validate(data, matrix['renderer'], traversal=script)
            with self.assertRaisesRegex(ValueError, 'headless'):
                budget.render_budget.evaluate(data)
            cell = next(c for c in cells if c['world'] == world['id'] and c['workload'] == 'traversal')
            if kind == 'cave':
                # The rendering matrix checker must admit hidden checkpoint captures
                # with the requested profile and preset, without granting a floor.
                budget.validate_render_capture.validate(data, budget.Namespace(
                    profile='quality', width=3840, height=1600, warmup_frames=2,
                    workload_kind=kind, traversal=script, graphics_preset='high',
                    qualified_renderer=matrix['renderer'], position=None, yaw=None, pitch=None,
                    tod=None, fov=None, require_checkpoint=True))
            result = budget.evaluate(data, matrix, cell, world, script)
            self.assertEqual(result['state'], 'complete')
            self.assertEqual(result['verdict']['schema'], budget.HEADLESS_TIMING)
            with self.assertRaisesRegex(ValueError, 'gl_renderer'):
                budget.render_budget.verdict_passes(result['verdict'])
            self.assertEqual(result['metrics']['phases']['measured']['frames'], 1800)
            if kind == 'edit':
                settled = next(c for c in cells if c['world'] == 'edited' and c['workload'] == 'settled')
                data['far_budget']['frames'][501]['tiers'][2]['work']['build_attempts'] = 7
                result = budget.evaluate(data, matrix, settled, world, script)
                self.assertEqual(result['state'], 'complete')
                self.assertEqual(result['metrics']['edits']['scope'], 'live')
                phases = result['metrics']['phases']
                self.assertEqual(phases['measured']['frames'], 240)
                self.assertEqual(phases['cold_or_settling']['frames'], 1562)
                self.assertEqual(phases['cold_or_settling']['tiers'][2]['work']['build_attempts']['max'], 7)
                self.assertEqual(phases['measured']['tiers'][2]['work']['build_attempts']['max'], 1)
                last_edit = matrix['warmup_frames'] + data['workload']['actions'][-1]['tick'] - 1
                post_edit = [row for row in data['far_budget']['frames']
                             if row['timing_frame'] is not None and row['timing_frame'] > last_edit]
                for row in post_edit:
                    row['current_coverage'] = False
                with self.assertRaisesRegex(ValueError, 'no all-tier coverage'):
                    budget.validate_edits(data, matrix, cell, world)
                for row in post_edit:
                    row['current_coverage'] = True
                data['workload']['observations'][-1].update(settled=False, stream_queue_depth=1)
                with self.assertRaisesRegex(ValueError, 'settled camera or queues'):
                    budget.evaluate(data, matrix, settled, world, script)
                data['workload']['actions'][0]['modified_chunks'] = 0
                with self.assertRaisesRegex(ValueError, 'modified chunks'):
                    budget.evaluate(data, matrix, cell, world, script)

    def test_verified_low_content_hash_is_not_a_placeholder(self):
        for identity in ('0', '1', str(2**32 - 1), str(2**32), str(2**64 - 1)):
            matrix = budget.load_matrix()
            matrix['worlds'][0]['content_identity'] = identity
            with self.subTest(identity=identity):
                budget.validate_matrix(matrix)
                with tempfile.TemporaryDirectory() as directory:
                    data, matrix, cell, world, script = synthetic_capture(Path(directory))
                    original = world['content_identity']
                    world['content_identity'] = identity
                    data['workload']['content_identity'] = identity
                    text = data['workload']['script'].replace(
                        'content_identity ' + original, 'content_identity ' + identity)
                    data['workload']['script'] = text
                    script.write_text(text, encoding='utf-8')
                    self.assertEqual(budget.evaluate(data, matrix, cell, world, script)['state'],
                                     'complete')

    def test_unknown_content_identity_remains_incomplete_with_legacy_script_pin(self):
        for key in ('content_identity', 'preset_identity'):
            with self.subTest(key=key):
                matrix = budget.load_matrix()
                world = matrix['worlds'][1]
                world[key] = None
                cell = next(c for c in budget.cells(matrix)
                            if c['world'] == world['id'] and c['workload'] == 'traversal')
                reasons = budget.dependencies(world, cell)
                self.assertIn('native preset/content identity unavailable', reasons)
                # An absent identity never relaxes the remaining known bindings.
                world['seed'] = 1
                with self.assertRaisesRegex(ValueError, 'traversal fixture differs: seed'):
                    budget.dependencies(world, cell)

    def test_independently_sampled_memory_peak_may_lag_current_total(self):
        with tempfile.TemporaryDirectory() as directory:
            data, matrix, cell, world, script = synthetic_capture(Path(directory))
            for phase_row in (0, -1):
                for peak in (0, 1):
                    with self.subTest(row=phase_row, peak=peak):
                        data['far_budget']['frames'][phase_row]['tiers'][0]['memory']['peak_bytes'] = peak
                        self.assertEqual(budget.evaluate(data, matrix, cell, world, script)['state'],
                                         'complete')

    def test_matrix_requires_every_world_profile_display(self):
        matrix = budget.load_matrix()
        cells = budget.cells(matrix)
        self.assertEqual(len(cells), 32)
        self.assertEqual(len({(c['world'], c['profile'], c['display']) for c in cells}), 16)
        self.assertEqual(len({c['id'] for c in cells}), 32)
        for key in ('worlds', 'profiles', 'displays', 'workloads'):
            for position in range(len(matrix[key])):
                broken = copy.deepcopy(matrix)
                broken[key].pop(position)
                with self.subTest(key=key, position=position), self.assertRaises(ValueError):
                    budget.validate_matrix(broken)
        broken = copy.deepcopy(matrix)
        broken['worlds'][1] = broken['worlds'][0]
        with self.assertRaises(ValueError):
            budget.validate_matrix(broken)

    def test_committed_dependencies_are_pinned_or_explicitly_incomplete(self):
        matrix = budget.load_matrix()
        for cell in budget.cells(matrix):
            world = next(w for w in matrix['worlds'] if w['id'] == cell['world'])
            reasons = budget.dependencies(world, cell)
            self.assertEqual(reasons, [], cell['id'])
            self.assertFalse(world['content_identity_placeholder'])
            self.assertEqual(len(budget.fixture_identity(world)), 64)

    def test_placeholder_identities_are_blocked_and_never_ready(self):
        matrix = budget.load_matrix()
        for world in matrix['worlds']:
            world.update(content_identity_placeholder=True, blocked_by='unverified')
        for cell in budget.cells(matrix):
            world = next(w for w in matrix['worlds'] if w['id'] == cell['world'])
            with self.subTest(cell=cell['id']):
                self.assertIn('unverified', budget.dependencies(world, cell))

    def test_matrix_refuses_unblocked_placeholder_content_identity(self):
        matrix = budget.load_matrix()
        for world_id in ('mountains', 'cave-dense'):
            broken = copy.deepcopy(matrix)
            world = next(w for w in broken['worlds'] if w['id'] == world_id)
            world.update(content_identity='1', content_identity_placeholder=True)
            world['blocked_by'] = None
            with self.subTest(world=world_id), self.assertRaisesRegex(ValueError, 'placeholder'):
                budget.validate_matrix(broken)
            world['blocked_by'] = 'issue #1877 native content identity unverified'
            budget.validate_matrix(broken)
            world['content_identity'] = '14922126372934891479'
            world['blocked_by'] = None
            with self.subTest(world=world_id, high=True), self.assertRaisesRegex(ValueError, 'placeholder'):
                budget.validate_matrix(broken)
            world['content_identity_placeholder'] = False
            budget.validate_matrix(broken)

    def test_verified_content_hash_uses_the_full_uint64_range(self):
        matrix = budget.load_matrix()
        world = matrix['worlds'][0]
        for value in (0, 1, 2**32 - 1, 2**32, 2**64 - 1):
            with self.subTest(value=value):
                world['content_identity'] = str(value)
                settled = budget.cells(matrix)[0]
                self.assertEqual(budget.dependencies(world, settled), [])
        for value in ('', '00', '01', '-1', str(2**64), True):
            world['content_identity'] = value
            with self.subTest(value=value), self.assertRaises(ValueError):
                budget.validate_matrix(matrix)

    def test_placeholder_marker_is_required_and_boolean(self):
        matrix = budget.load_matrix()
        world = matrix['worlds'][0]
        world.pop('content_identity_placeholder', None)
        with self.assertRaises(ValueError):
            budget.validate_matrix(matrix)
        for marker in (None, 0, 1, 'false'):
            world['content_identity_placeholder'] = marker
            with self.subTest(marker=marker), self.assertRaises(ValueError):
                budget.validate_matrix(matrix)

    def test_fixture_hash_covers_dependencies_and_metadata(self):
        world = budget.load_matrix()['worlds'][0]
        identity = budget.fixture_identity(world)
        for key, value in [('seed', 1), ('pose', {'x': 1}), ('preset_identity', '1' * 16),
                           ('content_identity_placeholder', True),
                           ('inputs', {'data/common/atlas_biomes.json': 'a' * 64}), ('script_sha256', 'b' * 64)]:
            changed = copy.deepcopy(world)
            changed[key] = value
            self.assertNotEqual(identity, budget.fixture_identity(changed))

    def test_matrix_refuses_unknown_partial_and_invalid_values(self):
        matrix = budget.load_matrix()
        changes = [('schema', 'unknown'), ('worlds', []), ('warmup_frames', True),
                   ('renderer', 'other'), ('measured_frames', 0), ('extra', None)]
        for key, value in changes:
            broken = copy.deepcopy(matrix)
            broken[key] = value
            with self.subTest(key=key), self.assertRaises(ValueError):
                budget.validate_matrix(broken)
        for key, value in [('seed', 1e38), ('content_identity', '18446744073709551616'),
                           ('script', 'C:fixture'), ('script_sha256', None), ('preset', 'other'),
                           ('inputs', {}), ('pose', {'x': 0}), ('blocked_by', '')]:
            broken = copy.deepcopy(matrix)
            broken['worlds'][0][key] = value
            with self.subTest(key=key), self.assertRaises(ValueError):
                budget.validate_matrix(broken)

    def test_missing_inputs_incomplete_but_changed_or_escaping_inputs_refused(self):
        matrix = budget.load_matrix()
        world, cell = matrix['worlds'][0], budget.cells(matrix)[1]
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.assertIn('missing fixture input:', '\n'.join(budget.dependencies(world, cell, root)))
            changed = copy.deepcopy(world)
            changed['inputs'] = {'../escape': '0' * 64}
            with self.assertRaises(ValueError):
                budget.dependencies(changed, cell, root)
        changed = copy.deepcopy(world)
        changed['inputs']['data/common/atlas_biomes.json'] = '0' * 64
        with self.assertRaisesRegex(ValueError, 'identity differs'):
            budget.dependencies(changed, cell)
        changed = copy.deepcopy(world)
        changed['script_sha256'] = '0' * 64
        with self.assertRaisesRegex(ValueError, 'traversal identity'):
            budget.dependencies(changed, cell)
        changed = copy.deepcopy(world)
        changed['seed'] = 1
        with self.assertRaisesRegex(ValueError, 'traversal fixture'):
            budget.dependencies(changed, cell)

    def test_json_bounds_duplicates_nonfinite_partial_and_depth(self):
        for payload in (b'{', b'{"a":1,"a":2}', b'{"a":NaN}', b'[' * 65 + b']' * 65, b'\xff'):
            with self.subTest(payload=payload[:25]), self.assertRaises(ValueError):
                budget.decode(payload)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'large').write_bytes(b'12345')
            with self.assertRaisesRegex(ValueError, 'oversized'):
                budget.read(root, 'large', 4)
            (root / 'folder').mkdir()
            with self.assertRaises(ValueError):
                budget.read(root, 'folder', 4)
        self.assertEqual(budget.decode(b'\xef\xbb\xbf{\r\n"a":1\r\n}'), {'a': 1})

    def test_hitch_join_uses_originating_frame(self):
        data = budget_artifact()
        # Simulate delayed timing attribution. Several render rows may identify the
        # same originating sample; none may be joined by their render-frame index.
        data['frame_samples'][0]['frame_wall_ms'] = 40
        data['far_budget']['frames'][2]['tiers'][0]['work']['build_attempts'] = 7
        data['far_budget']['frames'][3]['tiers'][0]['work']['build_attempts'] = 13
        result = budget.measurements(data)
        self.assertEqual(len(result['hitches']), 1)
        hitch = result['hitches'][0]
        self.assertEqual((hitch['timing_frame'], hitch['render_frame']), (2, 3))
        self.assertEqual(hitch['tiers'][0]['work']['build_attempts'], 7)
        self.assertEqual(result['phases']['cold_or_settling']['frames'], 2)
        self.assertEqual(result['phases']['measured']['frames'], 4)
        self.assertEqual(result['fills'][0]['elapsed_from_origin_ms'], 20)
        self.assertEqual(result['fills'][0]['elapsed_from_acceptance_ms'], 10)
        self.assertEqual(result['fills'][0]['tier_elapsed_ms'], [20, 10, 10, 10, 10])
        data['far_budget']['frames'][1].update(timing_frame=2, phase='measured')
        joined = budget.measurements(data)['hitches']
        self.assertEqual([row['render_frame'] for row in joined], [2, 3])
        self.assertTrue(all(row['timing_frame'] == 2 for row in joined))

    def test_summaries_preserve_tier_peaks_attempts_failures_and_draws(self):
        data = budget_artifact()
        tier = data['far_budget']['frames'][0]['tiers'][0]
        tier['memory'].update(cpu_bytes=80, gpu_bytes=20, total_bytes=100, peak_bytes=120)
        tier['work'].update(build_attempts=9, rejected=2, upload_bytes=60, successful_upload_bytes=20)
        tier.update(draws=4, indices=12)
        result = budget.measurements(data)['phases']['cold_or_settling']
        self.assertEqual(result['combined_resident_peak_bytes'], 220)
        first = result['tiers'][0]
        self.assertEqual(first['memory_peaks']['total_bytes'], 100)
        self.assertEqual(first['memory_peaks']['peak_bytes'], 120)
        self.assertEqual(first['work']['build_attempts']['max'], 9)
        self.assertEqual(first['work']['successful_upload_bytes']['max'], 20)
        self.assertEqual(first['draws']['draws']['max'], 4)
        self.assertEqual(result['resident_peaks'], dict(cpu_bytes=120, gpu_bytes=100, total_bytes=220))

    def test_hitch_boundary_and_missing_cold_phase(self):
        data = budget_artifact()
        data['frame_samples'][0]['frame_wall_ms'] = 16.67
        self.assertEqual(budget.measurements(data)['hitches'], [])
        data['frame_samples'][0]['frame_wall_ms'] = 16.670001
        self.assertEqual(len(budget.measurements(data)['hitches']), 1)
        with tempfile.TemporaryDirectory() as directory:
            data, matrix, cell, world, script = synthetic_capture(Path(directory))
            for row in data['far_budget']['frames'][:2]:
                row.update(phase='measured', timing_frame=2)
            with self.assertRaisesRegex(ValueError, 'cold/settling phase is missing'):
                budget.evaluate(data, matrix, cell, world, script)

    def test_missing_bake_or_legacy_fallback_cannot_qualify(self):
        with tempfile.TemporaryDirectory() as directory:
            data, matrix, cell, world, script = synthetic_capture(Path(directory))
            self.assertEqual(budget.evaluate(data, matrix, cell, world, script)['state'], 'complete')
            edited = matrix['worlds'][-1]
            with self.assertRaises(ValueError):
                budget.evaluate(data, matrix, dict(cell, world='edited'), edited, script)
            for changes in (dict(effective_mode='legacy'), dict(requested_mode='legacy'),
                            dict(content_identity='00'), dict(refusal='ImmutableAuthorityUnavailable'),
                            dict(suppressed=True, submission_refusal='DrawRejected')):
                broken = copy.deepcopy(data)
                broken['far_world']['frames'][0].update(changes)
                update_far_summary(broken)
                with self.subTest(changes=changes), self.assertRaises(ValueError):
                    budget.evaluate(broken, matrix, cell, world, script)
            self.assertTrue(any('commit' in r for r in budget.dependencies(
                edited, dict(cell, world='edited'), require_saved=True)))

    def test_production_accepts_only_current_bound_session_authority(self):
        with tempfile.TemporaryDirectory() as directory:
            data, matrix, cell, world, script = synthetic_capture(Path(directory))
            enable_calibration(data)
            for overrides in data['debug_overrides'].values():
                del overrides['cli:--far-ladder-diagnostics']
            far = data['far_world']
            far['session_binding'] = far['diagnostics_binding']
            far['diagnostics_binding'] = default_binding()
            self.assertEqual(budget.evaluate(data, matrix, cell, world, script)['state'], 'complete')
            for mutate in (lambda d: d['far_world'].pop('session_binding'),
                           lambda d: d['far_world']['session_binding'].update(attached=False),
                           lambda d: d['far_world']['session_binding'].update(epoch=13),
                           lambda d: d['far_world']['frames'][1].update(latest_target_ready=False),
                           lambda d: d['far_world']['frames'][1].update(serving_serial=6),
                           lambda d: d['far_budget']['frames'][0].update(world_epoch=13)):
                broken = copy.deepcopy(data)
                mutate(broken)
                with self.assertRaises(ValueError):
                    budget.evaluate(broken, matrix, cell, world, script)

    def test_production_rejects_diagnostics_even_with_valid_ladder_frames(self):
        with tempfile.TemporaryDirectory() as directory:
            data, matrix, cell, world, script = synthetic_capture(Path(directory))
            for binding in (None, dict(default_binding(), enabled=True),
                            dict(default_binding(), error='disabled'),
                            dict(default_binding(), refusal='HostAttachFailed'),
                            dict(default_binding(), enabled=True, attempted=True, attached=True, epoch=12),
                            dict(default_binding(), enabled=True, attempted=True, refused=True,
                                 refusal='None', error='host attach failed', epoch=12)):
                broken = copy.deepcopy(data)
                if binding is None:
                    del broken['far_world']['diagnostics_binding']
                else:
                    broken['far_world']['diagnostics_binding'] = binding
                with self.subTest(binding=binding), self.assertRaises(ValueError):
                    budget.evaluate(broken, matrix, cell, world, script)
            for overrides in data['debug_overrides'].values():
                overrides['cli:--far-ladder-diagnostics'] = 'true'
            with self.assertRaises(ValueError):
                budget.evaluate(data, matrix, cell, world, script)
            enable_calibration(data)
            with self.assertRaises(ValueError):
                budget.evaluate(data, matrix, cell, world, script)

    def test_calibration_requires_attached_current_session_for_every_frame(self):
        with tempfile.TemporaryDirectory() as directory:
            data, matrix, cell, world, script = synthetic_capture(Path(directory))
            enable_calibration(data)
            def evaluate(capture):
                return budget.evaluate(capture, matrix, cell, world, script, calibration=True)

            self.assertEqual(evaluate(data)['state'], 'complete')
            for changes in (dict(attached=False), dict(attached=False, refused=True),
                            dict(error='failed'), dict(refusal='HostAttachFailed'), dict(epoch=0),
                            dict(epoch=13)):
                broken = copy.deepcopy(data)
                broken['far_world']['diagnostics_binding'].update(changes)
                with self.subTest(binding=changes), self.assertRaises(ValueError):
                    evaluate(broken)
            for changes in (dict(authority_kind='fixture', content_identity='43'),
                            dict(effective_mode='legacy'), dict(requested_mode='legacy'),
                            dict(refusal='AdmissionFailed'), dict(suppressed=True),
                            dict(world_epoch=13), dict(manifest_fingerprint='0'),
                            dict(latest_target_ready=False), dict(serving_serial=6),
                            dict(serving_committed_generation=8), dict(source_error=1), dict(capture_error=1)):
                broken = copy.deepcopy(data)
                broken['far_world']['frames'][1].update(changes)
                update_far_summary(broken)
                with self.subTest(frame=changes), self.assertRaises(ValueError):
                    evaluate(broken)
            for override in (None, 'false'):
                broken = copy.deepcopy(data)
                for overrides in broken['debug_overrides'].values():
                    if override is None:
                        overrides.pop('cli:--far-ladder-diagnostics')
                    else:
                        overrides['cli:--far-ladder-diagnostics'] = override
                with self.subTest(override=override), self.assertRaises(ValueError):
                    evaluate(broken)

    def test_calibration_rejects_budget_observations_from_unbound_cohorts(self):
        with tempfile.TemporaryDirectory() as directory:
            data, matrix, cell, world, script = synthetic_capture(Path(directory))
            enable_calibration(data)
            for changes in (dict(world_epoch=13), dict(target_serial=0)):
                broken = copy.deepcopy(data)
                for row in broken['far_budget']['frames']:
                    row.update(changes)
                with self.subTest(changes=changes), self.assertRaises(ValueError):
                    budget.evaluate(broken, matrix, cell, world, script, calibration=True)

    def test_independent_pool_peak_may_lag_the_sampled_total(self):
        with tempfile.TemporaryDirectory() as directory:
            data, matrix, cell, world, script = synthetic_capture(Path(directory))
            memory = data['far_budget']['frames'][0]['tiers'][0]['memory']
            memory.update(cpu_bytes=80, gpu_bytes=20, total_bytes=100, peak_bytes=41)
            result = budget.evaluate(data, matrix, cell, world, script)
            self.assertEqual(result['state'], 'complete')
            peaks = result['metrics']['phases']['cold_or_settling']['tiers'][0]['memory_peaks']
            self.assertEqual((peaks['total_bytes'], peaks['peak_bytes']), (100, 41))

    def test_capture_binding_and_malformed_inputs_cannot_pass(self):
        with tempfile.TemporaryDirectory() as directory:
            data, matrix, cell, world, script = synthetic_capture(Path(directory))
            mutations = [lambda d: d.update(width=3440), lambda d: d.update(warmup_frames=3),
                lambda d: d['profile'].update(name='performance'),
                lambda d: d['workload'].update(seed=1), lambda d: d.pop('far_world'),
                lambda d: d.pop('far_budget'), lambda d: d['frame_samples'].pop(),
                lambda d: d['far_budget']['frames'][0]['tiers'][0]['memory'].update(total_bytes=99),
                lambda d: d['far_budget']['frames'][0]['tiers'][0]['memory'].update(peak_bytes=-1)]
            for mutate in mutations:
                broken = copy.deepcopy(data)
                mutate(broken)
                with self.subTest(mutation=mutations.index(mutate)), self.assertRaises(ValueError):
                    budget.evaluate(broken, matrix, cell, world, script)
            missing_identity = dict(world, preset_identity=None)
            with self.assertRaisesRegex(ValueError, 'unavailable'):
                budget.evaluate(data, matrix, cell, missing_identity, script)

    def test_floor_failure_stays_failed(self):
        with tempfile.TemporaryDirectory() as directory:
            data, matrix, cell, world, script = synthetic_capture(Path(directory))
            # Keep the full render validity check while changing the actual measured
            # frame input and recomputing its recorded distribution and mean.
            data['frame_samples'][0]['frame_wall_ms'] = 40
            values = [row['frame_wall_ms'] for row in data['frame_samples']]
            data['distribution']['frame_wall_ms'] = dict(budget.distribution(values, 'ms'), unavailable_count=0)
            data['avg']['frame_wall_ms'] = sum(values) / len(values)
            result = budget.evaluate(data, matrix, cell, world, script)
            self.assertEqual(result['state'], 'fail')
            self.assertEqual(result['verdict']['floor']['verdict'], 'fail')

    def test_settled_capture_keeps_pose_geometry_and_queue_checks(self):
        with tempfile.TemporaryDirectory() as directory:
            data, matrix, cell, world, _ = synthetic_capture(Path(directory))
            cell = dict(cell, workload='settled')
            world = dict(world, pose=dict(x=0.0, y=0.0, z=0.0, yaw=0.0, pitch=0.0))
            data['workload'] = dict(kind='fixed_view', expected_frames=4,
                **{key: world[key] for key in ('preset', 'preset_revision', 'preset_identity', 'content_identity', 'seed')})
            report = controls.RenderContractTests().report_capture()
            report.update(data)
            report['camera']['fov'] = 45
            report['capture_context']['time_of_day_at_report'] = 0.04
            for name in ('geometry', 'instanced_static_mesh'):
                projection = report['render_uniforms'][name]['projection']
                projection[5] = 1 / math.tan(math.radians(45) / 2)
                projection[0] = projection[5] * report['height'] / report['width']
            report['render_uniforms']['lighting']['u_sun.direction'] = [math.sin(2 * math.pi * 0.04), -math.cos(2 * math.pi * 0.04), 0]
            report['streaming'] = dict(terrain_draws=1, generation_pending=0, meshing_pending=0, terrain_uploads_pending=0)
            report['camera_chunk'] = dict(resident=True)
            mutations = [lambda d: d['camera'].update(position=[1, 0, 0]),
                         lambda d: d['streaming'].update(terrain_draws=0),
                         lambda d: d['streaming'].update(generation_pending=1),
                         lambda d: d['camera_chunk'].update(resident=False),
                         lambda d: d['render_uniforms']['geometry'].update(available=False)]
            for calibration in (False, True):
                if calibration:
                    enable_calibration(report)
                checked = budget.evaluate(report, matrix, cell, world, calibration=calibration)
                self.assertEqual(checked['state'], 'complete')
                for mutate in mutations:
                    broken = copy.deepcopy(report)
                    mutate(broken)
                    with self.subTest(calibration=calibration, mutation=mutations.index(mutate)):
                        with self.assertRaises(ValueError):
                            budget.evaluate(broken, matrix, cell, world, calibration=calibration)

    def test_incomplete_cold_and_refill_evidence_refused(self):
        data = budget_artifact()
        data['far_budget']['fills'][0]['status'] = 'timeout'
        with self.assertRaises(ValueError):
            budget.measurements(data)
        with tempfile.TemporaryDirectory() as directory:
            data, matrix, cell, world, script = synthetic_capture(Path(directory))
            last = data['far_budget']['frames'][-1]
            last.update(event=1, current_coverage=False)
            last['tiers'][0].update(current_coverage=False, covering=0, settled=0, pending=1)
            data['far_budget']['fills'].append(dict(event=1, kind='refill', origin_ms=50,
                accepted_ms=60, completed_ms=None, status='incomplete',
                tier_completed_ms=[None, 60, 60, 60, 60]))
            result = budget.evaluate(data, matrix, cell, world, script)
            self.assertEqual(result['state'], 'incomplete')
            self.assertIsNone(result['metrics']['fills'][-1]['completed_ms'])
            self.assertIn('incomplete or timed out fill', result['reasons'])

    def test_incomplete_cold_fill_retains_measured_peaks_without_qualifying(self):
        with tempfile.TemporaryDirectory() as directory:
            data, matrix, cell, world, script = synthetic_capture(Path(directory))
            for row in data['far_budget']['frames']:
                row['current_coverage'] = False
                for tier in row['tiers']:
                    tier.update(current_coverage=False, covering=0, settled=0, pending=1)
            data['far_budget']['fills'][0].update(completed_ms=None, status='incomplete',
                                                tier_completed_ms=[None] * 5)
            result = budget.evaluate(data, matrix, cell, world, script)
            self.assertEqual(result['state'], 'incomplete')
            self.assertEqual(result['metrics']['phases']['measured']['combined_resident_peak_bytes'], 150)
            self.assertIsNone(result['metrics']['fills'][0]['elapsed_from_origin_ms'])
        data = budget_artifact()
        data['far_budget']['frames'][2]['timing_frame'] = 999
        with self.assertRaises(ValueError):
            budget.measurements(data)


if __name__ == '__main__':
    unittest.main()
