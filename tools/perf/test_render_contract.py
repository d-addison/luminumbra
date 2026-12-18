#!/usr/bin/env python3
"""Measurement validity tests, run in the existing cross-platform Python CI lane."""
import argparse
import copy
import json
import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import perf
import render_contract as contract
import validate_render_capture as capture
from test_perf import (default_binding, far_capture, refused_diagnostics_capture,
                       update_far_summary, v2_diagnostics_capture)

FIXTURES = Path(__file__).parent / 'fixtures'
QUALIFIED = 'NVIDIA GeForce RTX 5070 Ti'


def isolated_script(path, *arguments):
    return [sys.executable, '-I', '-B', '-c',
            'import runpy,sys; sys.path.insert(0,sys.argv.pop(1)); script=sys.argv.pop(1); sys.argv[0]=script; runpy.run_path(script,run_name="__main__")',
            str(Path(path).parent), str(path), *arguments]


def artifact():
    """Synthetic positive control; every number is an oracle input, not a capture."""
    rows = []
    for frame, gpu in enumerate([3.0, 4.0, 6.0, 12.0], 2):
        passes = {name: {'issued': False, 'ms': None} for name in contract.PASSES}
        passes['gbuffer'] = {'issued': True, 'ms': gpu - 1}
        rows.append(dict(frame=frame, gpu_frame=frame, frame_wall_ms=gpu + 2,
                         cpu_submit_ms=2.0, present_ms=gpu, gpu_frame_ms=gpu,
                         gpu_pass_sum_ms=gpu - 1, passes=passes))
    data = {'schema': contract.SCHEMA, 'frames': len(rows), 'warmup_frames': 2,
            'width': 1280, 'height': 720, 'render_scale': 1.0,
            'internal_width': 1280, 'internal_height': 720, 'gpu_timers_supported': True,
            'frame_samples': rows, 'far_world': far_capture()['far_world'],
            'adapter': {'vendor': 'NVIDIA Corporation', 'renderer': QUALIFIED, 'version': '4.5 synthetic fixture'},
            'profile': {'name': 'quality', 'render_scale': 1.0, 'width': 1280, 'height': 720},
            'debug_overrides': {'active': {}, 'declared': {}},
            'settings': {'effective_render': {'window_mode': 'windowed', 'window_visible': True}},
            'excluded_windows': [{'first_frame': 0, 'last_frame': 1, 'reason': 'warmup'},
                                 {'first_frame': 6, 'last_frame': 6, 'reason': 'report and optional screenshot'}],
            'workload': {'kind': 'fixed_view', 'seed': 424242, 'preset': 'default',
                         'preset_revision': 6, 'preset_identity': '0000000000000000',
                         'content_identity': '0', 'expected_frames': len(rows)},
            'avg': {}, 'avg_ms': {}, 'distribution': {}}
    data['gl_renderer'] = dict(data['adapter'], software=False)
    for name in contract.METRICS:
        summary = perf.summarize([row[name] for row in rows], 'ms')
        data['distribution'][name] = {key: summary[key] for key in contract.STATS}
        data['distribution'][name].update(unit='ms', sample_count=len(rows), unavailable_count=0)
        data['avg'][name] = sum(row[name] for row in rows) / len(rows)
    for name in contract.PASSES:
        data['avg_ms'][name] = sum(row['passes'][name]['ms'] or 0 for row in rows) / len(rows)
    data['avg_ms']['total'] = data['avg']['gpu_pass_sum_ms']
    data['avg_ms']['ssao_total'] = 0
    return data


def budget_artifact(data=None):
    """Synthetic complete cold phase followed by the existing timing window."""
    data = artifact() if data is None else data
    tiers = [dict(tier=index, current_coverage=True, wanted=1, covering=1, settled=1,
                  pending=0, building=0, ready=0, draws=1, indices=3, draw_refusals=0,
                  memory=dict(limit=1000, cpu_bytes=10, gpu_bytes=20, total_bytes=30,
                              peak_bytes=40, admission_refusals=0),
                  work=dict(build_attempts=1, dispatched=1, completed=1, upload_attempts=1,
                            uploaded=1, upload_bytes=20, successful_upload_bytes=20,
                            rejected=0, evicted=0)) for index in range(1, 6)]
    rows = []
    timings = [None, None] + [sample['frame'] for sample in data['frame_samples']
                             if any(timer['issued'] for timer in sample['passes'].values())]
    for frame, timing in enumerate(timings, 1):
        rows.append(dict(render_frame=frame, timing_frame=timing,
                         phase='measured' if timing is not None else 'cold_or_settling',
                         elapsed_ms=frame * 10, render_wall_ms=10, event=0,
                         world_epoch=1, target_serial=1, target_cohort='42',
                         content_identity='43', bake_generation=0, accepted=True,
                         current_coverage=frame >= 2, tiers=copy.deepcopy(tiers)))
    rows[0]['tiers'][0].update(current_coverage=False, covering=0, settled=0, pending=1)
    data['far_budget'] = dict(schema='luminumbra.far_budget.v1', origin='before_first_advancement',
                              origin_ms=0, deadline_ms=90000, storage_complete=True, frames=rows,
                              fills=[dict(event=0, kind='cold', origin_ms=0, accepted_ms=10,
                                          completed_ms=20, status='complete',
                                          tier_completed_ms=[20, 10, 10, 10, 10])])
    return data


def args(**overrides):
    result = dict(position=None, yaw=None, pitch=None, tod=None, fov=None,
                  qualified_renderer=QUALIFIED, qualified_vendor=None,
                  traversal=None, workload_manifest=None, require_controller=False,
                  require_distinct_controller=False, require_geometry=False,
                  require_settled=False, require_camera_chunk=False)
    result.update(overrides)
    return argparse.Namespace(**result)


def session_authority():
    return dict(authority_kind='session', content_identity='0', world_epoch=12,
                committed_generation=9, serving_committed_generation=9,
                serving_serial=7, target_serial=7, manifest_fingerprint='18446744073709551615',
                latest_target_ready=True, source_error=0, capture_error=0, refresh_work=None)


def refresh_pass_statistics(data):
    values = [row['gpu_pass_sum_ms'] for row in data['frame_samples']]
    summary = perf.summarize(values, 'ms')
    data['distribution']['gpu_pass_sum_ms'].update({key: summary[key] for key in contract.STATS})
    data['avg']['gpu_pass_sum_ms'] = sum(values) / len(values)
    for name in contract.PASSES:
        data['avg_ms'][name] = sum(row['passes'][name]['ms'] or 0
                                   for row in data['frame_samples']) / len(values)
    data['avg_ms']['total'] = data['avg']['gpu_pass_sum_ms']


def resolve_software_pass_timers(data):
    """Give a software-GL capture's unresolved pass timers synthetic zero durations.

    Software rasterizers cannot attribute per-pass GPU time, so a retained
    llvmpipe capture reports issued passes with no duration. Plumbing tests
    validate such a capture through an in-memory hardware-identity fixture,
    and this keeps that fixture self-consistent. The retained capture itself,
    and every hardware capture, keep failing the unmodified contract.
    """
    if data['gl_renderer']['software'] is not True:
        raise ValueError('only a software-GL capture may have unresolved pass timers synthesized')
    rows = data['frame_samples']
    pass_names = contract.PASSES
    if rows and any(name in rows[0]['passes'] for name in contract.GPU_STAGES):
        pass_names += contract.GPU_STAGES
    for row in rows:
        total = 0.0
        for name in pass_names:
            timer = row['passes'][name]
            if timer['issued'] and timer['ms'] is None:
                timer['ms'] = 0.0
            if timer['issued'] and name not in contract.GPU_SUBSTAGES:
                total += timer['ms']
        row.pop('gpu_timer_unavailable', None)
        row['gpu_pass_sum_ms'] = total
        if row['gpu_frame_ms'] is None:
            row['gpu_frame_ms'] = total
    for name in contract.METRICS:
        values = [row[name] for row in rows]
        summary = perf.summarize(values, 'ms')
        block = data['distribution'][name]
        block.update({key: summary[key] for key in contract.STATS})
        block.update(unit='ms', sample_count=len(rows), unavailable_count=0)
        data['avg'][name] = sum(values) / len(rows)
    for name in pass_names:
        data['avg_ms'][name] = sum(row['passes'][name]['ms'] or 0 for row in rows) / len(rows)
    data['avg_ms']['total'] = data['avg']['gpu_pass_sum_ms']
    data['avg_ms']['ssao_total'] = data['avg_ms'].get('ssao', 0) + data['avg_ms'].get('ssao_blur', 0)
    return data


class RenderContractTests(unittest.TestCase):
    def test_gpu_unavailable_diagnostics_explain_null_pass_sum(self):
        data = artifact()
        row = data['frame_samples'][0]
        row['passes']['gbuffer']['ms'] = None
        row['gpu_pass_sum_ms'] = None
        row['gpu_timer_unavailable'] = {'gbuffer': 'equal_pair_without_advancing_frame'}
        with self.assertRaisesRegex(ValueError, 'frame 2.*gbuffer=equal_pair_without_advancing_frame'):
            contract.validate(data, QUALIFIED)

    def test_gpu_diagnostic_schema_rejects_unknown_or_inconsistent_rules(self):
        for diagnostic in (None, [], {'missing': 'zero_pair'}, {'gbuffer': 'unknown'},
                           {'gbuffer': 'zero_pair'}, {'frame': 'zero_pair'}, {'gbuffer': None}):
            data = artifact()
            data['frame_samples'][0]['gpu_timer_unavailable'] = diagnostic
            with self.subTest(diagnostic=diagnostic), self.assertRaisesRegex(ValueError, 'GPU timer diagnostic'):
                contract.validate(data, QUALIFIED)
        data = artifact()
        data['frame_samples'][0]['passes']['gbuffer']['ms'] = None
        data['frame_samples'][0]['gpu_timer_unavailable'] = {}
        with self.assertRaisesRegex(ValueError, 'GPU timer diagnostic'):
            contract.validate(data, QUALIFIED)

    def test_gpu_diagnostics_refuse_malformed_pass_objects(self):
        for malformed in (None, [], 0, 'invalid'):
            data = artifact()
            data['frame_samples'][0]['passes']['gbuffer'] = malformed
            with self.subTest(malformed=malformed), self.assertRaisesRegex(ValueError, 'pass timer'):
                contract.validate(data, QUALIFIED)

    def test_gpu_diagnostics_accept_complete_empty_map_and_all_known_rules(self):
        data = artifact()
        for row in data['frame_samples']:
            row['gpu_timer_unavailable'] = {}
        contract.validate(data, QUALIFIED)
        for reason in ('unsupported_or_unresolved', 'invalid_counter_width', 'timestamp_out_of_width',
                       'zero_pair', 'equal_pair_without_advancing_frame', 'reversed_pair',
                       'accumulated_non_finite', 'repeated_endpoint', 'missing_endpoint'):
            broken = copy.deepcopy(data)
            row = broken['frame_samples'][0]
            row['gpu_frame_ms'] = None
            row['gpu_pass_sum_ms'] = None
            row['passes']['gbuffer']['ms'] = None
            row['gpu_timer_unavailable'] = {'frame': reason, 'gbuffer': reason}
            with self.subTest(reason=reason), self.assertRaisesRegex(ValueError, 'frame 2.*gbuffer=' + reason):
                contract.validate(broken, QUALIFIED)

    def test_diagnostics_binding_refusal_runs_through_v3_and_capture_validator(self):
        data = artifact()
        refused = refused_diagnostics_capture()
        refused['gl_renderer'] = data['gl_renderer']
        templates = data['frame_samples']
        data.update(refused)
        data['frame_samples'] = [dict(copy.deepcopy(templates[index % len(templates)]),
                                     frame=400 + index, gpu_frame=400 + index)
                                 for index in range(240)]
        data['excluded_windows'] = [dict(first_frame=0, last_frame=399, reason='warmup'),
                                   dict(first_frame=640, last_frame=640,
                                        reason='report and optional screenshot')]
        data['workload']['expected_frames'] = 240
        for name in contract.METRICS:
            values = [row[name] for row in data['frame_samples']]
            summary = perf.summarize(values, 'ms')
            data['distribution'][name].update({key: summary[key] for key in contract.STATS})
            data['distribution'][name]['sample_count'] = 240
            data['avg'][name] = sum(values) / len(values)
        data['debug_overrides']['declared'] = dict(data['debug_overrides']['active'])
        for reader in (lambda document: contract.validate(document, QUALIFIED),
                       lambda document: capture.validate(document, args())):
            with self.assertRaisesRegex(ValueError, 'Source capture membership exceeds its limit'):
                reader(data)
            # A complete capture with the flag absent remains accepted by both readers.
            control = copy.deepcopy(data)
            control['debug_overrides'] = dict(active={}, declared={})
            control['far_world']['diagnostics_binding'] = default_binding()
            reader(control)
            control['far_world']['diagnostics_binding'] = copy.deepcopy(
                data['far_world']['diagnostics_binding'])
            control['debug_overrides'] = copy.deepcopy(data['debug_overrides'])
            control['far_world']['frames'][-1]['effective_mode'] = 'ladder'
            update_far_summary(control)
            reader(control)

    def test_v2_diagnostics_binding_is_validated_without_debug_overrides(self):
        v2_args = args(position=[0, 0, 0], yaw=0, pitch=0, tod=0, qualified_renderer=None)
        diagnostics = v2_diagnostics_capture()
        v2 = self.report_capture()
        v2.update(frames=240, warmup_frames=400, far_world=diagnostics['far_world'])
        self.assertNotIn('debug_overrides', v2)
        with self.assertRaisesRegex(ValueError, 'Source capture membership exceeds its limit'):
            capture.validate(v2, v2_args)
        control = copy.deepcopy(v2)
        control['far_world']['diagnostics_binding'] = default_binding()
        self.assertEqual(capture.validate(control, v2_args)['verdict'], 'PASS')
        control = copy.deepcopy(v2)
        control['far_world']['frames'][-1]['effective_mode'] = 'ladder'
        update_far_summary(control)
        self.assertEqual(capture.validate(control, v2_args)['verdict'], 'PASS')

    def test_session_baseline_rejects_stale_or_missing_authority(self):
        data = artifact()
        data['far_world'] = far_capture()['far_world']
        authority = session_authority()
        for row in data['far_world']['frames']:
            row.update(authority)
        readers = (lambda document: perf.validate_far_world_reporting(document, ladder_baseline=True),
                   lambda document: capture.validate(document, args(ladder_baseline=True)),
                   lambda document: contract.validate(document, QUALIFIED, ladder_baseline=True))
        for reader in readers:
            reader(data)
        v2 = self.report_capture()
        v2.update(frames=4, warmup_frames=2, far_world=copy.deepcopy(data['far_world']))
        v2_args = args(position=[0, 0, 0], yaw=0, pitch=0, tod=0,
                       qualified_renderer=None, ladder_baseline=True)
        self.assertEqual(capture.validate(v2, v2_args)['verdict'], 'PASS')
        v2['far_world']['frames'][1]['serving_serial'] = 6
        with self.assertRaisesRegex(ValueError, 'Ladder baseline refused'):
            capture.validate(v2, v2_args)
        mutations = [dict(world_epoch=0), dict(manifest_fingerprint='0'), dict(serving_serial=6),
                     dict(target_serial=0, serving_serial=0), dict(latest_target_ready=False),
                     dict(committed_generation=10), dict(serving_committed_generation=8),
                     dict(source_error=10), dict(capture_error=10), dict(effective_mode='legacy', refusal='ImmutableAuthorityUnavailable'),
                     dict(suppressed=True), dict(coverage_settled=False), dict(refusal='AdmissionFailed')]
        # Every measured position, rather than just the report frame, must be current.
        for index in range(4):
            for mutation in mutations:
                refused = copy.deepcopy(data)
                refused['far_world']['frames'][index].update(mutation)
                update_far_summary(refused)
                with self.subTest(index=index, mutation=mutation):
                    perf.validate_far_world_reporting(refused)  # Still useful diagnostic evidence.
                    for reader in readers:
                        with self.assertRaisesRegex(ValueError, 'Ladder baseline refused'):
                            reader(refused)
        # Initial pristine committed generation zero is legitimate; serial/epoch zero are not.
        for row in data['far_world']['frames']:
            row.update(committed_generation=0, serving_committed_generation=0)
        for reader in readers:
            reader(data)
        for key in authority:
            if key == 'content_identity':
                continue
            refused = copy.deepcopy(data)
            del refused['far_world']['frames'][1][key]
            with self.subTest(missing=key):
                for reader in readers:
                    with self.assertRaises(ValueError):
                        reader(refused)

    def test_session_authority_rejects_partial_unknown_and_out_of_range_metadata(self):
        data = far_capture()
        authority = session_authority()
        for row in data['far_world']['frames']:
            row.update(authority)
        counters = dict(source_read_bytes=11, source_copied_bytes=12, source_decode_work=13,
                        capture_work=14, admission_work=15, admission_height_observations=16)
        for work in (None, dict(counters, source_ms=1.25),
                     dict.fromkeys((*counters, 'source_ms'), 0),
                     dict(dict.fromkeys(counters, 2**64 - 1), source_ms=sys.float_info.max)):
            data['far_world']['frames'][0]['refresh_work'] = work
            perf.validate_far_world_reporting(data, ladder_baseline=True)
        mutations = [dict(authority_kind='unknown'), dict(authority_kind=None),
                     dict(authority_kind=[]), dict(content_identity='1'),
                     dict(latest_target_ready=1), dict(refresh_work={})]
        for key in ('manifest_fingerprint',):
            mutations.extend({key: value} for value in ('', '-1', '1.0', 'x', '18446744073709551616',
                                                       1, True, None))
        for key in ('world_epoch', 'committed_generation', 'serving_committed_generation',
                    'serving_serial', 'target_serial'):
            mutations.extend({key: value} for value in (-1, 2**64, 1.0, '1', True, None))
        for key in ('source_error', 'capture_error'):
            mutations.extend({key: value} for value in (-1, 11, True, '0', None))
        for key in counters:
            for value in (-1, 2**64, True, 1.5, None):
                mutations.append(dict(refresh_work=dict(counters, source_ms=0, **{key: value})))
            incomplete = dict(counters, source_ms=0)
            del incomplete[key]
            mutations.append(dict(refresh_work=incomplete))
        for value in (None, -1, float('nan'), float('inf'), 10**400, True, '0'):
            mutations.append(dict(refresh_work=dict(counters, source_ms=value)))
        for mutation in mutations:
            refused = copy.deepcopy(data)
            refused['far_world']['frames'][1].update(mutation)
            with self.subTest(mutation=mutation):
                for baseline in (False, True):
                    with self.assertRaises(ValueError):
                        perf.validate_far_world_reporting(refused, ladder_baseline=baseline)
        for row in data['far_world']['frames']:
            row.update(authority_kind='fixture', content_identity='42', manifest_fingerprint='0')
        perf.validate_far_world_reporting(data, ladder_baseline=True)

    def test_far_budget_no_world_frames_require_complete_timer_identity(self):
        for stages in ((), contract.GPU_STAGES):
            data = budget_artifact()
            for sample in data['frame_samples']:
                sample['passes'] = {name: dict(issued=False, ms=None)
                                    for name in contract.PASSES + stages}
            data['far_budget']['frames'] = data['far_budget']['frames'][:2]
            contract.validate_far_budget(data, required=True)
            partial = copy.deepcopy(data['frame_samples'][0]['passes'])
            del partial['gbuffer']
            unknown = dict(data['frame_samples'][0]['passes'])
            unknown['unknown'] = unknown.pop('gbuffer')
            for passes in (None, {}, partial, unknown):
                broken = copy.deepcopy(data)
                broken['frame_samples'][0]['passes'] = passes
                with self.subTest(stages=stages, passes=passes):
                    with self.assertRaisesRegex(ValueError, 'scene timer coverage'):
                        contract.validate_far_budget(broken)
            for timer in (None, {}, dict(issued=False), dict(issued=0, ms=None),
                           dict(issued=False, ms=1)):
                broken = copy.deepcopy(data)
                broken['frame_samples'][0]['passes']['gbuffer'] = timer
                with self.subTest(stages=stages, timer=timer):
                    with self.assertRaisesRegex(ValueError, 'scene timer status'):
                        contract.validate_far_budget(broken)
            broken = copy.deepcopy(data)
            broken['frame_samples'][1]['frame'] = broken['frame_samples'][0]['frame']
            with self.assertRaisesRegex(ValueError, 'duplicate.*timing samples'):
                contract.validate_far_budget(broken)
            broken = copy.deepcopy(data)
            broken['frame_samples'] = []
            with self.assertRaisesRegex(ValueError, 'missing.*timing samples'):
                contract.validate_far_budget(broken)

    def test_far_budget_without_pass_identity_still_requires_all_joins(self):
        data = budget_artifact()
        data['far_world'] = far_capture()['far_world']
        del data['frame_samples']
        contract.validate_far_budget(data)
        data['far_budget']['frames'][-1].update(timing_frame=None, phase='cold_or_settling')
        with self.assertRaisesRegex(ValueError, 'missing far budget timing frames'):
            contract.validate_far_budget(data)
        for far_world in (None, {}, []):
            data['far_world'] = far_world
            with self.subTest(far_world=far_world):
                with self.assertRaisesRegex(ValueError, 'missing.*timing samples'):
                    contract.validate_far_budget(data)

    def test_far_budget_issued_scene_pass_still_requires_its_join(self):
        for name in contract.PASSES + contract.GPU_STAGES:
            data = budget_artifact()
            sample = data['frame_samples'][-1]
            sample['passes'] = {key: dict(issued=False, ms=None)
                                for key in contract.PASSES + contract.GPU_STAGES}
            sample['passes'][name] = dict(issued=True, ms=1)
            data['far_budget']['frames'][-1].update(timing_frame=None, phase='cold_or_settling')
            with self.subTest(name=name):
                with self.assertRaisesRegex(ValueError, 'missing far budget timing frames'):
                    contract.validate(data, QUALIFIED)

    def test_far_budget_cold_phase_includes_streaming_and_preserves_baseline(self):
        data = budget_artifact()
        self.assertEqual(contract.validate(data, QUALIFIED, far_budget=True)['verdict'], 'PASS')
        data['far_world'] = far_capture()['far_world']
        self.assertEqual(contract.validate(data, QUALIFIED, ladder_baseline=True,
                                           far_budget=True)['verdict'], 'PASS')
        data['far_world']['frames'][1]['coverage_settled'] = False
        update_far_summary(data)
        with self.assertRaisesRegex(ValueError, 'Ladder baseline refused'):
            contract.validate(data, QUALIFIED, ladder_baseline=True, far_budget=True)

    def test_far_budget_epoch_bake_cohort_and_refill_events_are_separate(self):
        data = budget_artifact()
        rows = data['far_budget']['frames']
        for row in rows[2:]:
            row.update(world_epoch=2, event=1)
        for row in rows[3:]:
            row.update(bake_generation=1, event=2)
        for row in rows[4:]:
            row.update(target_cohort='99', event=3)
        rows[5].update(event=4, current_coverage=False)
        rows[5]['tiers'][0].update(current_coverage=False, pending=1, settled=0, covering=0)
        for event, kind, elapsed in [(1, 'epoch', 30), (2, 'edit_bake', 40), (3, 'cohort', 50)]:
            data['far_budget']['fills'].append(dict(event=event, kind=kind, origin_ms=elapsed - 10,
                accepted_ms=elapsed, completed_ms=elapsed, status='complete', tier_completed_ms=[elapsed] * 5))
        data['far_budget']['fills'].append(dict(event=4, kind='refill', origin_ms=50,
            accepted_ms=60, completed_ms=None, status='incomplete', tier_completed_ms=[None, 60, 60, 60, 60]))
        self.assertEqual(contract.validate(data, QUALIFIED, far_budget=True)['verdict'], 'PASS')
        for event in range(1, 5):
            broken = copy.deepcopy(data)
            broken['far_budget']['fills'][event]['kind'] = 'cold'
            with self.assertRaises(ValueError):
                contract.validate(broken, QUALIFIED, far_budget=True)

    def test_far_budget_unknown_frame_cannot_hide_epoch_change(self):
        data = budget_artifact()
        rows = data['far_budget']['frames']
        rows[2].update(world_epoch=0, target_serial=0, target_cohort='0', content_identity='0',
                       accepted=False, current_coverage=False, event=1)
        for tier in rows[2]['tiers']:
            tier['current_coverage'] = False
        for row in rows[3:]:
            row.update(world_epoch=2, event=2)
        data['far_budget']['fills'].extend([
            dict(event=1, kind='refill', origin_ms=20, accepted_ms=None, completed_ms=None,
                 status='incomplete', tier_completed_ms=[None] * 5),
            dict(event=2, kind='epoch', origin_ms=30, accepted_ms=40, completed_ms=40,
                 status='complete', tier_completed_ms=[40] * 5)])
        contract.validate_far_budget(data, required=True)
        data['far_budget']['fills'][2]['kind'] = 'refill'
        with self.assertRaises(ValueError):
            contract.validate_far_budget(data)

    def test_far_budget_present_block_is_always_validated(self):
        data = budget_artifact()
        data['far_budget']['frames'].pop(0)
        with self.assertRaisesRegex(ValueError, 'far budget frame'):
            contract.validate(data, QUALIFIED)

    def test_far_budget_missing_frames_and_metadata_are_refused(self):
        mutations = [lambda d: d.pop('far_budget'),
                     lambda d: d['far_budget'].update(frames=[]),
                     lambda d: d['far_budget']['frames'].pop(0),
                     lambda d: d['far_budget']['frames'].pop(1),
                     lambda d: d['far_budget']['frames'].pop(),
                     lambda d: d['far_budget'].update(fills=[]),
                     lambda d: d['far_budget'].update(storage_complete=False),
                     lambda d: d['far_budget'].update(schema='unknown'),
                     lambda d: d['far_budget'].update(origin='after_warmup'),
                     lambda d: d['far_budget']['frames'][0]['tiers'].pop(),
                     lambda d: d['far_budget']['frames'][0]['tiers'][0].pop('work'),
                     lambda d: d['far_budget']['frames'][0]['tiers'][0]['memory'].pop('cpu_bytes'),
                     lambda d: d.update(frame_samples=None),
                     lambda d: d['far_budget']['fills'][0].update(accepted_ms=True),
                     lambda d: d['far_budget']['fills'][0].update(origin_ms=True),
                     lambda d: d['far_budget']['fills'][0].update(tier_completed_ms=[True] * 5)]
        for mutation in mutations:
            with self.subTest(mutation=mutations.index(mutation)):
                data = budget_artifact()
                mutation(data)
                with self.assertRaises(ValueError):
                    contract.validate(data, QUALIFIED, far_budget=True)

    def test_far_budget_malformed_identity_time_coverage_and_work_are_refused(self):
        for key, values in dict(render_frame=[0, True, 1e38], timing_frame=[0, True, 999],
                                world_epoch=[True, -1, 2**64], target_serial=[True, -1],
                                target_cohort=['0', '01', '18446744073709551616', 42],
                                content_identity=['0', 'bad', ''], bake_generation=[-1, True],
                                accepted=[None, 1], current_coverage=[None, 1],
                                elapsed_ms=[-1, float('nan'), float('inf')],
                                render_wall_ms=[-1, 31], phase=['warmup'], event=[True, 4]).items():
            for value in values:
                with self.subTest(key=key, value=value):
                    data = budget_artifact()
                    data['far_budget']['frames'][2][key] = value
                    with self.assertRaises(ValueError):
                        contract.validate(data, QUALIFIED, far_budget=True)
        for section, key, value in [('work', 'uploaded', 2), ('work', 'dispatched', 2),
                                     ('work', 'successful_upload_bytes', 21),
                                     ('memory', 'limit', -1), ('memory', 'total_bytes', True)]:
            with self.subTest(section=section, key=key):
                data = budget_artifact()
                data['far_budget']['frames'][1]['tiers'][0][section][key] = value
                with self.assertRaises(ValueError):
                    contract.validate(data, QUALIFIED, far_budget=True)
        for changes in [dict(current_coverage=True), dict(accepted=False)]:
            data = budget_artifact()
            data['far_budget']['frames'][0].update(changes)
            with self.assertRaises(ValueError):
                contract.validate(data, QUALIFIED, far_budget=True)

    def test_far_budget_work_totals_match_capture_and_measured_renders(self):
        data = budget_artifact()
        block = data['far_budget']
        contract.validate_far_budget(data)  # Earlier v1 artifacts have only per-render work.
        block['work_scope'] = 'per_render_frame'
        rows = block['frames']
        block['work_totals'] = []
        for tier in rows[0]['tiers']:
            def totals(count):
                return {key: value * count for key, value in tier['work'].items()}
            block['work_totals'].append(dict(tier=tier['tier'], capture=totals(len(rows)),
                                             measured=totals(len(rows) - 2)))
        contract.validate_far_budget(data)
        for mutation in (lambda b: b.pop('work_scope'), lambda b: b.pop('work_totals'),
                         lambda b: b.update(work_scope='cumulative'),
                         lambda b: b['work_totals'].pop(),
                         lambda b: b['work_totals'][1]['capture'].update(dispatched=0),
                         lambda b: b['work_totals'][1]['measured'].update(uploaded=len(rows)),
                         lambda b: b['work_totals'][0]['capture'].update(rejected=False)):
            broken = copy.deepcopy(data)
            mutation(broken['far_budget'])
            with self.assertRaisesRegex(ValueError, 'far budget work'):
                contract.validate_far_budget(broken)

    def test_far_budget_fill_summaries_cannot_hide_incomplete_or_timeout(self):
        for key, value in [('completed_ms', 10), ('accepted_ms', 0), ('status', 'timeout'),
                           ('tier_completed_ms', [10] * 5), ('kind', 'refill')]:
            with self.subTest(key=key):
                data = budget_artifact()
                data['far_budget']['fills'][0][key] = value
                with self.assertRaises(ValueError):
                    contract.validate(data, QUALIFIED, far_budget=True)
        data = budget_artifact()
        for row in data['far_budget']['frames']:
            row['current_coverage'] = False
            row['tiers'][0].update(current_coverage=False, covering=0, settled=0, pending=1)
        fill = data['far_budget']['fills'][0]
        fill.update(completed_ms=None, status='incomplete', tier_completed_ms=[None, 10, 10, 10, 10])
        contract.validate_far_budget(data)  # Incomplete evidence is retained honestly.
        with self.assertRaisesRegex(ValueError, 'cold.*incomplete'):
            contract.validate(data, QUALIFIED, far_budget=True)
        for index, row in enumerate(data['far_budget']['frames']):
            row['elapsed_ms'] = 90000 + index
            row['render_wall_ms'] = 90000 if index == 0 else 1
        fill.update(accepted_ms=90000, status='timeout',
                    tier_completed_ms=[None, 90000, 90000, 90000, 90000])
        contract.validate_far_budget(data)
        with self.assertRaisesRegex(ValueError, 'cold.*timed out'):
            contract.validate(data, QUALIFIED, far_budget=True)

    def test_gallery_capture_omits_only_personal_metadata(self):
        root = Path(__file__).resolve().parents[2]
        source = (root / 'src/luminumbra_client/ui/Rml_UIManager.cpp').read_text(encoding='utf-8')
        gallery = source.split('void RmlUiManager::PopulateGallery(', 1)[1].split(
            'void RmlUiManager::PopulateSettingsForm(', 1)[0]
        # Check the actual file-open boundary, including the closing brace of
        # its inactive-only block. A guard around parsing alone still reads
        # private metadata and is insufficient.
        guard = 'if (!Filesystem::capture_content_paths().active()) {'
        self.assertIn(guard, gallery)
        tail = gallery.split(guard, 1)[1]
        depth = 1
        end = None
        for index, char in enumerate(tail):
            if char == '{':
                depth += 1
            elif char == '}':
                depth -= 1
                if depth == 0:
                    end = index
                    break
        self.assertIsNotNone(end)
        # Metadata now uses a verified handle in a shared completion reader.
        # Every call that can open that handle must stay inside this guard.
        call = 'Rendering::ReadCompletedPhotoCapture(m_assetRoot, id, photo.stars, legacy)'
        self.assertIn(call, tail[:end])
        self.assertEqual(gallery.count('ReadCompletedPhotoCapture('), 1)
        self.assertNotIn('std::ifstream', gallery)
        pixels = (root / 'src/luminumbra_client/rendering/PixelIo.cpp').read_text(encoding='utf-8')
        reader = pixels.split('bool ReadCompletedPhotoCapture(', 1)[1]
        self.assertIn('Filesystem::VerifiedFileInput sidecar(', reader)
        self.assertIn('photos / (stamp + ".photo.json")', reader)
        self.assertIn('photo_dir / "verdict.photo.json"', reader)
        self.assertIn('sidecar.read(buffer)', reader)
        self.assertNotIn('allows(sidecar)', reader)
        self.assertNotIn('allows(sidecar)', gallery)
        self.assertIn('if (!Filesystem::capture_content_paths().allows(thumbs_dir))\n        return;', gallery)
        self.assertLess(gallery.index('allows(thumbs_dir)'), gallery.index('fs::directory_iterator'))
        file_interface = (root / 'src/luminumbra_client/ui/RmlInterfaces.cpp').read_text(encoding='utf-8')
        self.assertIn('capture_content_paths().read_file(', file_interface)
        self.assertIn('std::make_unique<std::istringstream>(std::move(bytes)', file_interface)
        self.assertIn('if (stars >= 4)', gallery)

    def test_far_cpu_and_submission_evidence_is_complete_and_consistent(self):
        data = artifact()
        fields = dict(cpu_far_session_ms=1.0, cpu_far_wait_ms=0.8,
                      cpu_far_pump_ms=0.1, cpu_far_submit_ms=0.05,
                      far_mdi_commands=2, far_mdi_indices=6)
        for row in data['frame_samples']:
            row.update(fields)
        data['avg'].update(fields)
        contract.validate(data, QUALIFIED)
        for key in fields:
            with self.subTest(key=key):
                broken = copy.deepcopy(data)
                broken['avg'][key] += 1
                with self.assertRaises(ValueError):
                    contract.validate(broken, QUALIFIED)
                broken = copy.deepcopy(data)
                del broken['frame_samples'][0][key]
                with self.assertRaises(ValueError):
                    contract.validate(broken, QUALIFIED)
        for key, bad in [('cpu_far_wait_ms', 1.1), ('cpu_far_session_ms', -1.0),
                         ('far_mdi_commands', 0), ('far_mdi_indices', 7)]:
            broken = copy.deepcopy(data)
            for row in broken['frame_samples']:
                row[key] = bad
            broken['avg'][key] = bad
            with self.assertRaises(ValueError):
                contract.validate(broken, QUALIFIED)

    def test_valid_capture(self):
        self.assertEqual(capture.validate(artifact(), args())['verdict'], 'PASS')

    def test_zero_water_resolution_in_v3_captures(self):
        data = artifact()
        data['far_world'] = far_capture()['far_world']
        data['far_world']['frames'][1]['settings']['water_cells_per_side'] = 0
        self.assertEqual(capture.validate(data, args())['verdict'], 'PASS')
        self.assertEqual(contract.validate(data, QUALIFIED)['verdict'], 'PASS')
        with self.assertRaisesRegex(ValueError, 'water resolution'):
            capture.validate(data, args(ladder_baseline=True))
        with self.assertRaisesRegex(ValueError, 'water resolution'):
            contract.validate(data, QUALIFIED, ladder_baseline=True)

    def test_ladder_baseline_rejects_measured_frames_and_repairs(self):
        data = artifact()
        data['far_world'] = far_capture()['far_world']
        self.assertEqual(capture.validate(data, args(ladder_baseline=True))['verdict'], 'PASS')
        self.assertEqual(contract.validate(data, QUALIFIED, ladder_baseline=True)['verdict'], 'PASS')
        for mutation in [dict(effective_mode='legacy', refusal='ImmutableAuthorityUnavailable'), dict(suppressed=True),
                         dict(coverage_settled=False), dict(refusal='SpanRejected')]:
            refused = copy.deepcopy(data)
            refused['far_world']['frames'][-1].update(mutation)
            update_far_summary(refused)
            with self.subTest(mutation=mutation):
                with self.assertRaisesRegex(ValueError, 'Ladder baseline refused'):
                    capture.validate(refused, args(ladder_baseline=True))
                with self.assertRaisesRegex(ValueError, 'Ladder baseline refused'):
                    contract.validate(refused, QUALIFIED, ladder_baseline=True)
                self.assertEqual(capture.validate(refused, args())['verdict'], 'PASS')
        missing = artifact()
        del missing['far_world']
        for baseline in (False, True):
            with self.assertRaisesRegex(ValueError, 'requires far-world frame evidence'):
                capture.validate(missing, args(ladder_baseline=baseline))

    def test_outstanding_batches_refuse_baseline_with_zero_deferred_work(self):
        for field in ('generation_outstanding', 'meshing_outstanding'):
            data = artifact()
            data['far_world'] = far_capture()['far_world']
            data['far_world']['frames'][1]['streaming'][field] = True
            update_far_summary(data)
            self.assertEqual(data['far_world']['summary']['unsettled_frames'], 1)
            with self.subTest(field=field):
                self.assertEqual(capture.validate(data, args())['verdict'], 'PASS')
                with self.assertRaisesRegex(ValueError, 'Ladder baseline refused'):
                    capture.validate(data, args(ladder_baseline=True))
                with self.assertRaisesRegex(ValueError, 'Ladder baseline refused'):
                    contract.validate(data, QUALIFIED, ladder_baseline=True)
                data['far_world']['frames'][1]['streaming'][field] = False
                update_far_summary(data)
                self.assertEqual(capture.validate(data, args(ladder_baseline=True))['verdict'], 'PASS')

    def test_declared_isolation_cannot_waive_submission_suppression(self):
        data = artifact()
        data['far_world'] = far_capture()['far_world']
        override = {'cli:--isolation-layers': 'foliage'}
        data['debug_overrides'] = {'active': override, 'declared': dict(override)}
        data['far_world']['frames'][1].update(
            suppressed=True, submission_refusal='IsolationSuppressed')
        update_far_summary(data)
        self.assertEqual(capture.validate(data, args())['verdict'], 'PASS')
        self.assertEqual(contract.validate(data, QUALIFIED)['verdict'], 'PASS')
        with self.assertRaisesRegex(ValueError, 'Ladder baseline refused'):
            capture.validate(data, args(ladder_baseline=True))
        with self.assertRaisesRegex(ValueError, 'Ladder baseline refused'):
            contract.validate(data, QUALIFIED, ladder_baseline=True)

    def test_unavailable_identity_is_refused_by_both_schema_readers(self):
        for schema in ('luminumbra.render_benchmark.v2', contract.SCHEMA):
            for index in range(4):
                if schema == contract.SCHEMA:
                    data, expected = artifact(), args()
                else:
                    data = self.report_capture()
                    data.update(frames=4, warmup_frames=2)
                    expected = args(position=[0, 0, 0], yaw=0, pitch=0, tod=0,
                                    qualified_renderer=None)
                data['far_world'] = far_capture()['far_world']
                data['far_world']['frames'][index]['content_identity'] = '0'
                with self.subTest(schema=schema, index=index):
                    self.assertEqual(capture.validate(data, expected)['verdict'], 'PASS')
                    expected.ladder_baseline = True
                    with self.assertRaisesRegex(ValueError, 'Ladder baseline refused.*identity.*unavailable'):
                        capture.validate(data, expected)
                    if schema == contract.SCHEMA:
                        with self.assertRaisesRegex(ValueError, 'Ladder baseline refused.*identity.*unavailable'):
                            contract.validate(data, QUALIFIED, ladder_baseline=True)
                    data['far_world']['frames'][index]['content_identity'] = '1'
                    self.assertEqual(capture.validate(data, expected)['verdict'], 'PASS')

    def test_ladder_baseline_cli_rejection_and_repair(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'capture.json'
            bootstrap = ("import runpy,sys; sys.path.insert(0,sys.argv[1]); "
                         "sys.argv=sys.argv[2:]; runpy.run_path(sys.argv[0],run_name='__main__')")
            command = [sys.executable, '-I', '-B', '-c', bootstrap,
                       str(Path(capture.__file__).parent), str(Path(capture.__file__)), str(path),
                       '--qualified-renderer', QUALIFIED, '--ladder-baseline']
            for accepted in (False, True):
                data = artifact()
                data['far_world'] = far_capture()['far_world']
                data['far_world']['frames'][1]['coverage_settled'] = accepted
                update_far_summary(data)
                path.write_text(json.dumps(data), encoding='utf-8')
                result = subprocess.run(command, capture_output=True, text=True, check=False)
                self.assertEqual(result.returncode, 0 if accepted else 1, result.stderr)
                self.assertEqual(json.loads(result.stdout)['verdict'], 'PASS' if accepted else 'FAIL')

    def test_expected_cell_parameters_match(self):
        expected = args(profile='quality', width=1280, height=720, warmup_frames=2,
                        frames=4, workload_kind='fixed_view')
        self.assertEqual(capture.validate(artifact(), expected)['verdict'], 'PASS')

    def test_expected_cell_parameter_mismatches(self):
        for name, value in (('profile', 'performance'), ('width', 3440), ('height', 1440),
                            ('warmup_frames', 400), ('frames', 240),
                            ('workload_kind', 'traversal')):
            with self.subTest(name=name), self.assertRaisesRegex(
                    ValueError, '--' + name.replace('_', '-') + ' mismatch'):
                capture.validate(artifact(), args(**{name: value}))

    def test_expected_cell_parameters_require_v3(self):
        for name, value in (('profile', 'quality'), ('width', 1280), ('height', 720),
                            ('warmup_frames', 2), ('frames', 4),
                            ('workload_kind', 'fixed_view')):
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, 'requires a v3 capture'):
                capture.validate({'schema': 'luminumbra.render_benchmark.v2'}, args(**{name: value}))

    def test_cell_binding_and_ladder_baseline_are_both_required(self):
        data = artifact()
        data['far_world'] = far_capture()['far_world']
        expected = args(profile='quality', width=1280, height=720, warmup_frames=2,
                        frames=4, workload_kind='fixed_view', ladder_baseline=True)
        self.assertEqual(capture.validate(data, expected)['verdict'], 'PASS')
        with self.assertRaisesRegex(ValueError, '--width mismatch'):
            capture.validate(data, args(**dict(vars(expected), width=3440)))
        data['far_world']['frames'][-1]['coverage_settled'] = False
        update_far_summary(data)
        with self.assertRaisesRegex(ValueError, 'Ladder baseline refused'):
            capture.validate(data, expected)

    def test_whole_frame_brackets_pass_sum(self):
        data = artifact()
        data['frame_samples'][0]['gpu_frame_ms'] = 1.0
        with self.assertRaisesRegex(ValueError, 'whole-frame GPU'):
            contract.validate(data, QUALIFIED)

    def test_incomplete_timer_coverage(self):
        for field in contract.METRICS:
            data = artifact()
            data['frame_samples'][0][field] = None
            with self.subTest(field=field), self.assertRaises(ValueError):
                contract.validate(data, QUALIFIED)
        data = artifact()
        data['frame_samples'][0]['passes']['gbuffer']['ms'] = None
        with self.assertRaises(ValueError):
            contract.validate(data, QUALIFIED)
        data = artifact()
        data['distribution']['gpu_frame_ms']['unavailable_count'] = 1
        with self.assertRaisesRegex(ValueError, 'incomplete timer'):
            contract.validate(data, QUALIFIED)

    def test_software_capture_with_unresolved_pass_timers_needs_a_synthetic_fixture(self):
        # llvmpipe keeps per-frame timers but cannot resolve issued passes. The
        # contract must keep refusing that capture, on software and on hardware.
        for software in (True, False):
            data = artifact()
            data['gl_renderer']['software'] = software
            row = data['frame_samples'][0]
            row['passes']['gbuffer']['ms'] = None
            row['passes']['final_blit'] = {'issued': True, 'ms': None}
            row['gpu_pass_sum_ms'] = None
            with self.subTest(software=software):
                if not software:
                    with self.assertRaisesRegex(ValueError, 'frame 2 GPU timers: final_blit=unsupported_or_unresolved, gbuffer='):
                        contract.validate(data, QUALIFIED)
                    with self.assertRaisesRegex(ValueError, 'only a software-GL capture'):
                        resolve_software_pass_timers(data)
                    continue
                with self.assertRaisesRegex(ValueError, 'software GL renderer'):
                    contract.validate(data, QUALIFIED)
                with self.assertRaisesRegex(ValueError, 'frame 2 GPU timers: final_blit=unsupported_or_unresolved, gbuffer='):
                    contract.validate(dict(copy.deepcopy(data), gl_renderer=dict(data['gl_renderer'], software=False)),
                                      QUALIFIED)
                fixture = resolve_software_pass_timers(copy.deepcopy(data))
                fixture['gl_renderer']['software'] = False
                self.assertEqual(contract.validate(fixture, QUALIFIED)['verdict'], 'PASS')
                self.assertEqual(fixture['frame_samples'][0]['passes']['ssao'], {'issued': False, 'ms': None})

    def test_software_fixture_keeps_whole_frame_bracketing(self):
        data = artifact()
        data['gl_renderer']['software'] = True
        resolve_software_pass_timers(data)
        data['gl_renderer']['software'] = False
        data['frame_samples'][0]['gpu_frame_ms'] = 0.5
        with self.assertRaisesRegex(ValueError, 'whole-frame GPU'):
            contract.validate(data, QUALIFIED)

    def test_adapter_mismatch_committed_fixture(self):
        data = json.loads((FIXTURES / 'adapter-mismatch.v3.json').read_text(encoding="utf-8"))
        with self.assertRaisesRegex(ValueError, 'adapter does not match'):
            contract.validate(data, QUALIFIED)
        data['adapter']['renderer'] = QUALIFIED
        with self.assertRaisesRegex(ValueError, 'gl_renderer'):
            contract.validate(data, QUALIFIED)
        data['gl_renderer']['renderer'] = QUALIFIED
        self.assertEqual(contract.validate(data, QUALIFIED)['verdict'], 'PASS')

    def test_adapter_mismatch_cli_fails(self):
        result = subprocess.run(isolated_script(capture.__file__, str(FIXTURES / 'adapter-mismatch.v3.json'),
                                               '--qualified-renderer', QUALIFIED), capture_output=True, text=True, check=False)
        self.assertEqual(result.returncode, 1)
        self.assertIn('adapter does not match', json.loads(result.stdout)['reason'])

    def test_renderer_is_required_even_with_an_identified_adapter(self):
        for data in (self.report_capture(), artifact()):
            options = args(position=[0, 0, 0], yaw=0, pitch=0, tod=0,
                           qualified_renderer=QUALIFIED if 'adapter' in data else None)
            data['gl_renderer']['software'] = True
            with self.assertRaisesRegex(ValueError, 'software'):
                capture.validate(data, options)
            del data['gl_renderer']
            with self.assertRaisesRegex(ValueError, 'missing gl_renderer'):
                capture.validate(data, options)

    def test_adapter_identity_required(self):
        data = artifact()
        data['gpu_timers_supported'] = False
        with self.assertRaisesRegex(ValueError, 'GPU timers unavailable'):
            contract.validate(data, QUALIFIED)
        with self.assertRaisesRegex(ValueError, 'qualified-renderer'):
            contract.validate(artifact())
        data = artifact()
        data['adapter']['version'] = None
        with self.assertRaises(ValueError):
            contract.validate(data, QUALIFIED)

    def test_undeclared_render_debug_override(self):
        data = artifact()
        data['debug_overrides']['active']['env:LUMIN_RENDER_SCALE'] = '0.67'
        with self.assertRaisesRegex(ValueError, 'undeclared'):
            contract.validate(data, QUALIFIED)
        data['debug_overrides']['declared'] = copy.deepcopy(data['debug_overrides']['active'])
        self.assertEqual(contract.validate(data, QUALIFIED)['verdict'], 'PASS')

    def test_shared_cpp_percentile_fixture(self):
        tokens = (FIXTURES / 'distribution.txt').read_text(encoding="utf-8").split()
        count = int(tokens[0])
        values = [float(v) for v in tokens[1:1 + count]]
        expected = [float(v) for v in tokens[1 + count:]]
        actual = perf.summarize(values, 'ms')
        self.assertEqual(len(expected), len(contract.STATS))
        for stat, value in zip(contract.STATS, expected):
            self.assertAlmostEqual(actual[stat], value, places=12)

    def test_forged_distribution_and_mean(self):
        for group, key in [('distribution', 'p95'), ('avg', 'gpu_frame_ms')]:
            data = artifact()
            if group == 'distribution':
                data[group]['gpu_frame_ms'][key] += 1
            else:
                data[group][key] += 1
            with self.subTest(group=group), self.assertRaises(ValueError):
                contract.validate(data, QUALIFIED)

    def test_late_query_frame_mismatch(self):
        data = artifact()
        data['frame_samples'][0]['gpu_frame'] += 1
        with self.assertRaisesRegex(ValueError, 'originating frame'):
            contract.validate(data, QUALIFIED)

    def test_profile_and_exclusions(self):
        mutations = [lambda d: d['profile'].update(render_scale=0.67),
                     lambda d: d.update(internal_width=100),
                     lambda d: d['excluded_windows'][0].update(reason=''),
                     lambda d: d['excluded_windows'][0].update(last_frame=2),
                     lambda d: d.update(excluded_windows=[])]
        for mutate in mutations:
            data = artifact()
            mutate(data)
            with self.assertRaises(ValueError):
                contract.validate(data, QUALIFIED)

    def test_float_internal_dimension_boundary(self):
        data = artifact()
        # The float product rounds to 25.5; Python's double product is below it.
        scale = contract.float32(0.51)
        data.update(width=50, render_scale=scale, internal_width=26, internal_height=367)
        data['profile'].update(name='legacy', width=50, render_scale=scale)
        self.assertEqual(contract.validate(data, QUALIFIED)['verdict'], 'PASS')

    def test_v2_missing_arguments_cli(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'v2.json'
            path.write_text(json.dumps({'schema': 'luminumbra.render_benchmark.v2'}), encoding="utf-8")
            for supplied, missing in [([], ['--position', '--yaw', '--pitch', '--tod']),
                                      (['--position', '0', '0', '0', '--yaw', '0'], ['--pitch', '--tod'])]:
                result = subprocess.run(isolated_script(capture.__file__, str(path), *supplied),
                                        capture_output=True, text=True, check=False)
                self.assertEqual(result.returncode, 1)
                self.assertEqual(json.loads(result.stdout)['reason'],
                                 'v2 capture requires missing arguments: ' + ', '.join(missing))

    def test_corrupt_and_future_schema(self):
        for mutation in [lambda d: d.update(schema='luminumbra.render_benchmark.v5'),
                         lambda d: d['frame_samples'][0].update(gpu_frame_ms=float('nan')),
                         lambda d: d['frame_samples'][0].update(gpu_frame_ms=True),
                         lambda d: d['frame_samples'][0]['passes']['water'].update(ms=0)]:
            data = artifact()
            mutation(data)
            with self.assertRaises(ValueError):
                capture.validate(data, args())

    def test_workload_mismatch(self):
        with self.assertRaisesRegex(ValueError, 'workload manifest'):
            contract.validate(artifact(), QUALIFIED, workload={'seed': 1})

    def test_current_and_legacy_preset_revisions(self):
        text = (FIXTURES / 'surface-flight.traversal').read_text(encoding="utf-8")
        for revision in (6, 7, 8, 9):
            parsed = contract.traversal_manifest(text.replace('preset_revision 9', f'preset_revision {revision}'))
            self.assertEqual(parsed['preset_revision'], revision)
        for revision in (5, 10):
            with self.assertRaises(ValueError):
                contract.traversal_manifest(text.replace('preset_revision 9', f'preset_revision {revision}'))

    def test_traversal_manifest_and_camera_oracle(self):
        manifest = contract.traversal_manifest((FIXTURES / 'surface-flight.traversal').read_bytes().decode('utf-8'))
        first = [contract.camera_sample(manifest, tick) for tick in range(1801)]
        second = [contract.camera_sample(manifest, tick) for tick in range(1801)]
        self.assertEqual(first, second)
        self.assertEqual(first[0]['position'], [8, 80, 8])
        self.assertEqual(first[900]['position'], [248, 80, 8])
        self.assertEqual(first[1800]['position'], [488, 80, 8])
        with self.assertRaises(ValueError):
            contract.traversal_manifest((FIXTURES / 'surface-flight.traversal').read_bytes().decode('utf-8').replace('expected_ticks 1800', 'expected_ticks 1799'))

    def test_scripted_actions_require_distinct_ticks_for_every_workload_kind(self):
        edit = (FIXTURES / 'edit.traversal').read_bytes().decode('utf-8')
        self.assertEqual(len(contract.traversal_manifest(edit)['actions']), 2)
        # A valid edit action list takes the edit branch; the native parser still
        # rejects a repeated tick, so Python must refuse it independently.
        with self.assertRaisesRegex(ValueError, 'distinct ticks'):
            contract.traversal_manifest(edit.replace('action 300 fill', 'action 120 fill'))
        for kind in ('save_load', 'menu_entry'):
            lines = (FIXTURES / (kind.replace('_', '-') + '.traversal')).read_bytes().decode('utf-8').splitlines()
            first = next(i for i, line in enumerate(lines) if line.startswith('action '))
            second = lines[first + 1].split()
            second[1] = lines[first].split()[1]
            lines[first + 1] = ' '.join(second)
            with self.subTest(kind=kind), self.assertRaisesRegex(ValueError, 'distinct ticks'):
                contract.traversal_manifest('\n'.join(lines) + '\n')
        # Cave preparation legitimately repeats tick zero.
        cave = (FIXTURES / 'cave.traversal').read_bytes().decode('utf-8')
        ticks = [int(line.split()[1]) for line in cave.splitlines() if line.startswith('action ')]
        self.assertGreater(len(ticks), 1)
        self.assertEqual(set(ticks[:-1]), {0})
        self.assertEqual(ticks[-1], 120)
        contract.traversal_manifest(cave)

    def test_traversal_capture_and_refusals(self):
        with tempfile.TemporaryDirectory() as directory:
            for newline in ('\n', '\r\n'):
                script = Path(directory) / 'short.traversal'
                text = (FIXTURES / 'surface-flight.traversal').read_bytes().decode('utf-8')
                text = text.replace('duration_seconds 60', 'duration_seconds 0.13333333333333333')
                text = text.replace('expected_ticks 1800', 'expected_ticks 4')
                script.write_bytes(text.replace('\r\n', '\n').replace('\n', newline).encode('utf-8'))
                with self.subTest(newline=newline):
                    self.check_traversal_capture(script)

    def check_traversal_capture(self, script):
        text = script.read_bytes().decode('utf-8')
        manifest = contract.traversal_manifest(text)
        data = artifact()
        data['workload'].update({key: value for key, value in manifest.items() if key != 'path'})
        data['workload'].update(kind='traversal', actual_ticks=4, measured_duration_seconds=0.01,
                                script=text, script_path=str(script),
                                camera_samples=[contract.camera_sample(manifest, tick) for tick in (1, 2, 3, 4)])
        for row in data['frame_samples']:
            row['frame_wall_ms'] = 15000
        summary = perf.summarize([15000] * 4, 'ms')
        data['distribution']['frame_wall_ms'].update({key: summary[key] for key in contract.STATS})
        data['avg']['frame_wall_ms'] = 15000
        self.assertEqual(contract.validate(data, QUALIFIED, traversal=script)['verdict'], 'PASS')
        for mutate in [lambda d: d['workload'].update(actual_ticks=1799),
                       lambda d: d['workload'].update(preset_identity='1111111111111111'),
                       lambda d: d['workload'].update(content_identity='1'),
                       lambda d: d['workload'].update(measured_duration_seconds=61),
                       lambda d: d['workload'].update(script='luminumbra.traversal.v2'),
                       lambda d: d['workload']['camera_samples'][1].update(position=[0, 0, 0]),
                       lambda d: d['workload']['camera_samples'][-1].update(tick=1799)]:
            candidate = copy.deepcopy(data)
            mutate(candidate)
            with self.assertRaises(ValueError):
                contract.validate(candidate, QUALIFIED, traversal=script)
        with self.assertRaisesRegex(ValueError, 'manifest does not match'):
            contract.validate(data, QUALIFIED)

    def report_capture(self, position=None, yaw=0, pitch=0, view=None, inverse=None):
        position = [0, 0, 0] if position is None else position
        data = {'schema': 'luminumbra.render_benchmark.v2', 'width': 1280, 'height': 720,
                'frames': 4, 'warmup_frames': 2, 'far_world': far_capture()['far_world'],
                'gl_renderer': artifact()['gl_renderer'],
                'camera': {'position': position, 'yaw': yaw, 'pitch': pitch, 'fov': 90},
                'capture_context': {'time_of_day_at_report': 0, 'last_world_streaming_position': position},
                'render_uniforms': {'matrix_layout': 'column_major', 'observation': 'report_time_shader_state'}}
        if view is None:
            view = capture.camera_view(position, yaw, pitch)
        if inverse is None:
            inverse = capture.inverse_view(view)
        projection = [0.0] * 16
        projection[0], projection[5] = 720 / 1280, 1.0
        for name in ('geometry', 'instanced_static_mesh'):
            data['render_uniforms'][name] = dict(available=True, view=view, projection=projection)
        data['render_uniforms']['lighting'] = {'available': True, 'u_viewPos': list(position),
            'u_inverseView': inverse,
            'u_sun.direction': [0, -1, 0]}
        return data

    def test_float32_lookat_captures_across_world_envelope(self):
        # Fixed column-major float32 lookAt/inverse oracles. In particular, the
        # first view translation differs from the ideal double view by 0.329 m.
        cases = (
            ([4096, 0, 0], 30, 0,
             [-0.4999197125, 0, -0.8660717607, 0, 0, 1.0000001192, 0, 0,
              0.8660718799, 0, -0.4999196529, 0, 2047.671142578125, 0, 3547.429931640625, 1],
             [-0.4999195933, 0, 0.8660717010, 0, 0, 0.9999998808, 0, 0,
              -0.8660718203, 0, -0.4999196529, 0, 4096, 0, 0, 1]),
            ([-4096, 0, 0], 30, 0,
             [-0.5000253916, 0, -0.8660107851, 0, 0, 1, 0, 0,
              0.8660107851, 0, -0.5000253916, 0, -2048.10400390625, 0, -3547.18017578125, 1],
             [-0.5000253916, 0, 0.8660107851, 0, 0, 1, 0, 0,
              -0.8660107851, 0, -0.5000253916, 0, -4096, 0, 0, 1]),
            ([4096, -2048, 3072], 137, -27,
             [-0.6820120215, -0.3320983350, 0.6515906453, 0,
              -0.0000095367423, 0.8909573555, 0.4540871680, 0,
              -0.7313410044, 0.3096866906, -0.6076467633, 0,
              5040.181640625, 2233.59814453125, 127.74609375, 1],
             [-0.6820119619, -0.0000095367413, -0.7313408852, 0,
              -0.3320982456, 0.8909571171, 0.3096866310, 0,
              0.6515904665, 0.4540870488, -0.6076466441, 0,
              4096, -2048, 3072.000244140625, 1]),
            ([-4096, 2048, -3072], -73, 36,
             [0.9562970400, -0.1718684286, -0.2365527451, 0,
              -0.0000191032868, 0.8089757562, -0.5878421068, 0,
              0.2923969030, 0.5621562004, 0.7736178041, 0,
              4815.27490234375, -633.8115234375, 2611.53466796875, 1],
             [0.9562970400, -0.0000191032868, 0.2923969030, 0,
              -0.1718684137, 0.8089756370, 0.5621561408, 0,
              -0.2365527153, -0.5878420472, 0.7736177444, 0,
              -4095.99951171875, 2048, -3072, 1]),
            ([16384, -16384, 16384], -170, 63,
             [0.1737524718, 0.8773065805, 0.4473737478, 0,
              -0.00020758067, 0.4543163478, -0.8908402920, 0,
              -0.9847894311, 0.1546928436, 0.0791206881, 0,
              13284.62890625, -9464.759765625, -23221.611328125, 1],
             [0.1737524271, -0.00020758805, -0.9847891331, 0,
              0.8773064613, 0.4543162882, 0.1546928287, 0,
              0.4473737776, -0.8908403516, 0.0791206956, 0,
              16383.9970703125, -16383.99609375, 16383.998046875, 1]),
            ([-16384, 16384, -16384], -153, -67,
             [0.4541749656, -0.8203179836, 0.3475679159, 0,
              0.00048756605, 0.3903545737, 0.9206644297, 0,
              -0.8909124136, -0.4179732800, 0.1776892096, 0,
              -7163.49462890625, -26683.734375, -6478.353515625, 1],
             [0.4541749954, 0.00048755115, -0.8909124136, 0,
              -0.8203181028, 0.3903546333, -0.4179733396, 0,
              0.3475679755, 0.9206646085, 0.1776892543, 0,
              -16384.00390625, 16384.001953125, -16384.001953125, 1]),
            ([8, 80, 8], -90, 0,
             [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, -8, -80, -8, 1],
             [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 8, 80, 8, 1]),
            ([1.25, -2.5, 3.75], 23, -17,
             [-0.3907312751, 0.2691296637, -0.8802831173, 0,
              0.0000000447034836, 0.9563047886, 0.2923717499, 0,
              0.9205048680, 0.1142387465, -0.3736581802, 0,
              -2.9634790421, 1.6259546280, 3.2325015068, 1],
             [-0.3907311857, 0.0000000596046306, 0.9205046892, 0,
              0.2691296041, 0.9563045502, 0.1142387167, 0,
              -0.8802829981, 0.2923717499, -0.3736580908, 0,
              1.25, -2.4999997616, 3.7499995232, 1]),
        )
        for position, yaw, pitch, view, inverse in cases:
            for schema in ('luminumbra.render_benchmark.v2', contract.SCHEMA):
                with self.subTest(position=position, schema=schema):
                    data = self.report_capture(position, yaw, pitch, list(view), list(inverse))
                    if schema == contract.SCHEMA:
                        data.update(artifact())
                    for name in ('geometry', 'instanced_static_mesh'):
                        data['render_uniforms'][name]['view'] = list(view)
                    data['render_uniforms']['lighting']['u_inverseView'] = list(inverse)
                    expected = args(position=position, yaw=yaw, pitch=pitch, tod=0,
                                    qualified_renderer=QUALIFIED if schema == contract.SCHEMA else None)
                    self.assertEqual(capture.validate(data, expected)['verdict'], 'PASS')
                    for name, field, index in (('geometry', 'view', 12),
                                               ('instanced_static_mesh', 'view', 0),
                                               ('lighting', 'u_inverseView', 13),
                                               ('lighting', 'u_viewPos', 0)):
                        corrupted = copy.deepcopy(data)
                        corrupted['render_uniforms'][name][field][index] += 0.003
                        with self.subTest(program=name, field=field), self.assertRaises(ValueError):
                            capture.validate(corrupted, expected)
                    wrong = copy.deepcopy(data)
                    wrong['camera']['yaw'] += 1
                    with self.assertRaisesRegex(ValueError, 'reported/requested angles'):
                        capture.validate(wrong, expected)
                    # Even when the claimed and requested pose agree, old uniforms
                    # must not qualify a capture from another camera.
                    wrong['camera']['yaw'] = yaw + 1
                    with self.assertRaises(ValueError):
                        capture.validate(wrong, args(**dict(vars(expected), yaw=yaw + 1)))
                    wrong = copy.deepcopy(data)
                    shifted = [position[0] + 0.25, *position[1:]]
                    wrong['camera']['position'] = shifted
                    wrong['capture_context']['last_world_streaming_position'] = shifted
                    wrong['render_uniforms']['lighting']['u_viewPos'] = shifted
                    with self.assertRaises(ValueError):
                        capture.validate(wrong, args(**dict(vars(expected), position=shifted)))

    def test_ordinary_camera_poses_and_malformed_matrices(self):
        for position, yaw, pitch in (([0, 0, 0], 0, 0), ([8, 80, 8], -90, 0),
                                     ([1.25, -2.5, 3.75], 23, -17)):
            data = self.report_capture(position, yaw, pitch)
            expected = args(position=position, yaw=yaw, pitch=pitch, tod=0, qualified_renderer=None)
            self.assertEqual(capture.validate(data, expected)['verdict'], 'PASS')
            for name, field in (('geometry', 'view'), ('instanced_static_mesh', 'view'),
                                ('lighting', 'u_inverseView')):
                for malformed in (None, [], [0] * 15, [0] * 16, [True] * 16,
                                  [float('nan')] * 16, [float('inf')] * 16):
                    broken = copy.deepcopy(data)
                    broken['render_uniforms'][name][field] = malformed
                    with self.subTest(program=name, value=malformed), self.assertRaises(ValueError):
                        capture.validate(broken, expected)

    def rounded_view(self, position, steps):
        view = capture.camera_view(position, 137, -27)
        # Model a different float trig/normalize implementation: move each
        # rotation coefficient one or two representable floats away from zero.
        for col in range(3):
            for row in range(3):
                index = col*4 + row
                bits = struct.unpack('<I', struct.pack('<f', view[index]))[0]
                view[index] = struct.unpack('<f', struct.pack('<I', bits + steps))[0]
        for row in range(3):
            view[12+row] = -capture.dot32([view[col*4+row] for col in range(3)], position)
        return view

    def test_large_position_float_rotation_rounding_is_accepted(self):
        for position in ([65536, -65536, 65536], [-65536, 32768, -49152]):
            for steps in (1, 2):
                view = self.rounded_view(position, steps)
                oracle = capture.camera_view(position, 137, -27)
                self.assertGreater(max(abs(a-b) for a, b in zip(view[12:15], oracle[12:15])), 0.002)
                for schema in ('luminumbra.render_benchmark.v2', contract.SCHEMA):
                    with self.subTest(position=position, steps=steps, schema=schema):
                        data = self.report_capture(position, 137, -27, view)
                        if schema == contract.SCHEMA:
                            data.update(artifact())
                        expected = args(position=position, yaw=137, pitch=-27, tod=0,
                                        qualified_renderer=QUALIFIED if schema == contract.SCHEMA else None)
                        self.assertEqual(capture.validate(data, expected)['verdict'], 'PASS')
                        # Genuine errors still fail, even with the rounding
                        # allowance already spent by the legitimate rotation.
                        for name, field in (('geometry', 'view'), ('instanced_static_mesh', 'view'),
                                            ('lighting', 'u_inverseView')):
                            for index, error in ((0, 0.01), (12, 1.0), (15, 0.01)):
                                broken = copy.deepcopy(data)
                                broken['render_uniforms'][name][field][index] += error
                                with self.subTest(program=name, index=index), self.assertRaises(ValueError):
                                    capture.validate(broken, expected)

    def test_large_position_does_not_hide_translation_only_errors(self):
        position = [65536, -32768, 49152]
        expected = args(position=position, yaw=137, pitch=-27, tod=0, qualified_renderer=None)
        for name, field in (('geometry', 'view'), ('instanced_static_mesh', 'view'),
                            ('lighting', 'u_inverseView')):
            data = self.report_capture(position, 137, -27)
            data['render_uniforms'][name][field][12] += 0.003
            with self.subTest(program=name), self.assertRaises(ValueError):
                capture.validate(data, expected)

    def test_rotation_rounding_cannot_hide_an_unrelated_lighting_offset(self):
        for coordinate in (65536, -65536, 131072, -131072, 1048576, -1048576):
            position = [coordinate, 0, 0]
            for schema in ('luminumbra.render_benchmark.v2', contract.SCHEMA):
                expected = args(position=position, yaw=0, pitch=0, tod=0,
                                qualified_renderer=QUALIFIED if schema == contract.SCHEMA else None)
                for name, field, index in (('geometry', 'view', 8),
                                           ('instanced_static_mesh', 'view', 8),
                                           ('lighting', 'u_inverseView', 2)):
                    with self.subTest(coordinate=coordinate, schema=schema, program=name):
                        data = self.report_capture(position)
                        if schema == contract.SCHEMA:
                            data.update(artifact())
                        matrix = list(data['render_uniforms'][name][field])
                        bits = struct.unpack('<I', struct.pack('<f', matrix[index]))[0]
                        matrix[index] = struct.unpack('<f', struct.pack('<I', bits + 1))[0]
                        data['render_uniforms'][name][field] = matrix
                        self.assertEqual(capture.validate(data, expected)['verdict'], 'PASS')
                        # The altered coefficient has no Y contribution. Its
                        # rounding cannot justify an unrelated inverse Y offset.
                        data['render_uniforms']['lighting']['u_inverseView'][13] = 0.1
                        with self.assertRaisesRegex(ValueError, 'lighting inverse view/'):
                            capture.validate(data, expected)

        # Source rounding can change inverse translation even when inverse
        # rotation rounds back to the reference. Keep those captures valid.
        position = [1048576, -1048576, 1048576]
        view = capture.camera_view(position, 137, -27)
        bits = struct.unpack('<I', struct.pack('<f', view[6]))[0]
        view[6] = struct.unpack('<f', struct.pack('<I', bits + 1))[0]
        for row in range(3):
            view[12+row] = -capture.dot32([view[col*4+row] for col in range(3)], position)
        data = self.report_capture(position, 137, -27, view)
        self.assertEqual(capture.validate(data, args(position=position, yaw=137, pitch=-27,
                                                    tod=0, qualified_renderer=None))['verdict'], 'PASS')

    def test_rotation_rounding_cannot_hide_an_unrelated_geometry_offset(self):
        for coordinate in (65536, -65536, 131072, -131072, 1048576, -1048576):
            position = [coordinate, 0, 0]
            expected = args(position=position, yaw=0, pitch=0, tod=0, qualified_renderer=None)
            for name in ('geometry', 'instanced_static_mesh'):
                with self.subTest(coordinate=coordinate, program=name):
                    data = self.report_capture(position)
                    view = list(data['render_uniforms'][name]['view'])
                    view[8] = 1 + 2**-23
                    data['render_uniforms'][name]['view'] = view
                    self.assertEqual(capture.validate(data, expected)['verdict'], 'PASS')
                    view[13] = 0.01
                    with self.assertRaisesRegex(ValueError, name + ' view translation/position'):
                        capture.validate(data, expected)

    def test_geometry_homogeneous_row_cannot_expand_inverse_rounding_bounds(self):
        for position in ([0, 0, 0], [65536, 0, 0], [-65536, 0, 0]):
            expected = args(position=position, yaw=0, pitch=0, tod=0, qualified_renderer=None)
            for name in ('geometry', 'instanced_static_mesh'):
                for index in (3, 7, 11, 15):
                    with self.subTest(position=position, program=name, index=index):
                        data = self.report_capture(position)
                        view = list(data['render_uniforms'][name]['view'])
                        # A tiny projective entry can make a large translated
                        # matrix almost singular despite a valid rotation.
                        view[index] += 2**-16
                        data['render_uniforms'][name]['view'] = view
                        with self.assertRaisesRegex(ValueError, name + ' affine view'):
                            capture.validate(data, expected)

    def test_wrong_rotation_cannot_expand_large_position_error_budget(self):
        position = [65536, -32768, 49152]
        view = capture.camera_view(position, 137, -27)
        # This change fits the absolute rotation floor, but is far larger than
        # float roundoff. Recompute a consistent translation and inverse so
        # rejection depends on the cap on the propagated rotation error.
        view[0] += 0.001
        view[12] = -capture.dot32([view[col*4] for col in range(3)], position)
        data = self.report_capture(position, 137, -27, view)
        with self.assertRaisesRegex(ValueError, 'geometry view/report'):
            capture.validate(data, args(position=position, yaw=137, pitch=-27, tod=0,
                                        qualified_renderer=None))

    def test_small_position_matrix_tolerance_is_unchanged(self):
        for name, field in (('geometry', 'view'), ('instanced_static_mesh', 'view'),
                            ('lighting', 'u_inverseView')):
            for error, accepted in ((0.0019, True), (0.0021, False)):
                data = self.report_capture()
                data['render_uniforms'][name][field][12] += error
                expected = args(position=[0, 0, 0], yaw=0, pitch=0, tod=0, qualified_renderer=None)
                with self.subTest(program=name, error=error):
                    if accepted:
                        self.assertEqual(capture.validate(data, expected)['verdict'], 'PASS')
                    else:
                        with self.assertRaises(ValueError):
                            capture.validate(data, expected)

    def test_requested_pose_rounds_through_float32_without_relaxing_tolerance(self):
        position = [1000.1, -2000.2, 0.1]
        angles = [1000.1, -10.1]
        for schema in ('luminumbra.render_benchmark.v2', contract.SCHEMA):
            with self.subTest(schema=schema):
                data = self.report_capture([contract.float32(value) for value in position],
                                           *(contract.float32(value) for value in angles))
                if schema == contract.SCHEMA:
                    data.update(artifact())
                expected = args(position=position, yaw=angles[0], pitch=angles[1], tod=0,
                                qualified_renderer=QUALIFIED if schema == contract.SCHEMA else None)
                self.assertEqual(capture.validate(data, expected)['verdict'], 'PASS')
                for offset, component in ((0.01, 0), (0.00002, 2)):
                    different = list(position)
                    different[component] += offset
                    with self.assertRaisesRegex(ValueError, 'reported/requested position'):
                        capture.validate(data, args(**dict(vars(expected), position=different)))
                with self.assertRaisesRegex(ValueError, 'reported/requested angles'):
                    capture.validate(data, args(**dict(vars(expected), yaw=angles[0] + 0.01)))

    def test_unresolvable_float32_camera_direction_is_rejected(self):
        data = self.report_capture()
        position = [contract.float32(1e20)] * 3
        data['camera'].update(position=position, yaw=30, pitch=20)
        data['capture_context']['last_world_streaming_position'] = position
        with self.assertRaisesRegex(ValueError, 'zero direction'):
            capture.validate(data, args(position=position, yaw=30, pitch=20, tod=0, qualified_renderer=None))

    def test_requested_pose_outside_float32_range_fails_closed(self):
        with self.assertRaisesRegex(ValueError, 'outside float32 range'):
            capture.validate(self.report_capture(), args(position=[1e300, 0, 0],
                                                         yaw=0, pitch=0, tod=0,
                                                         qualified_renderer=None))

    def test_v2_existing_report_checks_unchanged(self):
        # A complete synthetic v2 linked-uniform capture, without any v3 keys.
        data = self.report_capture()
        before = copy.deepcopy(data)
        result = capture.validate(data, args(position=[0, 0, 0], yaw=0, pitch=0, tod=0, qualified_renderer=None))
        self.assertEqual(result['verdict'], 'PASS')
        self.assertEqual(data, before)
        data.update(frames=4, warmup_frames=2, far_world=far_capture()['far_world'])
        data['far_world']['frames'][1]['settings']['water_cells_per_side'] = 0
        report_args = args(position=[0, 0, 0], yaw=0, pitch=0, tod=0, qualified_renderer=None)
        self.assertEqual(capture.validate(data, report_args)['verdict'], 'PASS')
        report_args.ladder_baseline = True
        with self.assertRaisesRegex(ValueError, 'water resolution'):
            capture.validate(data, report_args)
        data['far_world']['frames'][1]['settings']['water_cells_per_side'] = 16
        self.assertEqual(capture.validate(data, report_args)['verdict'], 'PASS')
        data.update(artifact())
        result = capture.validate(data, args(position=[0, 0, 0], yaw=0, pitch=0, tod=0))
        self.assertEqual(result['measurement']['verdict'], 'PASS')
        self.assertNotIn('measurement', result['max_absolute_errors'])
        self.assertTrue(all(isinstance(value, (int, float)) for value in result['max_absolute_errors'].values()))


def checkpoint(manifest, warmup):
    edit = manifest['actions'][-1]['tick']
    tick = manifest['commit_and_bake']
    return dict(edit=manifest['actions'][-1],
                edit_tick=edit, edit_frame=warmup + edit - 1, tick=tick, frame=warmup + tick - 1,
                committed=True, previous_generation=2, generation=3, snapshot_digest='fnv1a64:' + 'a' * 16,
                tiers=[dict(tier=i, generation=3, tiles=2, bricks=5, digest='fnv1a64:' + str(i) * 16)
                       for i in range(1, 6)])


def workload_artifact(kind, script):
    """Synthetic state evidence; never a native timing or scene qualification."""
    manifest = contract.traversal_manifest(script.read_bytes().decode('utf-8'))
    data = artifact()
    count = manifest['expected_ticks']
    data['schema'] = contract.WORKLOAD_SCHEMA
    data['frames'] = count
    data['far_world'] = far_capture(count)['far_world']
    original = data['frame_samples']
    data['frame_samples'] = [dict(copy.deepcopy(original[index % len(original)]), frame=index + 2,
                                  gpu_frame=index + 2) for index in range(count)]
    for metric in contract.METRICS:
        values = [row[metric] for row in data['frame_samples']]
        summary = perf.summarize(values, 'ms')
        data['distribution'][metric] = {key: summary[key] for key in contract.STATS}
        data['distribution'][metric].update(unit='ms', sample_count=count, unavailable_count=0)
        data['avg'][metric] = sum(values) / count
    for name in contract.PASSES:
        data['avg_ms'][name] = sum(row['passes'][name]['ms'] or 0 for row in data['frame_samples']) / count
    data['avg_ms']['total'] = data['avg']['gpu_pass_sum_ms']
    data['excluded_windows'][-1].update(first_frame=count + 2, last_frame=count + 2)
    observed = data['workload']
    observed.update({key: value for key, value in manifest.items()
                     if key not in ('path', 'point_ticks', 'actions', 'commit_and_bake')})
    observed.update(expected_frames=count, actual_ticks=count, script=script.read_bytes().decode('utf-8'),
                    script_path=script.name, measured_duration_seconds=0.001,
                    camera_samples=[contract.camera_sample(manifest, tick) for tick in range(1, count + 1)],
                    actions=[dict(tick=a['tick'], name=a['name'], succeeded=True,
                                  modified_chunks=1 if a['name'] in ('dig', 'fill') else 0)
                             for a in manifest['actions']], observations=[], reload=None)
    if 'commit_and_bake' in manifest:
        observed['checkpoint'] = checkpoint(manifest, 2)
    state, paused = 'gameplay', False
    document = 'hud'
    for tick in range(1, count + 1):
        for action in manifest['actions']:
            if action['tick'] == tick:
                if action['name'] == 'main_menu':
                    state, document = 'main_menu', 'main_menu'
                elif action['name'] == 'enter_world':
                    state, document = 'gameplay', 'hud'
                elif action['name'] in ('menu_open', 'menu_close'):
                    paused = action['name'] == 'menu_open'
                    document = 'pause' if paused else 'hud'
                elif action['name'] in ('settings_open', 'settings_close'):
                    document = 'settings' if action['name'] == 'settings_open' else 'pause'
        position = contract.camera_sample(manifest, tick)['position']
        transitions = []
        if kind == 'region_crossing' and tick in (2, count - 1):
            transitions = [dict(region=[0, 0], **{'from': 0 if tick == 2 else 1,
                                                'to': 1 if tick == 2 else 0})]
        observed['observations'].append(dict(
            tick=tick, frame=tick + 1, state=state, paused=paused,
            presentation_seconds=(2 + tick) / manifest['tick_rate'],
            ui_document=document if kind == 'menu_entry' else 'none',
            region=[math.floor(contract.float32(position[0]) / 512), math.floor(contract.float32(position[2]) / 512)],
            transitions=transitions, far_requested='ladder', far_effective='ladder', far_refusal='None',
            cave_requested=0, cave_effective=0, underground=kind == 'cave' and tick >= count // 2,
            camera_in_air=kind == 'cave',
            foliage_build_generation=tick, terrain_uploads=0, stream_queue_depth=0,
            stream_generation_batches=0, stream_meshing_batches=0, stream_pending_lod_chunks=0,
            stream_promotion_pending=False, region_scheduler_fault=False,
            terrain_upload_candidates=0, water_upload_candidates=0, foliage_pending=False,
            world_ready=True, settled=state == 'gameplay'))
    if kind == 'save_load':
        request = manifest['actions'][-1]['tick'] + 1
        observed['reload'] = dict(request_frame=request, first_settled_frame=request, elapsed_ms=1.0, settling_passes=1)
    data['settings'] = dict(gns_enabled=False,
        active_regions=dict(enabled=True, work_limit=0, hold_ticks=30, reduced_shift=1),
        far_mode=dict(requested='ladder', effective='ladder', refusal='None', cave_requested=0, cave_effective=0),
        graphics_preset='high', graphics_preset_status='named',
        effective_render=dict(render_scale=1.0, width=1280, height=720, vsync=False,
                              taau=True, ssao_quality=0, cloud_quality=2, fov=45.0,
                              ui_scale=1.0,
                              window_mode='windowed', window_visible=True, volumetric_quality=1))
    systems = {}
    for name, params in contract.render_registry().items():
        systems[name] = dict(enabled=True, params={
            key: ([contract.float32(v) for v in param['default']] if param['type'] == 'vec3'
                  else contract.float32(param['default'])) for key, param in params.items()})
    data['settings']['effective_render']['systems'] = systems
    data['settings']['render_overrides'] = copy.deepcopy(data['debug_overrides']['active'])
    data['settings']['simulation_identity'] = '0000000000000000'
    data['settings']['content_files'] = {
        name: 'fnv1a64:0000000000000000' for name in (
            'data/common/systems.json', 'data/common/foliage/scatter_set.json',
            'data/common/creatures/species/example.json', 'data/common/materials.json',
            'data/ui/main_menu.rml', 'res/shaders/water.frag', 'config/game-asset-packs.json',
            'assets/audio/music/themes/main_menu_theme.mp3',
            'game-assets/tree-small-02/1.0.0/data/models/trees/tree.lmesh',
            'inputs/systems_config.json', 'inputs/preset.json', 'inputs/user_settings.json')}
    content = data['settings']['content_files']
    # Match the native recursive inventories; their scan roots are not entries.
    # These 12 fixture files have at most six parent components each.
    roots = ('data', 'res', 'config', 'game-assets', 'assets/audio', 'inputs')
    for name in tuple(content):
        components = name.split('/')
        for count in range(len(components) - 1, 0, -1):
            parent = '/'.join(components[:count])
            if parent in roots:
                break
            content[parent + '/'] = None
    data['render_identity'] = contract.render_identity(data['settings'])
    foliage = dict(instances=12, candidates=2048, candidate_slots=4096, backend='gpu', observation='window_end')
    warm = perf.summarize([1.0, 2.0], 'ms')
    warm = {key: warm[key] for key in contract.STATS}
    warm.update(unit='ms', sample_count=2, unavailable_count=0)
    data['windows'] = dict(startup=dict(elapsed_ms=50.0, foliage=copy.deepcopy(foliage)),
        warmup=dict(frame_wall_samples_ms=[1.0, 2.0], distribution=warm, foliage=copy.deepcopy(foliage)),
        measured=dict(distribution=copy.deepcopy(data['distribution']['frame_wall_ms']), foliage=foliage))
    return data


class ScriptedWorkloadTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.scripts = {}
        for kind in contract.WORKLOADS:
            path = Path(self.directory.name) / (kind + '.traversal')
            lines = (FIXTURES / (kind.replace('_', '-') + '.traversal')).read_text(encoding='utf-8').splitlines()
            for index, line in enumerate(lines):
                tokens = line.split()
                if tokens[0] == 'duration_seconds':
                    tokens[1] = '1'
                elif tokens[0] == 'expected_ticks':
                    tokens[1] = '30'
                elif tokens[0] in ('point', 'action', 'commit_and_bake'):
                    self.assertEqual(int(tokens[1]) % 60, 0)
                    tokens[1] = str(int(tokens[1]) // 60)
                lines[index] = ' '.join(tokens)
            path.write_text('\n'.join(lines) + '\n', encoding='utf-8')
            self.scripts[kind] = path

    def test_session_authority_in_v4_baseline(self):
        script = self.scripts['save_load']
        data = workload_artifact('save_load', script)
        template = far_capture()['far_world']['frames'][0]
        data['far_world'] = dict(frames=[dict(copy.deepcopy(template), frame=index + 2,
                                            **session_authority()) for index in range(data['frames'])])
        update_far_summary(data)
        self.assertEqual(capture.validate(data, args(traversal=script, ladder_baseline=True))['verdict'], 'PASS')
        self.assertEqual(contract.validate(data, QUALIFIED, traversal=script, ladder_baseline=True)['verdict'], 'PASS')
        data['far_world']['frames'][1]['serving_committed_generation'] = 8
        for reader in (lambda: capture.validate(data, args(traversal=script, ladder_baseline=True)),
                       lambda: contract.validate(data, QUALIFIED, traversal=script, ladder_baseline=True)):
            with self.assertRaisesRegex(ValueError, 'Ladder baseline refused'):
                reader()

    def test_far_edited_fixture_holds_its_final_pose_and_validates(self):
        script = FIXTURES / 'far-edited.traversal'
        manifest = contract.traversal_manifest(script.read_bytes().decode('utf-8'))
        last_edit = manifest['actions'][-1]['tick']
        self.assertEqual(last_edit, 1360)
        held = {tuple(contract.camera_sample(manifest, tick)['position'] +
                      [contract.camera_sample(manifest, tick)['yaw'],
                       contract.camera_sample(manifest, tick)['pitch']])
                for tick in range(last_edit, manifest['expected_ticks'] + 1)}
        self.assertEqual(len(held), 1)
        data = workload_artifact('edit', script)
        contract.validate_workload(data, manifest)

    def test_every_workload_requires_named_graphics_preset(self):
        for kind, script in self.scripts.items():
            for status, preset in (('not_exposed', None), ('not_exposed', 'high'),
                                   ('named', None), ('named', ''), ('named', 1),
                                   ('unknown', None), ('unknown', 'high'), (None, None)):
                with self.subTest(kind=kind, status=status, preset=preset):
                    data = workload_artifact(kind, script)
                    data['settings'].update(graphics_preset=preset, graphics_preset_status=status)
                    data['render_identity'] = contract.render_identity(data['settings'])
                    with self.assertRaisesRegex(ValueError, 'graphics preset provenance'):
                        capture.validate(data, args(traversal=script))

    def test_named_graphics_preset_and_overrides_are_bound_to_identity(self):
        script = self.scripts["edit"]
        data = workload_artifact("edit", script)
        data['settings'].update(graphics_preset='high', graphics_preset_status='named')
        data['settings']['effective_render']['graphics'] = dict(
            base_preset='high', preset_revision=1,
            saved_overrides={'grass_density': 0.5}, session_overrides={'render_scale': 1.0})
        data['render_identity'] = contract.render_identity(data['settings'])
        self.assertEqual(capture.validate(data, args(traversal=script))['verdict'], 'PASS')
        data['settings']['effective_render']['graphics']['saved_overrides']['grass_density'] = 0.75
        with self.assertRaisesRegex(ValueError, 'render identity'):
            capture.validate(data, args(traversal=script))

    def test_workload_fixtures_match_current_surface_identity(self):
        reference = contract.traversal_manifest(
            (FIXTURES / 'surface-flight.traversal').read_text(encoding='utf-8'))
        preset = json.loads((FIXTURES.parents[2] / 'worlds/atlas/presets/default.json')
                            .read_text(encoding='utf-8'))
        self.assertEqual(reference['preset_revision'], preset['schema_rev'])
        for kind in contract.WORKLOADS:
            with self.subTest(kind=kind):
                manifest = contract.traversal_manifest(
                    (FIXTURES / (kind.replace('_', '-') + '.traversal'))
                    .read_text(encoding='utf-8'))
                for field in ('seed', 'preset', 'preset_revision', 'preset_identity',
                              'content_identity'):
                    self.assertEqual(manifest[field], reference[field], field)

    def test_scenario_definitions_are_well_formed_and_deterministic(self):
        self.assertEqual(set(contract.WORKLOADS), {'cave', 'edit', 'region_crossing', 'save_load', 'menu_entry'})
        for kind in contract.WORKLOADS:
            with self.subTest(kind=kind):
                text = (FIXTURES / (kind.replace('_', '-') + '.traversal')).read_bytes().decode('utf-8')
                first = contract.script_steps(text)
                self.assertEqual(first, contract.script_steps(text))
                self.assertEqual(first, contract.script_steps(text.replace('\n', '\r\n')))
                self.assertEqual(len(first), 1801)
                self.assertEqual([step['camera']['tick'] for step in first], list(range(1801)))
                self.assertEqual(contract.traversal_manifest(text)['kind'], kind)
                self.assertEqual(sum(len(step['actions']) for step in first),
                                 len(contract.traversal_manifest(text)['actions']))

    def test_new_workloads_validate_with_both_gns_settings(self):
        for kind, script in self.scripts.items():
            for gns in (False, True):
                with self.subTest(kind=kind, gns=gns):
                    data = workload_artifact(kind, script)
                    data['settings']['gns_enabled'] = gns
                    data['render_identity'] = contract.render_identity(data['settings'])
                    self.assertEqual(capture.validate(data, args(traversal=script))['verdict'], 'PASS')
                    self.assertEqual(contract.validate(data, QUALIFIED, traversal=script)['frames'], 30)

    def test_v4_requires_visible_window_for_native_qualification(self):
        script = self.scripts['save_load']
        for mode in ('windowed', 'borderless', 'fullscreen', 'headless'):
            data = workload_artifact('save_load', script)
            data['settings']['effective_render']['window_mode'] = mode
            data['render_identity'] = contract.render_identity(data['settings'])
            with self.subTest(mode=mode):
                if mode == 'headless':
                    with self.assertRaisesRegex(ValueError, 'headless'):
                        capture.validate(data, args(traversal=script))
                else:
                    self.assertEqual(capture.validate(data, args(traversal=script))['verdict'], 'PASS')

    def test_window_visibility_evidence_for_both_schemas(self):
        script = self.scripts['save_load']
        for schema in contract.SCHEMAS:
            for mode in ('windowed', 'borderless', 'fullscreen', 'headless'):
                for visible in (True, False, None, 0, 1, 'true', 'false', [], {}, 'missing'):
                    data = (workload_artifact('save_load', script)
                            if schema == contract.WORKLOAD_SCHEMA else artifact())
                    render = data['settings']['effective_render']
                    render.update(window_mode=mode, window_visible=visible)
                    if visible == 'missing':
                        del render['window_visible']
                    if visible is False:
                        override = {'cli:--hidden-window': 'true', 'cli:--window-mode': mode}
                        data['debug_overrides'] = {'active': override, 'declared': dict(override)}
                        data['settings']['render_overrides'] = dict(override)
                    if schema == contract.WORKLOAD_SCHEMA:
                        data['render_identity'] = contract.render_identity(data['settings'])
                    with self.subTest(schema=schema, mode=mode, visible=visible):
                        for validate in (lambda: contract.validate(data, QUALIFIED,
                                                                  traversal=script if schema == contract.WORKLOAD_SCHEMA else None),
                                         lambda: capture.validate(data, args(traversal=script)
                                                                  if schema == contract.WORKLOAD_SCHEMA else args())):
                            if mode == 'headless' and schema == contract.WORKLOAD_SCHEMA:
                                with self.assertRaisesRegex(ValueError, 'headless'):
                                    validate()
                            elif mode == 'headless' or visible is True:
                                self.assertEqual(validate()['verdict'], 'PASS')
                            else:
                                message = 'hidden-window' if visible is False else 'window_visible'
                                with self.assertRaisesRegex(ValueError, message):
                                    validate()

    def test_missing_or_malformed_visibility_blocks(self):
        for schema in contract.SCHEMAS:
            for settings in (None, [], {}, {'effective_render': None}, {'effective_render': []}, 'missing'):
                data = artifact()
                data['schema'] = schema
                data['settings'] = settings
                if settings == 'missing':
                    del data['settings']
                with self.subTest(schema=schema, settings=settings), self.assertRaisesRegex(ValueError, 'window_visible'):
                    contract.validate(data, QUALIFIED)

    def test_capture_producer_records_visibility_before_render_identity(self):
        source = (Path(__file__).resolve().parents[2] /
                  'src/luminumbra_client/main_client.cpp').read_text(encoding='utf-8')
        predicate = source.split('const bool hidden_window =', 1)[1].split(';', 1)[0]
        for condition in ('runtime_boot_recorder.enabled()', 'scenario_config.hidden_window',
                          'scenario_config.window_mode == WindowMode::Headless'):
            self.assertIn(condition, predicate)
        self.assertIn('if (hidden_window) {\n        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);', source)
        capture_source = source.split('j["schema"] = "luminumbra.render_benchmark.v3";', 1)[1]
        visibility, remainder = capture_source.split('{"window_visible",', 1)
        self.assertIn('j["settings"]["effective_render"] =', visibility)
        self.assertIn('!hidden_window && glfwGetWindowAttrib(window, GLFW_VISIBLE) == GLFW_TRUE', remainder)
        self.assertIn('j["settings"]["effective_render"].update(', remainder)
        self.assertLess(remainder.index('glfwGetWindowAttrib'),
                        remainder.index('Measurement::render_identity(j["settings"])'))

    def test_reload_waits_for_all_streaming_lanes(self):
        script = self.scripts['save_load']
        for key, value in (('stream_generation_batches', 1), ('stream_meshing_batches', 1),
                           ('stream_pending_lod_chunks', 1), ('stream_promotion_pending', True),
                           ('region_scheduler_fault', True)):
            data = workload_artifact('save_load', script)
            reload = data['workload']['reload']
            request = reload['request_frame']
            row = data['workload']['observations'][request - data['warmup_frames']]
            self.assertEqual(row['stream_queue_depth'], 0)
            self.assertEqual(row['terrain_upload_candidates'], 0)
            self.assertEqual(row['water_upload_candidates'], 0)
            row.update({key: value, 'settled': False})
            reload['first_settled_frame'] = request + 1
            with self.subTest(lane=key):
                self.assertEqual(capture.validate(data, args(traversal=script))['verdict'], 'PASS')
                # Neither a stale settled flag nor an earlier reported endpoint is valid.
                row['settled'] = True
                with self.assertRaisesRegex(ValueError, 'settled marker'):
                    capture.validate(data, args(traversal=script))
                row['settled'] = False
                reload['first_settled_frame'] = request
                with self.assertRaisesRegex(ValueError, 'first settled frame'):
                    capture.validate(data, args(traversal=script))
                reload['first_settled_frame'] = request + 1
                row[key] = -1 if type(value) is int else 1
                with self.assertRaises(ValueError):
                    capture.validate(data, args(traversal=script))

    def test_optional_audio_absence_is_validated_and_changes_identity(self):
        script = self.scripts['save_load']
        data = workload_artifact('save_load', script)
        original_identity = data['render_identity']
        content = data['settings']['content_files']
        audio_path = 'assets/audio/music/themes/main_menu_theme.mp3'
        for path in tuple(content):
            if path.startswith('assets/audio/'):
                del content[path]
        content['assets/audio'] = None
        data['render_identity'] = contract.render_identity(data['settings'])
        self.assertNotEqual(data['render_identity'], original_identity)
        self.assertEqual(capture.validate(data, args(traversal=script))['verdict'], 'PASS')
        absent_identity = data['render_identity']
        del content['assets/audio']
        data['render_identity'] = contract.render_identity(data['settings'])
        self.assertNotEqual(data['render_identity'], absent_identity)
        self.assertEqual(capture.validate(data, args(traversal=script))['verdict'], 'PASS')
        for path, value in (('assets/audio', 'absent'),
                            ('assets/private.mp3', 'fnv1a64:0000000000000000'),
                            ('assets/audio/../private.mp3', 'fnv1a64:0000000000000000'),
                            ('assets/audio/missing.ogg', None)):
            with self.subTest(path=path):
                invalid = copy.deepcopy(data)
                invalid['settings']['content_files'][path] = value
                invalid['render_identity'] = contract.render_identity(invalid['settings'])
                with self.assertRaises(ValueError):
                    capture.validate(invalid, args(traversal=script))
        content['assets/audio'] = None
        content[audio_path] = 'fnv1a64:0000000000000000'
        data['render_identity'] = contract.render_identity(data['settings'])
        with self.assertRaisesRegex(ValueError, 'absent audio tree'):
            capture.validate(data, args(traversal=script))
        del content[audio_path]
        content['assets/audio/empty/'] = None
        data['render_identity'] = contract.render_identity(data['settings'])
        with self.assertRaisesRegex(ValueError, 'absent audio tree'):
            capture.validate(data, args(traversal=script))

    def test_empty_content_directories_change_identity_and_restore_after_removal(self):
        script = self.scripts['edit']
        original = workload_artifact('edit', script)
        reference = Path(self.directory.name) / 'reference.json'
        reference.write_text(json.dumps(original), encoding='utf-8')
        pair_args = args(traversal=script, reference_capture=reference)
        for tree in ('data', 'res', 'config', 'game-assets', 'assets/audio'):
            with self.subTest(tree=tree):
                data = copy.deepcopy(original)
                content = data['settings']['content_files']
                path = tree + '/empty \u2603/'
                content[path] = None
                data['render_identity'] = contract.render_identity(data['settings'])
                self.assertNotEqual(data['render_identity'], original['render_identity'])
                self.assertEqual(capture.validate(data, args(traversal=script))['verdict'], 'PASS')
                with self.assertRaisesRegex(ValueError, 'identity differs'):
                    capture.validate(data, pair_args)
                data['settings']['content_files'] = dict(reversed(list(content.items())))
                self.assertEqual(contract.render_identity(data['settings']), data['render_identity'])
                self.assertEqual(capture.validate(data, args(traversal=script))['verdict'], 'PASS')
                del data['settings']['content_files'][path]
                data['render_identity'] = contract.render_identity(data['settings'])
                self.assertEqual(data['render_identity'], original['render_identity'])
                self.assertEqual(capture.validate(data, pair_args)['verdict'], 'PASS')

    def test_content_directory_markers_are_canonical_and_bounded(self):
        script = self.scripts['edit']
        # The slash is part of the 4096-byte key bound, including UTF-8 bytes.
        longest = 'data/' + '\u2603' * 1363 + 'x/'
        self.assertEqual(len(longest.encode('utf-8')), 4096)
        data = workload_artifact('edit', script)
        data['settings']['content_files'][longest] = None
        data['render_identity'] = contract.render_identity(data['settings'])
        self.assertEqual(capture.validate(data, args(traversal=script))['verdict'], 'PASS')
        for path, marker in ((longest[:-1] + 'x/', None),
                             ('data/empty/', 'fnv1a64:0000000000000000'),
                             ('data/empty/', False), ('data/empty', None),
                             ('data/empty//', None), ('data//empty/', None),
                             ('data/./empty/', None), ('data/../empty/', None),
                             ('data/empty\\child/', None), ('data/c:/', None),
                             ('inputs/empty/', None), ('assets/private/', None)):
            with self.subTest(path=path, marker=marker):
                invalid = workload_artifact('edit', script)
                invalid['settings']['content_files'][path] = marker
                invalid['render_identity'] = contract.render_identity(invalid['settings'])
                with self.assertRaisesRegex(ValueError, 'invalid workload content digest'):
                    capture.validate(invalid, args(traversal=script))

    def test_all_new_required_fields_are_enforced(self):
        script = self.scripts['save_load']
        original = workload_artifact('save_load', script)
        paths = [('settings',), ('render_identity',), ('windows',), ('workload', 'actions'),
                 ('workload', 'observations'), ('workload', 'reload')]
        for key in original['settings']:
            paths.append(('settings', key))
        for group in ('active_regions', 'effective_render', 'far_mode'):
            paths += [('settings', group, key) for key in original['settings'][group]]
        for window in ('startup', 'warmup', 'measured'):
            paths += [('windows', window, key) for key in original['windows'][window]]
            paths += [('windows', window, 'foliage', key) for key in original['windows'][window]['foliage']]
        paths += [('workload', 'observations', 0, key) for key in original['workload']['observations'][0]]
        paths += [('workload', 'actions', 0, key) for key in original['workload']['actions'][0]]
        paths += [('workload', 'reload', key) for key in original['workload']['reload']]
        for path in paths:
            data = copy.deepcopy(original)
            target = data
            for part in path[:-1]:
                target = target[part]
            del target[path[-1]]
            with self.subTest(path=path), self.assertRaises((ValueError, KeyError, TypeError)):
                capture.validate(data, args(traversal=script))

    def test_far_mode_observations_match_frame_refusals(self):
        script = FIXTURES / 'save-load.traversal'
        data = workload_artifact('save_load', script)
        row = data['workload']['observations'][0]
        row.update(far_effective='legacy', cave_effective=None)
        with self.assertRaisesRegex(ValueError, 'far mode observation'):
            capture.validate(data, args(traversal=script))
        row['far_refusal'] = 'ImmutableAuthorityUnavailable'
        data['far_world']['frames'][0].update(effective_mode='legacy', refusal=row['far_refusal'])
        update_far_summary(data)
        capture.validate(data, args(traversal=script))

    def test_bad_settings_counts_and_window_statistics(self):
        mutations = [lambda d: d['settings'].update(gns_enabled=1),
                     lambda d: d['settings']['active_regions'].update(enabled=1),
                     lambda d: d['settings']['active_regions'].update(work_limit=-1),
                     lambda d: d['settings']['active_regions'].update(work_limit=2**64),
                     lambda d: d['settings']['effective_render'].update(vsync=True),
                     lambda d: d['settings']['effective_render'].update(taau=1),
                     lambda d: d['settings']['effective_render'].update(render_scale=0.67),
                     lambda d: d['settings']['effective_render'].update(ui_scale=3.0),
                     lambda d: d['settings'].update(graphics_preset='quality', graphics_preset_status='not_exposed'),
                     lambda d: d['settings']['far_mode'].update(effective='legacy'),
                     lambda d: d['settings']['far_mode'].update(cave_effective=False),
                     lambda d: d['windows']['warmup']['distribution'].update(p99=0),
                     lambda d: d['windows']['measured']['distribution'].update(sample_count=29),
                     lambda d: d['windows']['measured']['foliage'].update(instances=5000),
                     lambda d: d['windows']['measured']['foliage'].update(candidates=5000),
                     lambda d: d['workload']['observations'][0].update(stream_queue_depth=1),
                     lambda d: d['windows']['measured']['foliage'].update(candidate_slots=True),
                     lambda d: d['windows']['measured']['foliage'].update(observation='capacity'),
                     lambda d: d['workload']['actions'][0].update(succeeded=False),
                     lambda d: d['workload']['observations'][0].update(region=[9, 0]),
                     lambda d: d['workload']['observations'][0].update(tick=0)]
        script = self.scripts['edit']
        for mutate in mutations:
            data = workload_artifact('edit', script)
            mutate(data)
            data['render_identity'] = contract.render_identity(data['settings'])
            with self.subTest(mutation=mutate), self.assertRaises(ValueError):
                capture.validate(data, args(traversal=script))

    def test_workload_evidence_cannot_be_relabelled(self):
        mutations = {
            'cave': [lambda d: [r.update(underground=False) for r in d['workload']['observations']],
                     lambda d: [r.update(camera_in_air=False) for r in d['workload']['observations']],
                     lambda d: [r.update(far_effective='legacy', cave_effective=None) for r in d['workload']['observations']]],
            'edit': [lambda d: d['workload']['actions'][0].update(modified_chunks=0)],
            'region_crossing': [lambda d: [r.update(transitions=[]) for r in d['workload']['observations']],
                                lambda d: d['settings']['active_regions'].update(enabled=False)],
            'save_load': [lambda d: d['workload']['reload'].update(first_settled_frame=20),
                          lambda d: d['workload']['reload'].update(elapsed_ms=1e9),
                          lambda d: d['workload']['reload'].update(request_frame=2)],
            'menu_entry': [lambda d: d['workload']['observations'][4].update(ui_document='pause'),
                           lambda d: d['workload']['observations'][2].update(paused=False),
                           lambda d: d['workload']['observations'][12].update(state='gameplay')],
        }
        for kind, cases in mutations.items():
            script = self.scripts[kind]
            for mutate in cases:
                data = workload_artifact(kind, script)
                mutate(data)
                with self.subTest(kind=kind), self.assertRaises(ValueError):
                    capture.validate(data, args(traversal=script))

    def test_region_uses_native_float_at_positive_and_negative_boundaries(self):
        script = self.scripts['edit']
        original = script.read_text(encoding='utf-8')
        for x, z, expected in ((511.99999, -512.00001, [1, -1]),
                               (511.9999, -512.0001, [0, -2])):
            text = original.replace('24 28 24 -135 -25', f'{x} 28 {z} -135 -25')
            script.write_text(text, encoding='utf-8')
            data = workload_artifact('edit', script)
            self.assertEqual(data['workload']['observations'][0]['region'], expected)
            self.assertEqual(capture.validate(data, args(traversal=script))['verdict'], 'PASS')
            data['workload']['observations'][0]['region'] = [0, 0]
            with self.assertRaisesRegex(ValueError, 'region does not match'):
                capture.validate(data, args(traversal=script))

    def test_resolved_registry_and_identity_are_required(self):
        script = self.scripts['edit']
        original = workload_artifact('edit', script)
        for name, entry in original['settings']['effective_render']['systems'].items():
            paths = [('enabled',)] + [('params', key) for key in entry['params']]
            for path in paths:
                data = copy.deepcopy(original)
                target = data['settings']['effective_render']['systems'][name]
                for part in path[:-1]:
                    target = target[part]
                del target[path[-1]]
                # A recomputed hash must not conceal missing registry evidence.
                data['render_identity'] = contract.render_identity(data['settings'])
                with self.subTest(name=name, path=path), self.assertRaises((KeyError, ValueError)):
                    capture.validate(data, args(traversal=script))
        for name in ('sky_lut_gpu', 'live_weather'):
            data = copy.deepcopy(original)
            data['settings']['effective_render']['systems'][name]['enabled'] = False
            with self.assertRaisesRegex(ValueError, 'identity does not match'):
                capture.validate(data, args(traversal=script))

    def test_comparison_rejects_changed_defaults_and_parameters(self):
        script = self.scripts['edit']
        original = workload_artifact('edit', script)
        reference = Path(self.directory.name) / 'reference.json'
        reference.write_text(json.dumps(original), encoding='utf-8')
        pair_args = args(traversal=script, reference_capture=reference)
        self.assertEqual(capture.validate(original, pair_args)['verdict'], 'PASS')
        systems = original['settings']['effective_render']['systems']
        mutations = [(name, None) for name in systems]
        mutations += [(name, param) for name, entry in systems.items() for param in entry['params']]
        for name, param in mutations:
            data = copy.deepcopy(original)
            entry = data['settings']['effective_render']['systems'][name]
            if param is None:
                entry['enabled'] = not entry['enabled']
            elif isinstance(entry['params'][param], list):
                entry['params'][param][0] += 0.125
            else:
                entry['params'][param] += 0.125
            # Default-file changes carry no CLI/env override; each capture is
            # individually valid, but the comparison must fail closed.
            data['render_identity'] = contract.render_identity(data['settings'])
            self.assertEqual(data['debug_overrides']['active'], {})
            self.assertEqual(capture.validate(data, args(traversal=script))['verdict'], 'PASS')
            with self.subTest(name=name, param=param), self.assertRaisesRegex(ValueError, 'identity differs'):
                capture.validate(data, pair_args)
        with self.assertRaisesRegex(ValueError, 'complete v4'):
            contract.require_matching_render_identity(artifact(), artifact())

    def test_render_identity_canonical_oracle(self):
        settings = {'b': [True, False, None, 1, 18446744073709551615, 1.5, -0.0], 'a': 'snow ☃'}
        self.assertEqual(contract.render_identity(settings), 'fnv1a64:bd4e71012aed102e')
        reordered = dict(reversed(list(settings.items())))
        self.assertEqual(contract.render_identity(settings), contract.render_identity(reordered))
        self.assertEqual(contract.render_identity(settings), contract.render_identity(json.loads(json.dumps(settings))))
        for value in (float('nan'), float('inf'), float('-inf')):
            with self.assertRaises(ValueError):
                contract.render_identity({'value': value})

    def test_comparison_rejects_simulation_and_content_changes(self):
        script = self.scripts['edit']
        original = workload_artifact('edit', script)
        reference = Path(self.directory.name) / 'reference.json'
        reference.write_text(json.dumps(original), encoding='utf-8')
        pair_args = args(traversal=script, reference_capture=reference)
        changes = [('simulation_identity', 'sim.water_high_res'),
                   ('simulation_identity', 'sim.ecology')]
        changes += [('content_files', path) for path in original['settings']['content_files']]
        for field, name in changes:
            data = copy.deepcopy(original)
            if field == 'simulation_identity':
                data['settings'][field] = ('1111111111111111' if name == 'sim.water_high_res'
                                           else '2222222222222222')
            elif name.endswith('/'):
                data['settings'][field][name + 'empty/'] = None
            else:
                data['settings'][field][name] = 'fnv1a64:1111111111111111'
            data['render_identity'] = contract.render_identity(data['settings'])
            with self.subTest(input=name):
                self.assertEqual(capture.validate(data, args(traversal=script))['verdict'], 'PASS')
                with self.assertRaisesRegex(ValueError, 'identity differs'):
                    capture.validate(data, pair_args)

    def test_simulation_and_content_identity_evidence_is_required(self):
        script = self.scripts['edit']
        mutations = [lambda s: s.update(simulation_identity=''),
                     lambda s: s.update(simulation_identity=0),
                     lambda s: s.update(content_files={}),
                     lambda s: s['content_files'].pop('data/common/systems.json'),
                     lambda s: s['content_files'].pop('data/common/foliage/scatter_set.json'),
                     lambda s: s['content_files'].pop('res/shaders/water.frag'),
                     lambda s: s['content_files'].pop('config/game-asset-packs.json'),
                     lambda s: s['content_files'].pop('game-assets/tree-small-02/1.0.0/data/models/trees/tree.lmesh'),
                     lambda s: s['content_files'].update({'data/../outside': 'fnv1a64:0000000000000000'}),
                     lambda s: s['content_files'].update({'assets/private.mp3': 'fnv1a64:0000000000000000'}),
                     lambda s: s['content_files'].update({'assets/audio/../private.mp3': 'fnv1a64:0000000000000000'}),
                     lambda s: s['content_files'].update({'data/common/materials.json': 'invalid'})]
        for mutate in mutations:
            data = workload_artifact('edit', script)
            mutate(data['settings'])
            data['render_identity'] = contract.render_identity(data['settings'])
            with self.subTest(settings=data['settings']), self.assertRaises(ValueError):
                capture.validate(data, args(traversal=script))

    def test_presentation_time_is_derived_from_script_ticks(self):
        # Recorded presentation phases must ignore time spent in startup/reload.
        for kind in ('edit', 'save_load', 'menu_entry'):
            script = self.scripts[kind]
            original = workload_artifact(kind, script)
            for delay in (0.25, 10.0, 600.0):
                data = copy.deepcopy(original)
                data['windows']['startup']['elapsed_ms'] += delay * 1000
                self.assertEqual(capture.validate(data, args(traversal=script))['verdict'], 'PASS')
                data['workload']['observations'][0]['presentation_seconds'] += delay
                with self.subTest(kind=kind, delay=delay), self.assertRaisesRegex(ValueError, 'presentation time'):
                    capture.validate(data, args(traversal=script))

    def test_comparison_requires_equal_warmup_presentation_offsets(self):
        script = self.scripts['edit']
        reference = workload_artifact('edit', script)
        candidate = copy.deepcopy(reference)
        offset = 60
        candidate['warmup_frames'] += offset
        for row in candidate['far_world']['frames']:
            row['frame'] += offset
        for row in candidate['frame_samples']:
            row['frame'] += offset
            row['gpu_frame'] += offset
        for row in candidate['workload']['observations']:
            row['frame'] += offset
            row['presentation_seconds'] += offset / 30
        candidate['excluded_windows'][0]['last_frame'] += offset
        for key in ('first_frame', 'last_frame'):
            candidate['excluded_windows'][1][key] += offset
        window = candidate['windows']['warmup']
        window['frame_wall_samples_ms'] += [1.0] * offset
        summary = perf.summarize(window['frame_wall_samples_ms'], 'ms')
        window['distribution'].update({key: summary[key] for key in contract.STATS})
        window['distribution']['sample_count'] += offset
        # Each capture is valid on its own, with identical settings identities.
        for data in (reference, candidate):
            self.assertEqual(capture.validate(data, args(traversal=script))['verdict'], 'PASS')
        contract.require_matching_render_identity(reference, copy.deepcopy(reference))
        with self.assertRaisesRegex(ValueError, 'warmup/presentation offset differs'):
            contract.require_matching_render_identity(reference, candidate)
        path = Path(self.directory.name) / 'warmup-reference.json'
        path.write_text(json.dumps(reference), encoding='utf-8')
        with self.assertRaisesRegex(ValueError, 'warmup/presentation offset differs'):
            capture.validate(candidate, args(traversal=script, reference_capture=path))

    def menu_budget_capture(self):
        script = self.scripts['menu_entry']
        data = workload_artifact('menu_entry', script)
        for sample, observation in zip(data['frame_samples'], data['workload']['observations']):
            if observation['ui_document'] in ('pause', 'settings', 'main_menu'):
                sample['passes'] = {name: dict(issued=False, ms=None) for name in contract.PASSES}
                sample['gpu_pass_sum_ms'] = 0.0
        refresh_pass_statistics(data)
        return budget_artifact(data)

    def test_far_budget_menu_entry_span_without_world_renders_validates(self):
        data = self.menu_budget_capture()
        menu_frames = {row['frame'] for row in data['workload']['observations']
                       if row['state'] == 'main_menu'}
        self.assertTrue(menu_frames)
        self.assertFalse(menu_frames & {row['timing_frame'] for row in data['far_budget']['frames']})
        before = copy.deepcopy(data)
        for required in (False, True):
            with self.subTest(required=required):
                self.assertEqual(contract.validate(data, QUALIFIED, traversal=self.scripts['menu_entry'],
                                                   far_budget=required)['verdict'], 'PASS')
        self.assertEqual(data, before)

    def test_far_budget_menu_frame_cannot_claim_a_world_render(self):
        for document in ('pause', 'settings', 'main_menu'):
            broken = budget_artifact(workload_artifact('menu_entry', self.scripts['menu_entry']))
            index = next(i for i, row in enumerate(broken['workload']['observations'])
                         if row['ui_document'] == document)
            # Keep the budget render and join, but identify the originating
            # menu frame honestly as having issued no world-render passes.
            sample = broken['frame_samples'][index]
            sample['passes'] = {name: dict(issued=False, ms=None) for name in contract.PASSES}
            sample['gpu_pass_sum_ms'] = 0.0
            refresh_pass_statistics(broken)
            with self.subTest(document=document):
                with self.assertRaisesRegex(ValueError, 'no originating sample'):
                    contract.validate(broken, QUALIFIED, traversal=self.scripts['menu_entry'])

    def test_far_budget_menu_span_cannot_excuse_a_missing_world_join(self):
        data = self.menu_budget_capture()
        data['far_budget']['frames'][-1].update(timing_frame=None, phase='cold_or_settling')
        with self.assertRaisesRegex(ValueError, 'missing far budget timing frames'):
            contract.validate(data, QUALIFIED, traversal=self.scripts['menu_entry'])

    def test_menu_only_frames_can_have_no_scene_passes(self):
        script = self.scripts['menu_entry']
        data = workload_artifact('menu_entry', script)

        def clear_passes(row):
            row['passes'] = {name: dict(issued=False, ms=None) for name in contract.PASSES}
            row['gpu_pass_sum_ms'] = 0.0

        documents = set()
        for sample, observation in zip(data['frame_samples'], data['workload']['observations']):
            if observation['ui_document'] in ('pause', 'settings', 'main_menu'):
                documents.add(observation['ui_document'])
                clear_passes(sample)
        self.assertEqual(documents, {'pause', 'settings', 'main_menu'})
        refresh_pass_statistics(data)
        self.assertEqual(capture.validate(data, args(traversal=script))['verdict'], 'PASS')
        self.assertEqual(len(data['frame_samples']), data['frames'])
        # Gameplay still requires scene timers, including gameplay in this script.
        index = next(i for i, row in enumerate(data['workload']['observations'])
                     if row['ui_document'] == 'hud')
        clear_passes(data['frame_samples'][index])
        refresh_pass_statistics(data)
        with self.assertRaisesRegex(ValueError, 'no render pass timers issued'):
            capture.validate(data, args(traversal=script))

    def test_reload_settling_passes_are_required_and_strict(self):
        script = self.scripts['save_load']
        for value in (None, False, 0, -1, 1.5, 2**64):
            data = workload_artifact('save_load', script)
            data['workload']['reload']['settling_passes'] = value
            with self.subTest(value=value), self.assertRaisesRegex(ValueError, 'reload settling passes'):
                capture.validate(data, args(traversal=script))
        data = workload_artifact('save_load', script)
        del data['workload']['reload']['settling_passes']
        with self.assertRaises(KeyError):
            contract.validate(data)
        data = workload_artifact('save_load', script)
        data['workload']['reload']['settling_passes'] = 600
        capture.validate(data, args(traversal=script))

    def test_reload_without_settlement_is_rejected(self):
        script = self.scripts['save_load']
        data = workload_artifact('save_load', script)
        request = data['workload']['reload']['request_frame']
        data['workload']['reload'] = None
        for row in data['workload']['observations']:
            if row['frame'] >= request:
                row.update(settled=False, stream_meshing_batches=1, stream_pending_lod_chunks=1)
        with self.assertRaisesRegex(ValueError, 'did not settle after reload'):
            capture.validate(data, args(traversal=script))

    def test_reload_duration_covers_every_complete_frame_interval(self):
        script = FIXTURES / 'save-load.traversal'
        original = workload_artifact('save_load', script)
        # The committed script requests frame 301 with the synthetic two-frame
        # warmup; complete frames 302 and 303 below total exactly 19 ms.
        request = original['workload']['reload']['request_frame']
        self.assertEqual(request, 301)
        settled = request + 3
        for row in original['workload']['observations']:
            if request <= row['frame'] < settled:
                row.update(settled=False, stream_queue_depth=1)
        original['workload']['reload']['first_settled_frame'] = settled
        samples = original['frame_samples']
        samples[request - 2 + 1]['frame_wall_ms'] = 9.0
        samples[request - 2 + 2]['frame_wall_ms'] = 10.0
        values = [row['frame_wall_ms'] for row in samples]
        summary = perf.summarize(values, 'ms')
        original['distribution']['frame_wall_ms'].update({key: summary[key] for key in contract.STATS})
        original['avg']['frame_wall_ms'] = sum(values) / len(values)
        original['windows']['measured']['distribution'] = copy.deepcopy(original['distribution']['frame_wall_ms'])
        complete = sum(row['frame_wall_ms'] for row in samples[request - 2 + 1:settled - 2])
        self.assertEqual(complete, 19.0)
        for elapsed in (0.0, complete - 0.01):
            data = copy.deepcopy(original)
            data['workload']['reload']['elapsed_ms'] = elapsed
            with self.subTest(elapsed=elapsed), self.assertRaisesRegex(ValueError, 'complete frame intervals'):
                capture.validate(data, args(traversal=script))
        for elapsed in (complete, complete - 0.0000005, complete + 0.01):
            data = copy.deepcopy(original)
            data['workload']['reload']['elapsed_ms'] = elapsed
            self.assertEqual(capture.validate(data, args(traversal=script))['verdict'], 'PASS')

    def test_reference_capture_cli_enforces_render_identity(self):
        script = self.scripts['edit']
        data = workload_artifact('edit', script)
        reference = Path(self.directory.name) / 'reference.json'
        reference.write_text(json.dumps(data), encoding='utf-8')
        candidate = Path(self.directory.name) / 'candidate.json'
        command = isolated_script(capture.__file__, str(candidate), '--qualified-renderer', QUALIFIED,
                                  '--traversal', str(script), '--reference-capture', str(reference))
        for changed in (False, True):
            if changed:
                data['settings']['effective_render']['systems']['live_weather']['enabled'] = False
                data['render_identity'] = contract.render_identity(data['settings'])
            candidate.write_text(json.dumps(data), encoding='utf-8')
            result = subprocess.run(command, capture_output=True, text=True, check=False)
            self.assertEqual(result.returncode, 1 if changed else 0, result.stdout + result.stderr)
            verdict = json.loads(result.stdout)
            if changed:
                self.assertIn('render identity differs', verdict['reason'])
            else:
                self.assertEqual(verdict['reference_render_identity'], data['render_identity'])

    def test_script_refusals(self):
        text = self.scripts['edit'].read_text(encoding='utf-8')
        for candidate in (text.replace('traversal.v2', 'traversal.v3'),
                          text.replace('workload edit', 'workload unknown'),
                          text.replace('actions 2', 'actions 65'),
                          text.replace('action 2 dig', 'action 0 dig'),
                          text.replace('action 5 fill', 'action 2 fill'),
                          text.replace('point 30', 'point 29'),
                          text.replace(' 8 12 8 8', ' 8 12 8 nan'),
                          text.replace(' 8 12 8 8', ' 8 12 8 17'),
                          text.replace('point 0', 'point 1'), text + 'unknown 1',
                          text[:-3], text + (' ' * (1024 * 1024))):
            with self.subTest(candidate=candidate[:80]), self.assertRaises(ValueError):
                contract.traversal_manifest(candidate)

    def test_versions_and_older_reports(self):
        self.assertEqual(contract.WORKLOAD_SCHEMA, 'luminumbra.render_benchmark.v4')
        self.assertEqual(capture.validate(artifact(), args())['verdict'], 'PASS')
        script = self.scripts['edit']
        for schema in (contract.SCHEMA, 'luminumbra.render_benchmark.v5'):
            data = workload_artifact('edit', script)
            data['schema'] = schema
            with self.assertRaises(ValueError):
                capture.validate(data, args(traversal=script))

    def test_all_versions_join_terrain_capture_without_graphics_dependencies(self):
        manifest = dict(color_dimensions=[1280, 720], gbuffer_dimensions=[1280, 720],
                        render_frame=40, far={'wanted': 1})
        benchmark = dict(width=1280, height=720, internal_width=1280, internal_height=720,
                         terrain_coverage=dict(capture_complete=True, frame_observations=[
                             dict(render_frame=40, benchmark_phase='capture', far={'wanted': 1})]))
        for schema in ('luminumbra.render_benchmark.v2', *contract.SCHEMAS):
            with self.subTest(schema=schema):
                benchmark['schema'] = schema
                self.assertEqual(contract.validate_terrain_benchmark(manifest, benchmark)['capture_frame'], 40)
                bad = copy.deepcopy(benchmark)
                bad['terrain_coverage']['frame_observations'] *= 2
                with self.assertRaises(ValueError):
                    contract.validate_terrain_benchmark(manifest, bad)
                bad = copy.deepcopy(benchmark)
                bad['terrain_coverage']['frame_observations'][0]['far']['wanted'] = 2
                with self.assertRaises(ValueError):
                    contract.validate_terrain_benchmark(manifest, bad)
        benchmark['schema'] = 'luminumbra.render_benchmark.v5'
        with self.assertRaisesRegex(ValueError, 'Unknown benchmark schema'):
            contract.validate_terrain_benchmark(manifest, benchmark)

    def test_new_schema_cli_and_opt_in_budget(self):
        import render_budget
        script = self.scripts['menu_entry']
        data = workload_artifact('menu_entry', script)
        path = Path(self.directory.name) / 'capture.json'
        path.write_text(json.dumps(data), encoding='utf-8')
        command = isolated_script(capture.__file__, str(path), '--qualified-renderer', QUALIFIED,
                                  '--traversal', str(script))
        result = subprocess.run(command, capture_output=True, text=True, check=False)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(json.loads(result.stdout)['verdict'], 'PASS')
        self.assertEqual(render_budget.evaluate(data)['workload_kind'], 'menu_entry')



class PresetContractTests(unittest.TestCase):
    def test_optional_v3_preset_fields_accept_old_and_bind_new(self):
        data = artifact()
        contract.validate(data, QUALIFIED)
        for preset in ('low', 'medium', 'high', 'ultra'):
            data['settings'].update(graphics_preset=preset, graphics_preset_status='named')
            data['settings']['effective_render']['graphics'] = {'base_preset': preset, 'preset_revision': 4}
            contract.validate(data, QUALIFIED)
        for mutation in (lambda d: d['settings'].update(graphics_preset=''),
                         lambda d: d['settings'].update(graphics_preset=1),
                         lambda d: d['settings'].update(graphics_preset_status='detected'),
                         lambda d: d['settings'].pop('graphics_preset_status'),
                         lambda d: d['settings']['effective_render']['graphics'].update(base_preset='low'),
                         lambda d: d['settings']['effective_render'].pop('graphics')):
            changed = copy.deepcopy(data)
            mutation(changed)
            with self.assertRaisesRegex(ValueError, 'graphics_preset'):
                contract.validate(changed, QUALIFIED)

    def test_shared_v3_capture_block_records_preset_before_v4_identity(self):
        root = Path(__file__).resolve().parents[2]
        source = (root / 'src/luminumbra_client/main_client.cpp').read_text(encoding='utf-8')
        start = source.index('if (benchmark_v3) {\n                    benchmark_queries->drain();')
        end = source.index('if (benchmark_v4) {', start)
        shared = source[start:end]
        for assignment in ('j["settings"]["graphics_preset"] =',
                           'j["settings"]["graphics_preset_status"] = "named";',
                           'j["settings"]["effective_render"]["graphics"] ='):
            self.assertEqual(source.count(assignment), 1)
            self.assertIn(assignment, shared)
        self.assertIn('GraphicsPresetName(resolved_graphics.base_preset)', shared)
        self.assertIn('Measurement::graphics_configuration(graphics_state.Settings(),', shared)
        self.assertIn('const bool benchmark_v3 = benchmark_schema == "v3" || benchmark_v4;', source)
        loader = (root / 'src/luminumbra_common/core/SystemConfig.cpp').read_text(encoding='utf-8')
        self.assertIn('ParseUserSection(data, candidate);', loader)
        self.assertIn('if (!ParseGraphicsSection(data, candidate, legacy, error))', loader)
        self.assertIn('.needs_first_launch_detection = false,', loader)


if __name__ == '__main__':
    unittest.main()
