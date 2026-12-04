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
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_shader_cache_identity as checker

COUNTER_KEYS = ('hits', 'misses', 'rejects', 'stores', 'skip_zero_length', 'skip_too_large',
                'skip_short_write', 'skip_unlisted_format', 'skip_write_failed', 'skip_exception')
DONE = '[shader-cache] run complete exit_code=0'
ENTRY_A = 'a' * 64 + '.lpb'
ENTRY_B = 'b' * 64 + '.lpb'
CORRUPTED = hashlib.sha256(b'corrupted').hexdigest()
REBUILT = hashlib.sha256(b'rebuilt').hexdigest()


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
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)

    def tearDown(self):
        self.temp.cleanup()

    def build(self, cold=COLD, warm=WARM, corrupt=CORRUPT, images=None, entries=None,
              exit_codes=None, commands=None, done=None):
        images = images or {}
        exit_codes = exit_codes or {}
        commands = commands or {}
        done = done or {}
        if entries is None:
            entries = [dict(name=ENTRY_A, sha256_corrupted=CORRUPTED, sha256_after_run=REBUILT)]
        runs = {}
        for name, text in (('cold', cold), ('warm', warm), ('corrupt', corrupt)):
            (self.root / name).mkdir(exist_ok=True)
            (self.root / name / 'client.log').write_text(
                log(text, done.get(name, True)), encoding='utf-8')
            (self.root / name / 'capture.ppm').write_bytes(images.get(name, ppm()))
            runs[name] = dict(exit_code=exit_codes.get(name, 0), timed_out=False,
                              command_sha256=commands.get(name, hashlib.sha256(b'cmd').hexdigest()))
        manifest = dict(schema=checker.CAPTURE_SCHEMA, runs=runs,
                        corruption=dict(mode='flip', entries=entries))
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
        entries = [dict(name=ENTRY_A, sha256_corrupted=CORRUPTED, sha256_after_run=CORRUPTED)]
        self.build(entries=entries)
        code, report = self.cli()
        self.assertEqual(code, 1)
        self.assertIn('left on disk unchanged', report['cache']['runs']['corrupt']['reason'])

    def test_damaged_entry_removed_and_not_rebuilt_is_not_called_reuse(self):
        entries = [dict(name=ENTRY_A, sha256_corrupted=CORRUPTED, sha256_after_run=None)]
        self.build(entries=entries)
        code, _ = self.cli()
        self.assertEqual(code, 0)

    def test_fewer_refusals_than_damaged_entries_is_red(self):
        entries = [dict(name=name, sha256_corrupted=CORRUPTED, sha256_after_run=REBUILT)
                   for name in (ENTRY_A, ENTRY_B)]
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
        self.build(entries=[dict(name='../escape.lpb', sha256_corrupted=CORRUPTED,
                                 sha256_after_run=None)])
        self.assertEqual(self.cli()[0], 2)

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
