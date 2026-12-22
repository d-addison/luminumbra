#!/usr/bin/env python3
"""Cold, warm and corrupt shader cache identity validator regressions."""
import contextlib
import hashlib
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import threading
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_shader_cache_identity as checker

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/ci"))
from hang_guard import HANG_GUARD_SECONDS

COUNTER_KEYS = ('hits', 'misses', 'rejects', 'stores', 'skip_zero_length', 'skip_too_large',
                'skip_short_write', 'skip_unlisted_format', 'skip_write_failed', 'skip_exception')
DONE = '[shader-cache] run complete exit_code=0'
ENTRY_A = 'a' * 64 + '.lpb'
ENTRY_B = 'b' * 64 + '.lpb'
CORRUPTED = hashlib.sha256(b'corrupted').hexdigest()
REBUILT = hashlib.sha256(b'rebuilt').hexdigest()
SCRIPT = 'luminumbra.traversal.v2\nworkload edit\nexpected_ticks 1800\n'
SCRIPT_SHA256 = hashlib.sha256(SCRIPT.encode('utf-8')).hexdigest()
ADAPTER = dict(vendor='Test Vendor', renderer='Test Renderer', version='4.6 test')


def cache_bytes(name=ENTRY_A, payload=b'rebuilt'):
    return (b'LPBC' + (1).to_bytes(4, 'little') + bytes.fromhex(name[:64])
            + (7).to_bytes(4, 'little') + len(payload).to_bytes(8, 'little')
            + hashlib.sha256(payload).digest() + payload)


def entry(name=ENTRY_A, after=REBUILT, valid=True):
    if after == REBUILT and valid:
        after = hashlib.sha256(cache_bytes(name)).hexdigest()
    return dict(name=name, sha256_corrupted=CORRUPTED, sha256_after_run=after,
                valid_after_run=valid)


def benchmark(schema=checker.BENCHMARK_SCHEMA, kind='edit', script=SCRIPT, expected=1800,
              actual=1800, adapter=ADAPTER):
    """The client's own benchmark record, reduced to the fields the checker reads."""
    record = dict(schema=schema, adapter=adapter,
                  workload=dict(kind=kind, script=script, expected_ticks=expected,
                                actual_ticks=actual))
    if script is None:
        del record['workload']['script']
    return record


def summary(state='enabled', reason='none', formats=2, **counters):
    values = dict.fromkeys(COUNTER_KEYS, 0)
    values.update(counters)
    return (f'[shader-cache] summary state={state} reason={reason} formats={formats} '
            + ' '.join(f'{key}={values[key]}' for key in COUNTER_KEYS))


def log(text, done=True):
    return f'[10:00:00] LUMINUMBRA: Starting client\n{text}\n' + (DONE + '\n' if done else '')


def ppm(width=8, height=4, tweak=None):
    pixels = bytearray()
    for index in range(width * height):
        pixels += bytes(((index * 7) % 256, (index * 13) % 256, (index * 29) % 256))
    if tweak is not None:
        tweak(pixels)
    return f'P6\n{width} {height}\n255\n'.encode('ascii') + bytes(pixels)


def bump(offset, amount):
    def apply(pixels):
        pixels[offset] = (pixels[offset] + amount) % 256
    return apply


COLD = summary(misses=5, stores=5)
WARM = summary(hits=5)
CORRUPT = summary(hits=4, rejects=1, stores=1)
DISABLED = summary(state='disabled', reason='format_count_out_of_range', formats=0)


class IdentityTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._temp = tempfile.TemporaryDirectory()
        cls._base = Path(cls._temp.name)

    @classmethod
    def tearDownClass(cls):
        cls._temp.cleanup()

    def setUp(self):
        self.root = self._base / self._testMethodName
        self.root.mkdir(parents=True, exist_ok=True)

    def build(self, cold=COLD, warm=WARM, corrupt=CORRUPT, images=None, entries=None,
              exit_codes=None, commands=None, done=None, benchmarks=None, workload=None):
        images = images or {}
        benchmarks = benchmarks or {}
        exit_codes = exit_codes or {}
        commands = commands or {}
        done = done or {}
        if entries is None:
            entries = [entry()]
        cache = self.root / 'cache'
        cache.mkdir(exist_ok=True)
        for item in entries:
            if item.get('sha256_after_run') is not None and len(item['name']) == 68:
                (cache / item['name']).write_bytes(cache_bytes(item['name']))
        runs = {}
        for name, text in (('cold', cold), ('warm', warm), ('corrupt', corrupt)):
            (self.root / name).mkdir(exist_ok=True)
            (self.root / name / 'client.log').write_text(
                log(text, done.get(name, True)), encoding='utf-8')
            (self.root / name / 'capture.ppm').write_bytes(images.get(name, ppm()))
            (self.root / name / 'benchmark.json').write_text(
                json.dumps(benchmarks.get(name, benchmark())), encoding='utf-8')
            runs[name] = dict(exit_code=exit_codes.get(name, 0), timed_out=False,
                              command_sha256=commands.get(name, hashlib.sha256(b'cmd').hexdigest()))
        manifest = dict(schema=checker.CAPTURE_SCHEMA,
                        workload=workload or dict(benchmark_schema=checker.BENCHMARK_SCHEMA,
                                                  kind='edit', traversal_sha256=SCRIPT_SHA256,
                                                  expected_ticks=1800, warmup_frames=400),
                        runs=runs, corruption=dict(mode='flip', entries=entries))
        (self.root / 'identity.json').write_text(json.dumps(manifest), encoding='utf-8')

    def cli(self, *args):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = checker.main([str(self.root), '--json', *args])
        return code, (json.loads(out.getvalue()) if out.getvalue() else err.getvalue())

    def test_correct_set_is_quiet(self):
        self.build()
        code, report = self.cli()
        self.assertEqual(code, 0, report)
        self.assertEqual(report['verdict'], 'pass')
        self.assertEqual(report['pixel_identity']['verdict'], 'pass')
        self.assertEqual(report['cache']['verdict'], 'pass')
        self.assertEqual(report['cache']['corrupted_entries'], 1)

    def test_human_output_names_each_claim(self):
        self.build()
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = checker.main([str(self.root)])
        self.assertEqual(code, 0)
        self.assertIn('pixel identity: pass', out.getvalue())
        self.assertIn('cache corrupt: pass', out.getvalue())

    def test_corrupt_run_pixel_mismatch_is_red(self):
        self.build(images=dict(corrupt=ppm(tweak=bump(10, 1))))
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertEqual(report['pixel_identity']['verdict'], 'fail')
        self.assertIn('corrupt capture differs', report['pixel_identity']['reason'])
        self.assertEqual(report['cache']['verdict'], 'pass')

    def test_warm_run_pixel_mismatch_is_red(self):
        self.build(images=dict(warm=ppm(tweak=bump(0, 200))))
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertIn('warm capture differs', report['pixel_identity']['reason'])
        self.assertEqual(report['pixel_identity']['comparisons']['warm']['max_channel_delta'], 200)

    def test_corrupt_run_without_refusal_is_red(self):
        # The damaged program was reused: nothing was refused, so nothing was rebuilt.
        self.build(corrupt=summary(hits=5))
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertEqual(report['cache']['runs']['corrupt']['verdict'], 'fail')
        self.assertIn('was not refused', report['cache']['runs']['corrupt']['reason'])

    def test_refusal_without_rebuild_store_is_red(self):
        self.build(corrupt=summary(hits=4, rejects=1))
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertIn('not rebuilt', report['cache']['runs']['corrupt']['reason'])

    def test_damaged_entry_left_unchanged_on_disk_is_red(self):
        self.build(entries=[entry(after=CORRUPTED, valid=False)])
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertIn('left on disk unchanged', report['cache']['runs']['corrupt']['reason'])

    def test_deleted_damaged_entry_is_red(self):
        # A deleted file was never rebuilt, even when the store counter is satisfied.
        self.build(entries=[entry(after=None, valid=False)])
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertIn('removed and not rebuilt', report['cache']['runs']['corrupt']['reason'])

    def test_missing_rebuild_hash_is_invalid_even_when_cache_file_exists(self):
        for cache_present in (True, False):
            with self.subTest(cache_present=cache_present):
                self.build()
                path = self.root / checker.MANIFEST_NAME
                manifest = json.loads(path.read_text(encoding='utf-8'))
                del manifest['corruption']['entries'][0]['sha256_after_run']
                path.write_text(json.dumps(manifest), encoding='utf-8')
                cache = self.root / 'cache' / ENTRY_A
                self.assertTrue(cache.is_file())
                if not cache_present:
                    cache.unlink()
                code, message = self.cli()
                self.assertEqual(code, 2)
                self.assertIn('manifest corruption entry is malformed', message)

    def test_one_store_cannot_cover_several_damaged_entries(self):
        # Both entries are on disk and valid, but only one rebuild store was counted.
        self.build(corrupt=summary(hits=3, rejects=2, stores=1),
                   entries=[entry(ENTRY_A), entry(ENTRY_B)])
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertIn('1 rebuild stores for 2 damaged entries',
                      report['cache']['runs']['corrupt']['reason'])

    def test_replacement_by_an_invalid_entry_is_red(self):
        self.build(entries=[entry(after=REBUILT, valid=False)])
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertIn('replaced by an invalid entry',
                      report['cache']['runs']['corrupt']['reason'])

    def test_every_damaged_entry_must_be_replaced(self):
        self.build(corrupt=summary(hits=3, rejects=2, stores=2),
                   entries=[entry(ENTRY_A), entry(ENTRY_B, after=None, valid=False)])
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertIn('1 damaged entries were removed',
                      report['cache']['runs']['corrupt']['reason'])
        self.build(corrupt=summary(hits=3, rejects=2, stores=2),
                   entries=[entry(ENTRY_A), entry(ENTRY_B)])
        self.assertEqual(self.cli()[0], 0)

    def test_warm_log_with_marker_but_no_summary_is_unevaluated(self):
        # Completed run, no summary line: missing evidence, not an exception.
        self.build()
        (self.root / 'warm' / 'client.log').write_text(log('no summary here'), encoding='utf-8')
        code, report = self.cli()
        self.assertEqual(code, 3)
        self.assertEqual(report['cache']['runs']['warm']['verdict'], 'unevaluated')
        self.assertIn('summary line missing', report['cache']['runs']['warm']['reason'])

    def test_fewer_refusals_than_damaged_entries_is_red(self):
        entries = [entry(name) for name in (ENTRY_A, ENTRY_B)]
        self.build(entries=entries)
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertIn('1 refusals for 2 damaged entries',
                      report['cache']['runs']['corrupt']['reason'])

    def test_enabled_cache_with_no_damaged_entry_is_red(self):
        self.build(entries=[])
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertIn('damaged no cache entry', report['cache']['runs']['corrupt']['reason'])

    def test_warm_run_that_missed_the_cache_is_red(self):
        self.build(warm=summary(misses=5, stores=5))
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertEqual(report['cache']['runs']['warm']['verdict'], 'fail')
        self.assertIn('missed the cache', report['cache']['runs']['warm']['reason'])

    def test_warm_run_with_rejects_is_red(self):
        self.build(warm=summary(hits=4, rejects=1))
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertIn('rejected', report['cache']['runs']['warm']['reason'])

    def test_cold_run_over_a_populated_cache_is_red(self):
        self.build(cold=summary(hits=2, stores=3))
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertIn('not a cold run', report['cache']['runs']['cold']['reason'])

    def test_missing_completion_marker_is_unevaluated(self):
        self.build(done=dict(warm=False))
        code, report = self.cli()
        self.assertEqual(code, 3)
        self.assertEqual(report['cache']['runs']['warm']['verdict'], 'unevaluated')

    def test_disabled_cache_never_passes_but_still_checks_pixels(self):
        self.build(cold=DISABLED, warm=DISABLED, corrupt=DISABLED, entries=[])
        code, report = self.cli()
        self.assertEqual(code, 3)
        self.assertEqual(report['verdict'], 'unevaluated')
        self.assertEqual(report['pixel_identity']['verdict'], 'pass')
        self.assertEqual(report['cache']['verdict'], 'unevaluated')
        for name in checker.RUNS:
            self.assertIn('format_count_out_of_range', report['cache']['runs'][name]['reason'])

    def test_disabled_cache_with_pixel_mismatch_is_red(self):
        self.build(cold=DISABLED, warm=DISABLED, corrupt=DISABLED, entries=[],
                   images=dict(warm=ppm(tweak=bump(3, 1))))
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertEqual(report['cache']['verdict'], 'unevaluated')
        self.assertEqual(report['pixel_identity']['verdict'], 'fail')

    def test_tolerance_is_off_by_default_and_documented_when_used(self):
        self.build(images=dict(warm=ppm(tweak=bump(5, 2))))
        self.assertEqual(self.cli()[0], 1)
        code, report = self.cli('--max-channel-delta', '2', '--max-differing-fraction', '0.0')
        self.assertEqual(code, 0, report)
        self.assertEqual(report['pixel_identity']['tolerance'],
                         dict(max_channel_delta=2, max_differing_fraction=0.0))
        self.assertEqual(report['pixel_identity']['comparisons']['warm']['max_channel_delta'], 2)
        # A larger delta, or more differing pixels than allowed, is still red.
        self.build(images=dict(warm=ppm(tweak=bump(5, 3))))
        self.assertEqual(self.cli('--max-channel-delta', '2')[0], 1)
        self.build(images=dict(warm=ppm(tweak=bump(5, 3))))
        code, _ = self.cli('--max-channel-delta', '2', '--max-differing-fraction', '0.04')
        self.assertEqual(code, 0)

    def test_uniform_reference_capture_is_unevaluated(self):
        blank = b'P6\n4 4\n255\n' + bytes(48)
        self.build(images=dict(cold=blank, warm=blank, corrupt=blank))
        code, report = self.cli()
        self.assertEqual(code, 3)
        self.assertEqual(report['pixel_identity']['verdict'], 'unevaluated')
        self.assertIn('uniform', report['pixel_identity']['reason'])

    def test_capture_size_change_is_red(self):
        self.build(images=dict(corrupt=ppm(width=4, height=8)))
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertIn('size differs', report['pixel_identity']['reason'])

    def test_client_failure_or_different_capture_command_is_red(self):
        self.build(exit_codes=dict(warm=2))
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertIn('warm client run did not exit cleanly', report['pixel_identity']['reason'])
        self.build(commands=dict(corrupt=hashlib.sha256(b'other').hexdigest()))
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertIn('different capture commands', report['pixel_identity']['reason'])

    def test_invalid_inputs_exit_two(self):
        self.build()
        (self.root / 'warm' / 'capture.ppm').write_bytes(b'P5\n1 1\n255\n\x00')
        self.assertEqual(self.cli()[0], 2)
        self.build()
        (self.root / 'warm' / 'capture.ppm').write_bytes(ppm()[:-1])
        self.assertEqual(self.cli()[0], 2)
        self.build()
        (self.root / 'warm' / 'capture.ppm').unlink()
        self.assertEqual(self.cli()[0], 2)
        self.build()
        (self.root / 'cold' / 'client.log').write_bytes(b'\x80\x81 not utf8\n')
        self.assertEqual(self.cli()[0], 2)
        self.build()
        (self.root / 'identity.json').write_text('{"schema": "other"}', encoding='utf-8')
        self.assertEqual(self.cli()[0], 2)
        (self.root / 'identity.json').write_text('not json', encoding='utf-8')
        self.assertEqual(self.cli()[0], 2)
        self.assertEqual(self.cli('--max-channel-delta', '300')[0], 2)

    def test_manifest_must_describe_every_run_and_valid_entries(self):
        self.build()
        manifest = json.loads((self.root / 'identity.json').read_text(encoding='utf-8'))
        del manifest['runs']['warm']
        (self.root / 'identity.json').write_text(json.dumps(manifest), encoding='utf-8')
        self.assertEqual(self.cli()[0], 2)
        self.build(entries=[entry('../escape.lpb', after=None, valid=False)])
        self.assertEqual(self.cli()[0], 2)
        broken = entry()
        del broken['valid_after_run']
        self.build(entries=[broken])
        self.assertEqual(self.cli()[0], 2)

    def test_unpinned_v2_benchmark_record_is_refused(self):
        # Without the scripted workload, presentation time follows wall time, so cold and
        # warm runs differ in their foliage sway. Such a capture can never pass identity.
        v2 = benchmark(schema='luminumbra.render_benchmark.v2')
        del v2['workload']
        for run in checker.RUNS:
            with self.subTest(run=run):
                self.build(benchmarks={run: v2})
                code, report = self.cli()
                self.assertEqual(code, 1)
                self.assertEqual(report['pixel_identity']['verdict'], 'fail')
                self.assertIn(f'{run} run: schema is', report['pixel_identity']['reason'])
                self.assertIn('not pinned to fixed ticks', report['pixel_identity']['reason'])

    def test_v3_fixed_view_capture_is_refused(self):
        fixed = benchmark(schema='luminumbra.render_benchmark.v3', kind='fixed_view', script=None)
        self.build(benchmarks=dict(cold=fixed, warm=fixed, corrupt=fixed))
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertIn('cold run: schema is', report['pixel_identity']['reason'])
        self.assertIn('workload script is missing', report['pixel_identity']['reason'])

    def test_manifest_that_claims_an_unpinned_schema_is_refused(self):
        self.build(workload=dict(benchmark_schema='luminumbra.render_benchmark.v2',
                                 kind='edit', traversal_sha256=SCRIPT_SHA256,
                                 expected_ticks=1800, warmup_frames=400))
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertIn('manifest workload schema is luminumbra.render_benchmark.v2',
                      report['pixel_identity']['reason'])

    def test_manifest_without_a_workload_record_is_invalid(self):
        self.build()
        manifest = json.loads((self.root / 'identity.json').read_text(encoding='utf-8'))
        del manifest['workload']
        (self.root / 'identity.json').write_text(json.dumps(manifest), encoding='utf-8')
        self.assertEqual(self.cli()[0], 2)
        # An older manifest (schema v1, no pin) is refused outright.
        manifest['schema'] = 'luminumbra.shader_cache_identity_capture.v1'
        (self.root / 'identity.json').write_text(json.dumps(manifest), encoding='utf-8')
        self.assertEqual(self.cli()[0], 2)

    def test_a_run_of_a_different_script_or_an_unfinished_script_is_red(self):
        self.build(benchmarks=dict(warm=benchmark(script=SCRIPT + 'extra\n')))
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertIn('warm run: workload script is missing or is not the recorded script',
                      report['pixel_identity']['reason'])
        self.build(benchmarks=dict(corrupt=benchmark(actual=900)))
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertIn('corrupt run: script ticks incomplete',
                      report['pixel_identity']['reason'])
        self.build(benchmarks=dict(cold=benchmark(kind='cave')))
        self.assertEqual(self.cli()[0], 1)

    def test_missing_or_invalid_benchmark_record_exits_two(self):
        self.build()
        (self.root / 'warm' / 'benchmark.json').unlink()
        self.assertEqual(self.cli()[0], 2)
        self.build()
        (self.root / 'warm' / 'benchmark.json').write_text('not json', encoding='utf-8')
        self.assertEqual(self.cli()[0], 2)
        self.build()
        (self.root / 'warm' / 'benchmark.json').write_text('[]', encoding='utf-8')
        self.assertEqual(self.cli()[0], 2)

    def test_adapter_is_reported_and_must_match_across_runs(self):
        self.build()
        code, report = self.cli()
        self.assertEqual(code, 0, report)
        self.assertEqual(report['pixel_identity']['workload']['adapter'], ADAPTER)
        self.assertFalse(report['pixel_identity']['workload']['qualified'])
        self.build(benchmarks=dict(warm=benchmark(adapter=dict(ADAPTER, renderer='llvmpipe'))))
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertIn('runs used different adapters', report['pixel_identity']['reason'])

    def test_qualified_renderer_must_match_exactly(self):
        self.build()
        code, report = self.cli('--qualified-renderer', 'Test Renderer')
        self.assertEqual(code, 0, report)
        self.assertTrue(report['pixel_identity']['workload']['qualified'])
        code, report = self.cli('--qualified-renderer', 'NVIDIA GeForce RTX 5070 Ti')
        self.assertEqual(code, 1)
        self.assertIn('is not the qualified renderer', report['pixel_identity']['reason'])

    def test_every_adapter_requires_nonempty_string_identity_fields(self):
        self.build()
        valid_benchmark = json.dumps(benchmark())
        bad_adapters = [None, [], 'unknown', {}, True]
        for field in ADAPTER:
            for value in (None, '', ' \t\r\n', 7, [], {}):
                bad_adapters.append(dict(ADAPTER, **{field: value}))
            bad_adapters.append({key: value for key, value in ADAPTER.items() if key != field})
        # Check every run selection (all runs + each single run) on a representative
        # invalid adapter, and check every invalid adapter across rotating runs.
        cases = [(bad_adapters[0], selected)
                 for selected in (checker.RUNS, ('cold',), ('warm',), ('corrupt',))]
        for idx, adapter in enumerate(bad_adapters[1:], start=1):
            cases.append((adapter, (checker.RUNS[idx % len(checker.RUNS)],)))
        current = {name: valid_benchmark for name in checker.RUNS}
        for adapter, selected in cases:
            bad_benchmark = json.dumps(benchmark(adapter=adapter))
            with self.subTest(adapter=adapter, runs=selected):
                for name in checker.RUNS:
                    desired = bad_benchmark if name in selected else valid_benchmark
                    if current[name] != desired:
                        (self.root / name / 'benchmark.json').write_text(desired, encoding='utf-8')
                        current[name] = desired
                code, report = self.cli('--qualified-renderer', 'Test Renderer')
                self.assertEqual(code, 1, report)
                self.assertIn('adapter', report['pixel_identity']['reason'])
                self.assertFalse(report['pixel_identity']['workload']['qualified'])
        missing = benchmark()
        del missing['adapter']
        missing_benchmark = json.dumps(missing)
        for name in checker.RUNS:
            (self.root / name / 'benchmark.json').write_text(missing_benchmark, encoding='utf-8')
        self.assertEqual(self.cli()[0], 1)

    def test_non_native_exact_matches_never_qualify_as_native(self):
        self.build()
        for renderer in ('Mesa LLVMPIPE', 'softpipe', 'Google SwiftShader',
                         'Microsoft Basic Render Driver', 'Vulkan lavapipe',
                         'D3D12 (NVIDIA GeForce RTX 5070 Ti)', 'GDI Generic', 'gDi GeNeRiC'):
            with self.subTest(renderer=renderer):
                payload = json.dumps(benchmark(adapter=dict(ADAPTER, renderer=renderer)))
                for name in checker.RUNS:
                    (self.root / name / 'benchmark.json').write_text(payload, encoding='utf-8')
                code, report = self.cli('--qualified-renderer', renderer)
                self.assertEqual(code, 0, report)
                self.assertFalse(report['pixel_identity']['workload']['qualified'])
                self.assertTrue(report['pixel_identity']['workload']['renderer_matches'])
                self.assertEqual(self.cli('--qualified-renderer', renderer.lower() + 'x')[0], 1)

    def test_recorded_rebuild_is_verified_from_disk(self):
        for replacement in (None, b'', b'partial', cache_bytes(payload=b'other'),
                            cache_bytes()[:-1] + b'X'):
            with self.subTest(replacement=replacement):
                self.build()
                path = self.root / 'cache' / ENTRY_A
                if replacement is None:
                    path.unlink()
                else:
                    path.write_bytes(replacement)
                code, report = self.cli()
                self.assertEqual(code, 1, report)
                self.assertEqual(report['cache']['runs']['corrupt']['verdict'], 'fail')

    def test_self_consistent_manifest_cannot_make_invalid_disk_bytes_valid(self):
        self.build()
        path = self.root / 'cache' / ENTRY_A
        path.write_bytes(b'partial')
        manifest_path = self.root / 'identity.json'
        manifest = json.loads(manifest_path.read_text(encoding='utf-8'))
        manifest['corruption']['entries'][0]['sha256_after_run'] = hashlib.sha256(b'partial').hexdigest()
        manifest_path.write_text(json.dumps(manifest), encoding='utf-8')
        self.assertEqual(self.cli()[0], 1)

    def test_unreadable_cache_entry_fails_closed(self):
        self.build()
        real_open = os.open

        def denied(path, *args, **kwargs):
            if Path(path).name == ENTRY_A:
                raise PermissionError('denied')
            return real_open(path, *args, **kwargs)

        with mock.patch.object(os, 'open', side_effect=denied):
            self.assertEqual(self.cli()[0], 1)

    def test_nonregular_and_oversized_disk_entries_fail_closed(self):
        self.assertEqual(checker.MAX_ENTRY_BYTES, 84 + 32 * 1024 * 1024)
        self.build()
        path = self.root / 'cache' / ENTRY_A
        path.unlink()
        path.mkdir()
        self.assertEqual(self.cli()[0], 1)
        path.rmdir()
        small_limit = 256
        path.write_bytes(b'\x00' * (small_limit + 1))
        with mock.patch.object(checker, 'MAX_ENTRY_BYTES', small_limit):
            self.assertEqual(self.cli()[0], 1)

    def test_disk_entries_are_checked_even_when_counters_are_incomplete(self):
        self.build(done=dict(corrupt=False))
        (self.root / 'cache' / ENTRY_A).unlink()
        self.assertEqual(self.cli()[0], 1)

    def test_partial_reads_and_io_errors_close_the_stream_and_refuse(self):
        self.build()
        path = self.root / 'cache' / ENTRY_A
        for broken in (False, True):
            source = path.open('rb')

            class PartialStream:
                def __enter__(self):
                    return self

                def __exit__(self, *args):
                    source.close()

                def fileno(self):
                    return source.fileno()

                def read(self, limit):
                    if broken:
                        raise OSError('read failed')
                    return source.read(1)

            with mock.patch.object(checker.evidence, 'open_input', return_value=PartialStream()):
                with self.assertRaises(checker.InputError):
                    checker.read_regular(path, 1024)
            self.assertTrue(source.closed)

    def test_crlf_header_is_accepted_and_ambiguous_separators_are_not(self):
        lf = ppm()
        crlf = lf.replace(b'P6\n8 4\n255\n', b'P6\r\n8 4\r\n255\r\n')
        self.assertEqual(checker.parse_ppm(crlf, 'a')[2], checker.parse_ppm(lf, 'a')[2])
        self.build(images=dict(warm=crlf))
        code, report = self.cli()
        self.assertEqual(code, 0, report)
        # The single separator reading wins when the length fits it: a payload that begins
        # with the bytes CR LF after a one-byte separator is pixel data, not a separator.
        payload = b'\r\n' + bytes(range(4))
        header = b'P6\n2 1\n255\n'
        self.assertEqual(checker.parse_ppm(header + payload, 'a')[2], payload)
        # With CR LF and six pixel bytes the one-byte reading fits one byte too many, so
        # CR LF is the separator; with five the one-byte reading fits and wins.
        self.assertEqual(checker.parse_ppm(b'P6\n2 1\n255\r\n' + bytes(6), 'a')[2], bytes(6))
        self.assertEqual(checker.parse_ppm(b'P6\n2 1\n255\r\n' + bytes(5), 'a')[2],
                         b'\n' + bytes(5))
        # Neither reading fits: refused.
        for count in (4, 7):
            with self.assertRaises(checker.InputError):
                checker.parse_ppm(b'P6\r\n2 1\r\n255\r\n' + bytes(count), 'a')

    @unittest.skipUnless(hasattr(os, 'mkfifo'), 'fifos unavailable')
    def test_fifo_evidence_is_refused_without_blocking(self):
        self.build()
        outcome = []

        def attempt(name):
            fifo = self.root / name
            os.mkfifo(fifo)
            try:
                checker.read_regular(fifo, 1024)
            except checker.InputError as error:
                outcome.append((name, str(error)))

        for name in ('manifest.fifo', 'capture.fifo'):
            worker = threading.Thread(target=attempt, args=(name,), daemon=True)
            worker.start()
            worker.join(HANG_GUARD_SECONDS)
            self.assertFalse(worker.is_alive(), f'{name} blocked the reader')
        self.assertEqual([item[0] for item in outcome], ['manifest.fifo', 'capture.fifo'])
        for _, message in outcome:
            self.assertIn('not a regular file', message)

    @unittest.skipUnless(hasattr(os, 'symlink'), 'symlinks unavailable')
    def test_symlinked_capture_is_refused(self):
        self.build()
        target = self.root / 'real.ppm'
        target.write_bytes(ppm())
        link = self.root / 'warm' / 'capture.ppm'
        link.unlink()
        try:
            os.symlink(target, link)
        except OSError:
            self.skipTest('symlink creation not permitted')
        self.assertEqual(self.cli()[0], 2)


if __name__ == '__main__':
    unittest.main()
