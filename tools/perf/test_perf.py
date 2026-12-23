#!/usr/bin/env python3

from __future__ import annotations

import copy
import io
import json
import platform
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import perf


def run_document(samples: list[float], key: str = "same") -> dict:
    document = {
        "schema": perf.SCHEMA,
        "status": "evaluated",
        "enforcement": "gating",
        "reasons": [],
        "workload": {
            "id": "fixture",
            "version": "1",
            "layer": "algorithms",
            "parameters": {"size": 10},
            "evidence_contract": "server-smoke",
            "fixture_hash": "f" * 40,
        },
        "build": {
            "commit": "a" * 40,
            "preset": "perf",
            "compiler": {"id": "fixture", "version": "1", "target": "fixture"},
            "configuration": {
                "build_type": "RelWithDebInfo",
                "effective_flags_sha256": "c" * 64,
                "asan": "OFF",
                "coverage": "OFF",
                "diligent": "OFF",
                "frame_pointers": "ON",
                "tracy": "OFF",
                "warnings_as_errors": "ON",
            },
            "renderer": "none",
            "binary": "fixture",
            "binary_sha256": "b" * 64,
        },
        "platform": {
            "os": "fixture",
            "os_release": "1",
            "architecture": "fixture",
            "cpu": "fixture",
        },
        "sample_policy": {"warmup": 0, "samples": len(samples)},
        "metric_schema": {"wall_time": {"unit": "ms", "direction": "lower"}},
        "comparability_key": "pending",
        "metrics": {"wall_time": perf.summarize(samples, "ms", "lower")},
    }
    document["comparability_key"] = perf.stable_hash(perf.canonical_identity(document))
    if key != "same":
        document["comparability_key"] = key
    return document


def hardware_renderer():
    return dict(vendor="NVIDIA Corporation", renderer="NVIDIA GeForce RTX 5070 Ti/PCIe/SSE2",
                version="4.6.0 NVIDIA 580.0", software=False)


def far_capture(count=4, warmup=2):
    rows = [dict(frame=frame, requested_mode="ladder", effective_mode="ladder", refusal="None",
                 submission_refusal="None", suppressed=False, coverage_settled=True,
                 content_identity="18446744073709551615",
                 streaming=dict(generation_pending=0, meshing_pending=0, terrain_uploads_pending=0,
                                generation_outstanding=False, meshing_outstanding=False),
                 settings=dict(gns_compiled=True, active_regions=True,
                               water_cells_per_side=16, grass_density_scale=1.6))
            for frame in range(warmup, warmup + count)]
    data = dict(schema="luminumbra.render_benchmark.v3", frames=count, warmup_frames=warmup,
                gl_renderer=hardware_renderer(), far_world=dict(frames=rows))
    update_far_summary(data)
    return data


def update_far_summary(data):
    rows = data['far_world']['frames']
    summary = {key: {} for key in ('requested_mode', 'effective_mode', 'refusal', 'submission_refusal')}
    for row in rows:
        for key in summary:
            summary[key][row[key]] = summary[key].get(row[key], 0) + 1
    summary['suppressed_frames'] = sum(row['suppressed'] for row in rows)
    summary['unsettled_frames'] = sum(not row['coverage_settled'] or any(row['streaming'].values()) for row in rows)
    data['far_world']['summary'] = summary


def refused_diagnostics_capture():
    data = far_capture()
    template = data['far_world']['frames'][0]
    data.update(frames=240, warmup_frames=400,
                debug_overrides={'active': {'cli:--far-ladder-diagnostics': 'true'}})
    data['far_world']['frames'] = [dict(copy.deepcopy(template), frame=400 + index,
        effective_mode='legacy', refusal='ImmutableAuthorityUnavailable', coverage_settled=False,
        content_identity='0', authority_kind='fixture', world_epoch=0, committed_generation=0,
        serving_committed_generation=0, serving_serial=0, target_serial=0,
        manifest_fingerprint='0', latest_target_ready=False, source_error=0, capture_error=0,
        refresh_work=None) for index in range(240)]
    data['far_world']['diagnostics_binding'] = dict(enabled=True, attempted=True, attached=False,
        refused=True, refusal='None', error='Source capture membership exceeds its limit.', epoch=7)
    update_far_summary(data)
    return data


def v2_diagnostics_capture():
    """A v2-shaped capture: no debug_overrides key, intent recorded only by the binding."""
    data = refused_diagnostics_capture()
    data['schema'] = 'luminumbra.render_benchmark.v2'
    del data['debug_overrides']
    return data


def default_binding():
    return dict(enabled=False, attempted=False, attached=False, refused=False,
                refusal='None', error='', epoch=0)


class GlRendererValidationTest(unittest.TestCase):
    def test_native_clients_require_renderer_even_with_default_backend(self):
        for binary in ("luminumbra_client_app", "luminumbra_client_qa_app.exe"):
            document = run_document([1.0, 2.0])
            document["enforcement"] = "observation"
            document["workload"].update(layer="end-to-end", evidence_contract="process-exit")
            document["build"]["binary"] = binary
            document["comparability_key"] = perf.stable_hash(perf.canonical_identity(document))
            with self.subTest(binary=binary):
                self.assertIn("missing gl_renderer", " ".join(perf.validate_run(document)))
                document["gl_renderer"] = hardware_renderer()
                document["comparability_key"] = perf.stable_hash(perf.canonical_identity(document))
                self.assertEqual(perf.validate_run(document), [])

    def test_validate_requires_hardware_for_opengl_and_ladder_timings(self):
        translated = dict(vendor="Microsoft Corporation", renderer="D3D12 (NVIDIA GeForce RTX 5070 Ti)",
                          version="4.6 (Core Profile) Mesa 24.0", software=False)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "timing.json"
            for ladder in (False, True):
                for renderer, refusal in (
                    (None, "missing gl_renderer"),
                    (dict(hardware_renderer(), renderer="llvmpipe", software=True), "software"),
                    (translated, "Mesa D3D12 translation layer"),
                    (dict(translated, software=True), "Mesa D3D12 translation layer"),
                    (dict(translated, vendor="Mesa", renderer="D3D12 (AMD Radeon RX 6800 XT)"),
                     "Mesa D3D12 translation layer"),
                    (dict(hardware_renderer(), software=0), "boolean"),
                    (dict(hardware_renderer(), version=""), "version"),
                    (hardware_renderer(), ""),
                    (dict(hardware_renderer(), vendor="Microsoft Corporation"), ""),
                    (dict(translated, vendor="AMD",
                          renderer="AMD Radeon RX 6800 XT (radeonsi, LLVM 18.1.8)"), ""),
                    (dict(translated, vendor="Mesa", renderer="AMD Radeon RX 6800 XT D3D12 (metadata)"), ""),
                ):
                    document = far_capture() if ladder else run_document([1.0, 2.0])
                    if renderer is None:
                        document.pop("gl_renderer", None)
                    else:
                        document["gl_renderer"] = renderer
                    if not ladder:
                        document["build"]["renderer"] = "opengl"
                        document["comparability_key"] = perf.stable_hash(perf.canonical_identity(document))
                    path.write_text(json.dumps(document), encoding="utf-8")
                    args = ["validate", str(path)] + (["--ladder-baseline"] if ladder else [])
                    with self.subTest(ladder=ladder, renderer=renderer), mock.patch(
                            "sys.stderr", new_callable=io.StringIO) as errors:
                        self.assertEqual(perf.main(args), int(bool(refusal)), errors.getvalue())
                        self.assertIn(refusal, errors.getvalue())

    def test_opengl_runner_propagates_the_observed_device(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "run.json"
            evidence = Path(directory) / "capture.json"
            manifest = Path(directory) / "build.json"
            write_build_manifest(manifest)
            for software in (True, False):
                device = dict(hardware_renderer(), software=software)
                payload = json.dumps({"gl_renderer": device})
                with self.subTest(software=software):
                    status = perf.main([
                        "run", "--workload", "fixture", "--layer", "rendering-cpu",
                        "--renderer", "opengl", "--evidence", str(evidence),
                        "--build-manifest", str(manifest), "--commit", "a" * 40,
                        "--samples", "1", "--warmup", "0", "--output", str(output),
                        "--", sys.executable, "-B", "-c",
                        "import pathlib,sys; pathlib.Path(sys.argv[1]).write_text(sys.argv[2])",
                        str(evidence), payload,
                    ])
                    self.assertEqual(status, int(software))
                    if not software:
                        self.assertEqual(perf.load_run(output)["gl_renderer"], device)


class FarModeReportingTest(unittest.TestCase):
    def test_far_modes_and_mismatch_reason_required_for_all_captures(self):
        for schema in ("v2", "v3", "v4"):
            for missing in ("far_world", "requested_mode", "effective_mode", "refusal", "None"):
                data = far_capture()
                data["schema"] = "luminumbra.render_benchmark." + schema
                row = data["far_world"]["frames"][1]
                row["effective_mode"] = "legacy"
                row["refusal"] = "ImmutableAuthorityUnavailable"
                update_far_summary(data)
                perf.validate_far_world_reporting(data)
                if missing == "far_world":
                    del data[missing]
                elif missing == "None":
                    row["refusal"] = "None"
                    update_far_summary(data)
                else:
                    del row[missing]
                with self.subTest(schema=schema, missing=missing), self.assertRaises(ValueError):
                    perf.validate_far_world_reporting(data)

    def test_requested_diagnostics_never_ladder_names_binding_refusal(self):
        data = refused_diagnostics_capture()
        with self.assertRaisesRegex(ValueError, 'Source capture membership exceeds its limit') as raised:
            perf.validate_far_world_reporting(data)
        for fragment in ('diagnostics requested', '240 measured frames', "'legacy': 240",
                         "'ImmutableAuthorityUnavailable': 240", 'binding refusal None'):
            self.assertIn(fragment, str(raised.exception))

    def test_legacy_capture_without_diagnostics_remains_valid(self):
        for schema_v2 in (False, True):
            data = v2_diagnostics_capture() if schema_v2 else refused_diagnostics_capture()
            if not schema_v2:
                data['debug_overrides']['active'].clear()
            data['far_world']['diagnostics_binding'] = default_binding()
            with self.subTest(v2=schema_v2):
                perf.validate_far_world_reporting(data)
        data = v2_diagnostics_capture()
        del data['far_world']['diagnostics_binding']
        perf.validate_far_world_reporting(data)

    def test_v2_diagnostics_without_ladder_frames_is_refused(self):
        outcomes = (dict(enabled=True, attempted=True, attached=False, refused=True, refusal='None',
                         error='Source capture membership exceeds its limit.', epoch=7),
                    dict(enabled=True, attempted=False, attached=False, refused=False,
                         refusal='None', error='', epoch=0),
                    dict(enabled=True, attempted=True, attached=True, refused=False,
                         refusal='None', error='', epoch=3),
                    dict(enabled=False, attempted=False, attached=False, refused=False,
                         refusal='None',
                         error='systems.json render.far_world_ladder.enabled is false.', epoch=0))
        for binding in outcomes:
            data = v2_diagnostics_capture()
            data['far_world']['diagnostics_binding'] = binding
            self.assertNotIn('debug_overrides', data)
            with self.subTest(binding=binding), self.assertRaisesRegex(
                    ValueError, 'diagnostics requested but no Ladder effective mode in 240 measured'):
                perf.validate_far_world_reporting(data)

    def test_v2_diagnostics_with_a_ladder_frame_is_valid(self):
        data = v2_diagnostics_capture()
        data['far_world']['frames'][-1]['effective_mode'] = 'ladder'
        update_far_summary(data)
        perf.validate_far_world_reporting(data)

    def test_requested_diagnostics_with_one_ladder_frame_is_valid(self):
        for value in ('true', 'false', '', '0'):
            data = refused_diagnostics_capture()
            data['debug_overrides']['active']['cli:--far-ladder-diagnostics'] = value
            data['far_world']['frames'][-1]['effective_mode'] = 'ladder'
            update_far_summary(data)
            perf.validate_far_world_reporting(data)

    def test_requested_diagnostics_missing_binding_or_frame_evidence(self):
        for absent in ('diagnostics_binding', 'far_world'):
            data = refused_diagnostics_capture()
            if absent == 'far_world':
                del data[absent]
            else:
                del data['far_world'][absent]
            with self.subTest(absent=absent), self.assertRaisesRegex(ValueError, 'binding outcome not recorded'):
                perf.validate_far_world_reporting(data)

    def test_binding_shape_and_conflicting_outcome_are_refused_without_flag(self):
        valid = refused_diagnostics_capture()['far_world']['diagnostics_binding']
        mutations = [None, [], dict(valid, unexpected=1), dict(valid, attached=True)]
        for key in valid:
            missing = dict(valid)
            del missing[key]
            mutations.append(missing)
        for key in ('enabled', 'attempted', 'attached', 'refused'):
            mutations.extend(dict(valid, **{key: value}) for value in (0, 1, 'true', None))
        for key in ('refusal', 'error'):
            mutations.extend(dict(valid, **{key: value}) for value in (0, None, []))
        mutations.extend(dict(valid, epoch=value) for value in (-1, 2**64, True, 1.0, '7', None))
        for mutation in mutations:
            data = refused_diagnostics_capture()
            data['debug_overrides']['active'].clear()
            data['far_world']['diagnostics_binding'] = mutation
            with self.subTest(binding=mutation), self.assertRaisesRegex(ValueError, 'diagnostics binding'):
                perf.validate_far_world_reporting(data)
        for epoch in (0, 2**64 - 1):
            data['far_world']['diagnostics_binding'] = dict(default_binding(), epoch=epoch)
            perf.validate_far_world_reporting(data)

    def test_binding_lifecycle_contradictions_are_refused(self):
        # The engine only attempts an enabled binding and only attaches or refuses an attempted one.
        contradictions = (dict(default_binding(), attached=True),
                          dict(default_binding(), refused=True),
                          dict(default_binding(), attempted=True),
                          dict(default_binding(), enabled=True, attached=True),
                          dict(default_binding(), enabled=True, refused=True),
                          dict(default_binding(), attempted=True, attached=True),
                          dict(default_binding(), attempted=True, refused=True))
        for binding in contradictions:
            for schema_v2 in (False, True):
                data = v2_diagnostics_capture() if schema_v2 else refused_diagnostics_capture()
                data['far_world']['diagnostics_binding'] = binding
                with self.subTest(binding=binding, v2=schema_v2), self.assertRaisesRegex(
                        ValueError, 'invalid far-world diagnostics binding outcome'):
                    perf.validate_far_world_reporting(data)
        for binding in (default_binding(), dict(default_binding(), enabled=True),
                        dict(default_binding(), enabled=True, attempted=True)):
            data = refused_diagnostics_capture()
            data['debug_overrides']['active'].clear()
            data['far_world']['diagnostics_binding'] = binding
            with self.subTest(binding=binding):
                try:
                    perf.validate_far_world_reporting(data)
                except ValueError as error:
                    self.assertNotIn('diagnostics binding outcome', str(error))

    def test_zero_water_resolution_is_valid_for_diagnostic_captures(self):
        for index in range(4):
            with self.subTest(index=index):
                data = far_capture()
                data['far_world']['frames'][index]['settings']['water_cells_per_side'] = 0
                perf.validate_far_world_reporting(data)

    def test_zero_water_resolution_is_refused_for_ladder_baselines(self):
        for index in range(4):
            with self.subTest(index=index):
                data = far_capture()
                data['far_world']['frames'][index]['settings']['water_cells_per_side'] = 0
                with self.assertRaisesRegex(ValueError, 'water resolution'):
                    perf.validate_far_world_reporting(data, ladder_baseline=True)
                data['far_world']['frames'][index]['settings']['water_cells_per_side'] = 16
                perf.validate_far_world_reporting(data, ladder_baseline=True)

    def test_unavailable_identity_refuses_each_ladder_frame(self):
        for index in range(4):
            for identity in ('0', '00', '00000000000000000000'):
                with self.subTest(index=index, identity=identity):
                    data = far_capture()
                    data['far_world']['frames'][index]['content_identity'] = identity
                    perf.validate_far_world_reporting(data)
                    with self.assertRaisesRegex(ValueError, 'Ladder baseline refused.*identity.*unavailable'):
                        perf.validate_far_world_reporting(data, ladder_baseline=True)
                    data['far_world']['frames'][index]['content_identity'] = '1'
                    perf.validate_far_world_reporting(data, ladder_baseline=True)

    def test_missing_or_invalid_identity_is_always_refused(self):
        for identity in (None, '', 'unknown', '18446744073709551616', 0, False):
            for baseline in (False, True):
                with self.subTest(identity=identity, baseline=baseline):
                    data = far_capture()
                    data['far_world']['frames'][0]['content_identity'] = identity
                    with self.assertRaisesRegex(ValueError, 'invalid far-world content identity'):
                        perf.validate_far_world_reporting(data, ladder_baseline=baseline)

    def test_ladder_rejects_builds_without_progress_over_entire_measured_window(self):
        for budget in (True, False):
            with self.subTest(budget=budget):
                data = far_capture()
                rows = data['far_world']['frames']
                if budget:
                    # Captures predating compact tier summaries have only far_budget.
                    rows = [dict(phase='measured', timing_frame=row['frame']) for row in rows]
                    data['far_budget'] = dict(frames=[dict(phase='cold_or_settling')] + rows)
                for i, row in enumerate(rows):
                    row['tiers'] = []
                    for tier in range(1, 6):
                        work = dict(dispatched=0, completed=0, uploaded=0, rejected=0)
                        row['tiers'].append(dict(tier=tier, building=2 if tier <= 3 else 0,
                            settled=i if tier == 3 else 0, covering=0,
                            **(dict(work=work) if budget else work)))
                def work_at(index, tier):
                    sample = rows[index]['tiers'][tier - 1]
                    return sample['work'] if budget else sample
                for tier in (1, 2):
                    with self.assertRaisesRegex(ValueError, f'T{tier}.*building.*no progress.*4 measured'):
                        perf.validate_far_world_reporting(data, ladder_baseline=True)
                    # Checking only the endpoints would miss this completion.
                    work_at(1, tier)['completed'] = 1
                perf.validate_far_world_reporting(data, ladder_baseline=True)
                work_at(1, 1)['completed'] = 0
                rows[2]['tiers'][0]['building'] = 0
                perf.validate_far_world_reporting(data, ladder_baseline=True)
                rows[2]['tiers'][0]['building'] = 2
                for i in range(len(rows)):
                    work_at(i, 1).update(dispatched=2, completed=2, rejected=2)
                with self.assertRaisesRegex(ValueError, 'T1.*no progress'):
                    perf.validate_far_world_reporting(data)
                work_at(2, 1)['uploaded'] = 1
                perf.validate_far_world_reporting(data)

    def test_ladder_positive_and_rejection_controls(self):
        valid = far_capture()
        perf.validate_far_world_reporting(valid, ladder_baseline=True)
        controls = [dict(streaming=dict(generation_pending=1, meshing_pending=0, terrain_uploads_pending=0)),
                    dict(streaming=dict(generation_pending=0, meshing_pending=1, terrain_uploads_pending=0)),
                    dict(streaming=dict(generation_pending=0, meshing_pending=0, terrain_uploads_pending=1)),
                    dict(effective_mode='legacy', refusal='HostAttachFailed'),
                    dict(requested_mode='legacy', effective_mode='legacy'),
                    dict(refusal='ImmutableAuthorityUnavailable'), dict(suppressed=True),
                    dict(suppressed=True, submission_refusal='LiveOwnershipIncomplete'),
                    dict(suppressed=True, submission_refusal='LogicalStoreAdmission'),
                    dict(suppressed=True, submission_refusal='BackendUnavailable'),
                    dict(suppressed=True, submission_refusal='DrawRejected'),
                    dict(suppressed=True, submission_refusal='IsolationSuppressed'),
                    dict(streaming=dict(generation_outstanding=True)),
                    dict(streaming=dict(meshing_outstanding=True)),
                    dict(coverage_settled=False)]
        for index in range(4):
            for mutation in controls:
                with self.subTest(index=index, mutation=mutation):
                    data = copy.deepcopy(valid)
                    row = data['far_world']['frames'][index]
                    if 'streaming' in mutation:
                        row['streaming'].update(mutation['streaming'])
                    else:
                        row.update(mutation)
                    update_far_summary(data)
                    # A diagnostic capture may faithfully report a refused frame.
                    perf.validate_far_world_reporting(data)
                    with self.assertRaisesRegex(ValueError, 'Ladder baseline refused'):
                        perf.validate_far_world_reporting(data, ladder_baseline=True)
                    data['far_world']['frames'][index] = copy.deepcopy(valid['far_world']['frames'][index])
                    update_far_summary(data)
                    perf.validate_far_world_reporting(data, ladder_baseline=True)

    def test_missing_malformed_and_forged_evidence(self):
        controls = [lambda d: d['far_world']['frames'][0].pop('streaming'),
                    lambda d: d['far_world']['frames'][0]['streaming'].update(generation_pending=False),
                    lambda d: d['far_world']['frames'][0]['streaming'].pop('generation_outstanding'),
                    lambda d: d['far_world']['frames'][0]['streaming'].pop('meshing_outstanding'),
                    lambda d: d['far_world']['frames'][0]['streaming'].update(generation_outstanding=1),
                    lambda d: d['far_world']['frames'][0]['streaming'].update(meshing_outstanding=0),
                    lambda d: d['far_world']['frames'][0]['settings'].pop('grass_density_scale'),
                    lambda d: d.pop('far_world'),
                    lambda d: d['far_world']['frames'].pop(),
                    lambda d: d['far_world']['frames'][2].update(frame=99),
                    lambda d: d['far_world']['frames'][0].update(coverage_settled=1),
                    lambda d: d['far_world']['frames'][0].update(suppressed=0),
                    lambda d: d['far_world']['frames'][0].update(effective_mode='Ladder'),
                    lambda d: d['far_world']['frames'][0].update(refusal=[]),
                    lambda d: d['far_world']['frames'][0].update(submission_refusal='DrawRejected'),
                    lambda d: d['far_world']['frames'][0].update(content_identity='18446744073709551616'),
                    lambda d: d['far_world']['frames'][0]['settings'].update(gns_compiled=1),
                    lambda d: d['far_world']['frames'][0]['settings'].update(water_cells_per_side=0),
                    lambda d: d['far_world']['frames'][0]['settings'].update(grass_density_scale=float('nan')),
                    lambda d: d['far_world']['summary']['effective_mode'].update(ladder=3),
                    lambda d: d['far_world']['summary'].update(suppressed_frames=False)]
        for mutation in controls:
            data = far_capture()
            mutation(data)
            with self.subTest(mutation=mutation), self.assertRaises(ValueError):
                perf.validate_far_world_reporting(data, ladder_baseline=True)
        with self.assertRaisesRegex(ValueError, 'requires far-world frame evidence'):
            perf.validate_far_world_reporting({'frames': 4})

    def test_perf_ladder_cli_rejection_and_repair(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'capture.json'
            # Isolated Python needs an explicit trusted local module path.
            bootstrap = ("import runpy,sys; sys.path.insert(0,sys.argv[1]); "
                         "sys.argv=sys.argv[2:]; runpy.run_path(sys.argv[0],run_name='__main__')")
            command = [sys.executable, '-I', '-B', '-c', bootstrap,
                       str(Path(perf.__file__).parent), str(Path(perf.__file__)),
                       'validate', str(path), '--ladder-baseline']
            for accepted in (False, True):
                data = far_capture()
                data['far_world']['frames'][1]['coverage_settled'] = accepted
                update_far_summary(data)
                path.write_text(json.dumps(data), encoding='utf-8')
                result = subprocess.run(command, capture_output=True, text=True, check=False)
                self.assertEqual(result.returncode, 0 if accepted else 1, result.stderr)


def write_build_manifest(path: Path) -> None:
    path.write_text(
        json.dumps(
            {
                "schema": "luminumbra.performance_build.v1",
                "compiler": {
                    "id": "Python",
                    "version": platform.python_version(),
                    "target": platform.machine() or "test",
                },
                "configuration": {
                    "build_type": "test",
                    "effective_flags_sha256": "c" * 64,
                    "asan": "OFF",
                    "coverage": "OFF",
                    "diligent": "OFF",
                    "frame_pointers": "OFF",
                    "tracy": "OFF",
                    "warnings_as_errors": "OFF",
                },
            }
        ),
        encoding="utf-8",
    )


def rebaseline_document(base: dict, candidate: dict, reason: str = "Fixture data changed") -> dict:
    return {
        "schema": perf.REBASELINE_SCHEMA,
        "retired_comparability_key": base["comparability_key"],
        "replacement_comparability_key": candidate["comparability_key"],
        "reason": reason,
    }


class ServerTickTimingTest(unittest.TestCase):
    @staticmethod
    def smoke_pass(body_ms):
        row = dict.fromkeys(perf.TICK_SUBSYSTEMS, 0.0)
        row.update(body_step=body_ms, terrain=2.0, replay_checkpoint=0.5)
        return dict(ok=True, ticks_executed=30, chunks_streamed=4, tick_subsystem_ms=row)

    def test_run_skips_warmup_and_averages_both_fresh_passes(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "run.json"
            manifest = Path(directory) / "build.json"
            evidence = Path(directory) / "smoke.json"
            write_build_manifest(manifest)
            observations = iter((99, 1, 3))

            def run(command, **kwargs):
                value = next(observations)
                perf.write_json(evidence, dict(
                    schema="luminumbra.server_tick.v1", passed=True, deterministic=True,
                    ticks_requested=30, surface_radius=1, collision_radius=1,
                    seed="1337", preset="default", world_hash="same", world_hash_replay="same",
                    runs=[self.smoke_pass(value), self.smoke_pass(value + 2)],
                ))
                return subprocess.CompletedProcess(command, 0)

            with mock.patch.object(perf, "cpu_description", return_value="fixture"), \
                    mock.patch.object(perf.subprocess, "run", side_effect=run):
                status = perf.main([
                    "run", "--workload", "server-smoke", "--layer", "end-to-end",
                    "--build-manifest", str(manifest), "--commit", "a" * 40,
                    "--warmup", "1", "--samples", "2", "--parameter", "ticks=30",
                    "--parameter", "surface_radius=1", "--parameter", "collision_radius=1",
                    "--parameter", "seed=1337", "--parameter", "world_preset=default",
                    "--evidence-contract", "server-smoke", "--evidence", str(evidence),
                    "--output", str(output), "--", sys.executable,
                ])
            self.assertEqual(status, 0)
            document = perf.load_run(output)
            table = document["tick_subsystem_ms"]
            self.assertEqual(table["body_step"], perf.summarize([2, 4], "ms/tick"))
            self.assertEqual(table["replay_checkpoint"]["p50"], 0.5)
            self.assertEqual(table["replication"]["p50"], 0)
            self.assertEqual(set(document["metrics"]), {"wall_time"})

    def test_rejects_partial_and_invalid_rows_but_accepts_historical_pairs(self):
        self.assertIsNone(perf.smoke_tick_timings([{}, {}]))
        for bad in (True, -1, "1", None, float("nan"), float("inf")):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                perf.smoke_tick_timings([self.smoke_pass(0), self.smoke_pass(bad)])
        with self.assertRaises(ValueError):
            perf.smoke_tick_timings([self.smoke_pass(1), {}])
        incomplete = self.smoke_pass(1)
        del incomplete["tick_subsystem_ms"]["terrain"]
        with self.assertRaises(ValueError):
            perf.smoke_tick_timings([incomplete, self.smoke_pass(1)])

    def test_combined_table_uses_all_samples_and_preserves_wall_time_verdict(self):
        with tempfile.TemporaryDirectory() as directory:
            paths = [Path(directory) / f"fragment-{i}.json" for i in range(2)]
            for i, path in enumerate(paths):
                fragment = run_document([11.0] * 10)
                fragment["enforcement"] = "observation"
                fragment["tick_subsystem_ms"] = {
                    name: perf.summarize([value] * 10, "ms/tick")
                    for name, value in self.smoke_pass(2 * i)["tick_subsystem_ms"].items()
                }
                perf.write_json(path, fragment)
            output = Path(directory) / "combined.json"
            self.assertEqual(perf.main([
                "combine", "--runs", *map(str, paths), "--output", str(output)
            ]), 0)
            head = perf.load_run(output)
            table = head["tick_subsystem_ms"]
            self.assertEqual(table["body_step"]["samples"], [0] * 10 + [2] * 10)
            base = run_document([10.0] * 20)
            comparison = perf.compare_runs(base, head, 5)
            self.assertEqual(comparison["verdict"], "regression")
            self.assertNotIn("largest_tick_increase", comparison)
            self.assertEqual(comparison["tick_subsystem_ms"]["body_step"],
                             dict(base_p50=None, candidate_p50=1, delta_ms=None))
            base["tick_subsystem_ms"] = copy.deepcopy(table)
            base["tick_subsystem_ms"]["body_step"] = perf.summarize([0] * 20, "ms/tick")
            paired = perf.compare_runs(base, head, 5)
            self.assertEqual(paired["metrics"], comparison["metrics"])
            self.assertEqual(paired["largest_tick_increase"], "body_step")
            self.assertEqual(paired["tick_subsystem_ms"]["body_step"],
                             dict(base_p50=0, candidate_p50=1, delta_ms=1))
            table["body_step"]["p50"] = 9
            self.assertIn("invalid server tick samples for body_step", perf.validate_run(head))


class PerfContractTest(unittest.TestCase):
    def test_reviewed_calibration_matches_relative_policy(self) -> None:
        calibration_path = Path(__file__).with_name("baselines") / "relative-calibration.json"
        calibration = json.loads(calibration_path.read_text(encoding="utf-8"))

        self.assertEqual(calibration["schema"], "luminumbra.relative_performance_calibration.v1")
        self.assertGreaterEqual(
            calibration["workload"]["paired_observations"], perf.MIN_GATING_SAMPLES
        )
        self.assertEqual(calibration["policy"]["minimum_samples"], perf.MIN_GATING_SAMPLES)
        self.assertEqual(calibration["policy"]["effect_floor_percent"], perf.MIN_EFFECT_PERCENT)
        self.assertEqual(calibration["policy"]["p_value_max"], perf.P_VALUE_MAX)
        self.assertEqual(calibration["observed"]["verdict"], "stable")
        self.assertLess(abs(calibration["observed"]["delta_percent"]), perf.MIN_EFFECT_PERCENT)
        for digest in calibration["raw_evidence_sha256"].values():
            self.assertRegex(digest, r"^[0-9a-f]{64}$")

    def test_summary_records_tail_and_dispersion(self) -> None:
        summary = perf.summarize([1.0, 2.0, 3.0, 4.0, 10.0], "ms")
        self.assertEqual(summary["sample_count"], 5)
        self.assertEqual(summary["p50"], 3.0)
        self.assertGreater(summary["p99"], summary["p95"])
        self.assertEqual(summary["max"], 10.0)
        self.assertEqual(summary["mad"], 1.0)

    def test_clear_slowdown_is_a_regression(self) -> None:
        base = run_document([10.0 + (index % 3) * 0.01 for index in range(20)])
        candidate = run_document([12.0 + (index % 3) * 0.01 for index in range(20)])
        comparison = perf.compare_runs(base, candidate, 5.0)
        self.assertEqual(comparison["status"], "evaluated")
        self.assertEqual(comparison["verdict"], "regression")

    def test_report_only_comparison_preserves_regression_without_failing(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory) / "base.json"
            candidate = Path(directory) / "candidate.json"
            output = Path(directory) / "comparison.json"
            base.write_text(
                json.dumps(run_document([10.0 + index * 0.01 for index in range(20)])),
                encoding="utf-8",
            )
            candidate.write_text(
                json.dumps(run_document([12.0 + index * 0.01 for index in range(20)])),
                encoding="utf-8",
            )
            status = perf.main(
                [
                    "compare",
                    "--base",
                    str(base),
                    "--candidate",
                    str(candidate),
                    "--report-only",
                    "--output",
                    str(output),
                ]
            )
            self.assertEqual(status, 0)
            comparison = json.loads(output.read_text(encoding="utf-8"))
            self.assertEqual(comparison["verdict"], "regression")
            self.assertEqual(comparison["policy"]["enforcement"], "observation")

    def test_exact_small_sample_test_detects_separated_distributions(self) -> None:
        self.assertLess(
            perf.mann_whitney_p([float(value) for value in range(10)],
                                [float(value) for value in range(20, 30)]),
            0.01,
        )

    def test_paired_sign_test_detects_consistent_slowdown(self) -> None:
        base = [10.0 + index * 0.01 for index in range(20)]
        candidate = [value * 1.06 for value in base]
        self.assertLessEqual(perf.paired_sign_p(base, candidate), 0.05)

    def test_mismatched_runs_are_unevaluated(self) -> None:
        base = run_document([10.0] * 10)
        candidate = run_document([10.0] * 10, key="different")
        comparison = perf.compare_runs(base, candidate, 10.0)
        self.assertEqual(comparison["status"], "unevaluated")

    def test_matching_rebaseline_waives_comparability_mismatch(self) -> None:
        base = run_document([10.0] * 20)
        candidate = run_document([10.0] * 20)
        candidate["workload"]["fixture_hash"] = "e" * 40
        candidate["comparability_key"] = perf.stable_hash(
            perf.canonical_identity(candidate)
        )

        comparison = perf.compare_runs(
            base,
            candidate,
            5.0,
            rebaseline=rebaseline_document(base, candidate, "New world fixture data"),
        )

        self.assertEqual(comparison["status"], "evaluated")
        self.assertEqual(comparison["verdict"], "rebaseline")
        self.assertTrue(comparison["rebaseline"]["applied"])
        self.assertEqual(comparison["rebaseline"]["reason"], "New world fixture data")
        self.assertIn("explicitly re-baselined", comparison["reasons"][0])

    def test_nonmatching_rebaseline_does_not_waive_mismatch(self) -> None:
        base = run_document([10.0] * 20)
        candidate = run_document([10.0] * 20)
        candidate["workload"]["fixture_hash"] = "e" * 40
        candidate["comparability_key"] = perf.stable_hash(
            perf.canonical_identity(candidate)
        )
        declaration = rebaseline_document(base, candidate)
        declaration["retired_comparability_key"] = "0" * 64

        comparison = perf.compare_runs(
            base, candidate, 5.0, rebaseline=declaration
        )

        self.assertEqual(comparison["status"], "unevaluated")
        self.assertEqual(comparison["reasons"], ["comparability keys differ"])
        self.assertFalse(comparison["rebaseline"]["applied"])
        self.assertIn("does not match", comparison["rebaseline"]["warning"])

    def test_rebaseline_declaration_cannot_waive_a_regression(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            base_document = run_document(
                [10.0 + (index % 3) * 0.01 for index in range(20)]
            )
            candidate_document = run_document(
                [12.0 + (index % 3) * 0.01 for index in range(20)]
            )
            base = Path(directory) / "base.json"
            candidate = Path(directory) / "candidate.json"
            declaration = Path(directory) / "rebaseline.json"
            base.write_text(json.dumps(base_document), encoding="utf-8")
            candidate.write_text(json.dumps(candidate_document), encoding="utf-8")
            declaration.write_text(
                json.dumps(
                    {
                        "schema": perf.REBASELINE_SCHEMA,
                        "retired_comparability_key": "0" * 64,
                        "replacement_comparability_key": "1" * 64,
                        "reason": "A prior fixture transition",
                    }
                ),
                encoding="utf-8",
            )

            with mock.patch.object(perf, "REBASELINE_PATH", declaration):
                status = perf.main(
                    ["compare", "--base", str(base), "--candidate", str(candidate)]
                )

        self.assertEqual(status, 1)

    def test_malformed_rebaseline_declaration_is_an_error(self) -> None:
        with self.assertRaisesRegex(ValueError, "re-baseline declaration fields"):
            perf.validate_rebaseline(
                {
                    "schema": perf.REBASELINE_SCHEMA,
                    "retired_comparability_key": "0" * 64,
                    "reason": "Missing replacement key",
                }
            )

    def test_missing_candidate_metric_is_unevaluated(self) -> None:
        base = run_document([10.0] * 10)
        candidate = run_document([10.0] * 10)
        candidate["metrics"] = {}
        self.assertEqual(perf.compare_runs(base, candidate, 10.0)["status"], "unevaluated")

    def test_underpowered_comparison_is_unevaluated(self) -> None:
        base = run_document([10.0])
        candidate = run_document([20.0])
        comparison = perf.compare_runs(base, candidate, 5.0)
        self.assertEqual(comparison["status"], "evaluated")
        self.assertEqual(comparison["verdict"], "warning")

    def test_equivalent_observation_fragments_combine_into_gating_run(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            paths = [Path(directory) / f"fragment-{index}.json" for index in range(2)]
            for index, path in enumerate(paths):
                document = run_document([10.0 + index] * 10)
                document["enforcement"] = "observation"
                document["comparability_key"] = perf.stable_hash(
                    perf.canonical_identity(document)
                )
                path.write_text(json.dumps(document), encoding="utf-8")
            output = Path(directory) / "combined.json"
            status = perf.main(
                [
                    "combine",
                    "--runs",
                    *(str(path) for path in paths),
                    "--output",
                    str(output),
                ]
            )
            self.assertEqual(status, 0)
            combined = json.loads(output.read_text(encoding="utf-8"))
            self.assertEqual(combined["enforcement"], "gating")
            self.assertEqual(combined["metrics"]["wall_time"]["sample_count"], 20)
            self.assertEqual(perf.validate_run(combined), [])

    def test_mismatched_fragments_are_unevaluated(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            paths = [Path(directory) / f"fragment-{index}.json" for index in range(2)]
            for index, path in enumerate(paths):
                document = run_document([10.0] * 5)
                document["enforcement"] = "observation"
                document["workload"]["parameters"]["size"] = 10 + index
                document["comparability_key"] = perf.stable_hash(
                    perf.canonical_identity(document)
                )
                path.write_text(json.dumps(document), encoding="utf-8")
            status = perf.main(
                [
                    "combine",
                    "--runs",
                    *(str(path) for path in paths),
                    "--output",
                    str(Path(directory) / "combined.json"),
                ]
            )
            self.assertEqual(status, perf.UNEVALUATED)

    def test_underpowered_fragments_are_unevaluated(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            fragment = Path(directory) / "fragment.json"
            document = run_document([10.0] * 5)
            document["enforcement"] = "observation"
            document["comparability_key"] = perf.stable_hash(
                perf.canonical_identity(document)
            )
            fragment.write_text(json.dumps(document), encoding="utf-8")
            status = perf.main(
                [
                    "combine",
                    "--runs",
                    str(fragment),
                    "--output",
                    str(Path(directory) / "combined.json"),
                ]
            )
            self.assertEqual(status, perf.UNEVALUATED)

    def test_non_finite_limit_is_unevaluated(self) -> None:
        base = run_document([10.0] * 10)
        candidate = run_document([20.0] * 10)
        self.assertEqual(perf.compare_runs(base, candidate, float("nan"))["status"], "unevaluated")

    def test_higher_is_better_metric_uses_the_correct_direction(self) -> None:
        base = run_document([100.0 + index * 0.01 for index in range(20)])
        candidate = run_document([80.0 + index * 0.01 for index in range(20)])
        for document in (base, candidate):
            samples = document["metrics"]["wall_time"]["samples"]
            document["metrics"]["wall_time"] = perf.summarize(samples, "items/s", "higher")
            document["metric_schema"]["wall_time"] = {
                "unit": "items/s",
                "direction": "higher",
            }
            document["comparability_key"] = perf.stable_hash(
                perf.canonical_identity(document)
            )
        comparison = perf.compare_runs(base, candidate, 10.0)
        self.assertEqual(comparison["verdict"], "regression")

    def test_binary_hash_is_evidence_not_a_comparability_input(self) -> None:
        base = run_document([10.0] * 10)
        candidate = run_document([10.0] * 10)
        base["build"]["binary_sha256"] = "base"
        candidate["build"]["binary_sha256"] = "candidate"
        self.assertEqual(perf.compare_runs(base, candidate, 10.0)["status"], "evaluated")

    def test_validation_rejects_inconsistent_summary(self) -> None:
        document = run_document([1.0, 2.0, 3.0])
        broken = copy.deepcopy(document)
        broken["metrics"]["wall_time"]["p50"] = 99.0
        self.assertTrue(perf.validate_run(broken))

    def test_validation_rejects_tampered_comparability_key(self) -> None:
        document = run_document([1.0, 2.0, 3.0])
        document["comparability_key"] = "0" * 64
        self.assertIn(
            "comparability_key does not match the result identity",
            perf.validate_run(document),
        )

    def test_validation_rejects_evaluated_result_without_metrics(self) -> None:
        document = run_document([1.0, 2.0, 3.0])
        document["metrics"] = {}
        self.assertIn("evaluated result has no metrics", perf.validate_run(document))

    def test_validation_rejects_gpu_result_without_hardware_identity(self) -> None:
        document = run_document([1.0, 2.0, 3.0])
        document["workload"]["layer"] = "rendering-gpu"
        document["platform"]["gpu"] = "unknown"
        document["platform"]["driver"] = "unknown"
        self.assertIn(
            "evaluated GPU result has no GPU or driver identity",
            perf.validate_run(document),
        )

    def test_runner_writes_an_evaluated_document(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "run.json"
            manifest = Path(directory) / "build.json"
            write_build_manifest(manifest)
            completed = subprocess.run(
                [
                    sys.executable,
                    str(Path(perf.__file__)),
                    "run",
                    "--workload",
                    "python-noop",
                    "--layer",
                    "tooling",
                    "--build-manifest",
                    str(manifest),
                    "--commit",
                    "a" * 40,
                    "--warmup",
                    "0",
                    "--samples",
                    "3",
                    "--output",
                    str(output),
                    "--",
                    sys.executable,
                    "-c",
                    "pass",
                ],
                check=False,
            )
            self.assertEqual(completed.returncode, 0)
            document = json.loads(output.read_text(encoding="utf-8"))
            self.assertEqual(document["status"], "evaluated")
            self.assertEqual(document["metrics"]["wall_time"]["sample_count"], 3)
            self.assertNotIn("hostname", json.dumps(document).lower())
            self.assertEqual(perf.validate_run(document), [])

    def test_evidence_metric_is_sampled_from_the_artifact(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "run.json"
            manifest = Path(directory) / "build.json"
            evidence = Path(directory) / "evidence.json"
            write_build_manifest(manifest)
            script = (
                "import json,sys;"
                "json.dump({'water_phase_ms':{'total':{'p95':3.5}}},"
                f"open({str(evidence)!r},'w',encoding='utf-8'))"
            )
            status = perf.main(
                [
                    "run",
                    "--workload",
                    "water-fixture",
                    "--layer",
                    "simulation",
                    "--build-manifest",
                    str(manifest),
                    "--commit",
                    "a" * 40,
                    "--warmup",
                    "0",
                    "--samples",
                    "2",
                    "--evidence",
                    str(evidence),
                    "--evidence-metric",
                    "water_phase_p95_ms",
                    "--output",
                    str(output),
                    "--",
                    sys.executable,
                    "-c",
                    script,
                ]
            )
            self.assertEqual(status, 0)
            document = json.loads(output.read_text(encoding="utf-8"))
            self.assertEqual(document["status"], "evaluated")
            metric = document["metrics"]["water_phase_p95_ms"]
            self.assertEqual(metric["sample_count"], 2)
            self.assertEqual(metric["p50"], 3.5)
            self.assertEqual(
                document["metric_schema"]["water_phase_p95_ms"],
                {"unit": "ms", "direction": "lower"},
            )
            self.assertEqual(perf.validate_run(document), [])

    def test_missing_evidence_metric_fails_the_run(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "run.json"
            manifest = Path(directory) / "build.json"
            evidence = Path(directory) / "evidence.json"
            write_build_manifest(manifest)
            script = f"import json;json.dump({{}},open({str(evidence)!r},'w',encoding='utf-8'))"
            status = perf.main(
                [
                    "run",
                    "--workload",
                    "water-fixture",
                    "--layer",
                    "simulation",
                    "--build-manifest",
                    str(manifest),
                    "--commit",
                    "a" * 40,
                    "--warmup",
                    "0",
                    "--samples",
                    "1",
                    "--evidence",
                    str(evidence),
                    "--evidence-metric",
                    "water_phase_p95_ms",
                    "--output",
                    str(output),
                    "--",
                    sys.executable,
                    "-c",
                    script,
                ]
            )
            self.assertEqual(status, 1)
            document = json.loads(output.read_text(encoding="utf-8"))
            self.assertEqual(document["status"], "failed")

    def test_gpu_run_without_identity_is_unevaluated(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "run.json"
            manifest = Path(directory) / "build.json"
            write_build_manifest(manifest)
            status = perf.main(
                [
                    "run",
                    "--workload",
                    "gpu-fixture",
                    "--layer",
                    "rendering-gpu",
                    "--build-manifest",
                    str(manifest),
                    "--commit",
                    "a" * 40,
                    "--samples",
                    "1",
                    "--output",
                    str(output),
                    "--",
                    sys.executable,
                    "-c",
                    "pass",
                ]
            )
            self.assertEqual(status, perf.UNEVALUATED)
            self.assertEqual(json.loads(output.read_text(encoding="utf-8"))["status"], "unevaluated")


if __name__ == "__main__":
    unittest.main()
