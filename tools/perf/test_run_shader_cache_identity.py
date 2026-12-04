#!/usr/bin/env python3
"""Cold, warm and corrupt shader cache identity driver regressions (no client is started)."""
import contextlib
import hashlib
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_shader_cache_identity as checker
import run_shader_cache_identity as driver

HEADER = driver.HEADER_BYTES
COUNTER_KEYS = ('hits', 'misses', 'rejects', 'stores', 'skip_zero_length', 'skip_too_large',
                'skip_short_write', 'skip_unlisted_format', 'skip_write_failed', 'skip_exception')


def entry_bytes(payload):
    """A well-formed entry image: magic, version, key, format, length, checksum, payload."""
    return (b'LPBC' + (1).to_bytes(4, 'little') + bytes(32) + (7).to_bytes(4, 'little')
            + len(payload).to_bytes(8, 'little') + hashlib.sha256(payload).digest() + payload)


def summary(state='enabled', reason='none', formats=2, **counters):
    values = dict.fromkeys(COUNTER_KEYS, 0)
    values.update(counters)
    return (f'[shader-cache] summary state={state} reason={reason} formats={formats} '
            + ' '.join(f'{key}={values[key]}' for key in COUNTER_KEYS))


def ppm():
    return b'P6\n4 2\n255\n' + bytes(range(24))


class FakeClient:
    """Stands in for the client: writes a log, a capture and, cold, cache entries."""

    def __init__(self, enabled=True, refuse=True, corrupt_pixels=False, fail_on=None):
        self.enabled, self.refuse = enabled, refuse
        self.corrupt_pixels, self.fail_on = corrupt_pixels, fail_on
        self.calls = []

    def __call__(self, command, env, log_path, timeout):
        run = log_path.parent.name
        self.calls.append((run, list(command), dict(env), timeout))
        if run == self.fail_on:
            log_path.write_text('FATAL: render pipeline startup failed\n', encoding='utf-8')
            return 2, False
        cache = Path(env['LUMINUMBRA_SHADER_CACHE_DIR'])
        if not self.enabled:
            line = summary(state='disabled', reason='format_count_out_of_range', formats=0)
        elif run == 'cold':
            for index, size in enumerate((40, 90, 90)):
                (cache / f'{index:064x}.lpb').write_bytes(entry_bytes(bytes([index]) * size))
            line = summary(misses=3, stores=3)
        elif run == 'warm':
            line = summary(hits=3)
        else:
            damaged = [path for path in cache.iterdir()
                       if path.read_bytes() != entry_bytes(path.read_bytes()[HEADER:])]
            line = summary(hits=2, rejects=1 if self.refuse else 0, stores=1 if self.refuse else 0)
            if self.refuse:
                for path in damaged:
                    path.write_bytes(entry_bytes(bytes([9]) * 90))
        log_path.write_text(line + '\n[shader-cache] run complete exit_code=0\n', encoding='utf-8')
        image = ppm()
        if self.corrupt_pixels and run == 'corrupt':
            image = image[:-1] + b'\xff'
        capture = Path(command[command.index('--render-benchmark-screenshot') + 1])
        capture.write_bytes(image)
        return 0, False


class DriverTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.out = self.root / 'evidence'

    def tearDown(self):
        self.temp.cleanup()

    def run_main(self, client, *args):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = driver.main(['--out', str(self.out), '--client', 'client', *args],
                               launcher=client)
        return code, out.getvalue(), err.getvalue()

    def test_dry_run_prints_every_step_and_starts_nothing(self):
        client = FakeClient()
        code, out, _ = self.run_main(client, '--dry-run')
        self.assertEqual(code, 0)
        self.assertEqual(client.calls, [])
        self.assertFalse(self.out.exists())
        steps = [json.loads(line) for line in out.splitlines()]
        self.assertEqual([step['step'] for step in steps],
                         ['cold', 'warm', 'corrupt', 'corrupt'])
        self.assertEqual(steps[2]['mode'], 'flip')
        self.assertEqual(steps[2]['entries'], 1)
        for step in steps:
            if 'command' in step:
                self.assertEqual(step['env']['LUMINUMBRA_SHADER_CACHE'], '1')
                self.assertEqual(step['env']['LUMINUMBRA_SHADER_CACHE_DIR'],
                                 str(self.out.resolve() / 'cache'))

    def test_every_client_command_is_hidden_silent_and_unattended(self):
        client = FakeClient()
        self.assertEqual(self.run_main(client)[0], 0)
        self.assertEqual([call[0] for call in client.calls], ['cold', 'warm', 'corrupt'])
        for _, command, env, timeout in client.calls:
            self.assertIn('--hidden-window', command)
            self.assertIn('--no-audio', command)
            self.assertNotIn('--help', command)
            self.assertIn('--render-benchmark-screenshot', command)
            self.assertEqual(env['LUMINUMBRA_SHADER_CACHE'], '1')
            self.assertGreater(timeout, driver.DEFAULT_TIMEOUT_SECONDS)

    def test_dry_run_commands_use_the_same_flags(self):
        _, out, _ = self.run_main(FakeClient(), '--dry-run', '--runtime-root',
                                  str(self.root / 'runtime'))
        for line in out.splitlines():
            step = json.loads(line)
            if 'command' in step:
                self.assertIn('--hidden-window', step['command'])
                self.assertIn('--no-audio', step['command'])
                self.assertIn('--runtime-root', step['command'])

    def test_correct_run_passes_and_records_the_corruption(self):
        client = FakeClient()
        code, out, err = self.run_main(client)
        self.assertEqual(code, 0, out + err)
        manifest = json.loads((self.out / 'identity.json').read_text(encoding='utf-8'))
        self.assertEqual(manifest['schema'], checker.CAPTURE_SCHEMA)
        self.assertEqual(len(manifest['corruption']['entries']), 1)
        record = manifest['corruption']['entries'][0]
        self.assertEqual(record['bytes_before'], HEADER + 90)
        self.assertNotEqual(record['sha256_corrupted'], record['sha256_before'])
        self.assertNotEqual(record['sha256_after_run'], record['sha256_corrupted'])
        fingerprints = {run['command_sha256'] for run in manifest['runs'].values()}
        self.assertEqual(len(fingerprints), 1)

    def test_reused_corrupt_entry_is_red(self):
        code, out, _ = self.run_main(FakeClient(refuse=False))
        self.assertEqual(code, 1)
        self.assertIn('was not refused', out)

    def test_pixel_mismatch_in_corrupt_run_is_red(self):
        code, out, _ = self.run_main(FakeClient(corrupt_pixels=True))
        self.assertEqual(code, 1)
        self.assertIn('pixel identity: fail', out)

    def test_driver_without_program_binary_formats_is_unevaluated(self):
        code, out, _ = self.run_main(FakeClient(enabled=False))
        self.assertEqual(code, 3)
        self.assertIn('pixel identity: pass', out)
        self.assertIn('cache cold: unevaluated', out)
        manifest = json.loads((self.out / 'identity.json').read_text(encoding='utf-8'))
        self.assertEqual(manifest['corruption']['entries'], [])

    def test_failed_client_stops_the_run_and_writes_no_manifest(self):
        client = FakeClient(fail_on='warm')
        code, _, err = self.run_main(client)
        self.assertEqual(code, 1)
        self.assertIn('warm client run failed', err)
        self.assertEqual([call[0] for call in client.calls], ['cold', 'warm'])
        self.assertFalse((self.out / 'identity.json').exists())

    def test_no_check_writes_the_manifest_without_judging(self):
        code, out, _ = self.run_main(FakeClient(refuse=False), '--no-check')
        self.assertEqual(code, 0)
        self.assertEqual(out, '')
        self.assertTrue((self.out / 'identity.json').is_file())

    def test_existing_nonempty_output_directory_is_refused(self):
        self.out.mkdir()
        (self.out / 'stale').write_text('x', encoding='utf-8')
        client = FakeClient()
        code, _, err = self.run_main(client)
        self.assertEqual(code, 2)
        self.assertIn('must not exist or must be empty', err)
        self.assertEqual(client.calls, [])

    def test_bad_arguments_are_refused(self):
        for extra in (['--corrupt-entries', '0'], ['--corrupt-entries', 'some'],
                      ['--frames', '0'], ['--timeout', '0'], ['--runtime-root', 'relative']):
            with self.subTest(extra=extra), contextlib.redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit):
                    driver.main(['--out', str(self.out), *extra, '--dry-run'])

    def test_corrupt_all_damages_every_entry(self):
        code, _, _ = self.run_main(FakeClient(), '--corrupt-entries', 'all', '--no-check')
        self.assertEqual(code, 0)
        manifest = json.loads((self.out / 'identity.json').read_text(encoding='utf-8'))
        self.assertEqual(len(manifest['corruption']['entries']), 3)


class CorruptionTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.cache = Path(self.temp.name)
        for name, size in (('b', 30), ('a', 30), ('c', 80), ('d', 10)):
            (self.cache / (name * 64 + '.lpb')).write_bytes(entry_bytes(bytes([ord(name)]) * size))
        (self.cache / 'notes.txt').write_text('keep', encoding='utf-8')

    def tearDown(self):
        self.temp.cleanup()

    def test_largest_entries_first_ties_by_name_and_other_files_untouched(self):
        records = driver.corrupt_entries(self.cache, 'flip', 3)
        self.assertEqual([item['name'][0] for item in records], ['c', 'a', 'b'])
        self.assertEqual((self.cache / 'notes.txt').read_text(encoding='utf-8'), 'keep')
        self.assertEqual(len(driver.corrupt_entries(self.cache, 'flip', None)), 4)

    def test_flip_changes_one_payload_byte_and_breaks_the_checksum(self):
        path = self.cache / ('c' * 64 + '.lpb')
        before = path.read_bytes()
        record, = driver.corrupt_entries(self.cache, 'flip', 1)
        after = path.read_bytes()
        self.assertEqual(len(after), len(before))
        self.assertEqual(after[:HEADER], before[:HEADER])
        self.assertEqual(sum(a != b for a, b in zip(before, after)), 1)
        self.assertNotEqual(hashlib.sha256(after[HEADER:]).digest(), after[52:HEADER])
        self.assertEqual(record['sha256_corrupted'], hashlib.sha256(after).hexdigest())
        self.assertEqual(record['sha256_before'], hashlib.sha256(before).hexdigest())
        self.assertIsNone(record['sha256_after_run'])

    def test_truncate_halves_the_entry(self):
        path = self.cache / ('c' * 64 + '.lpb')
        size = path.stat().st_size
        driver.corrupt_entries(self.cache, 'truncate', 1)
        self.assertEqual(path.stat().st_size, size // 2)

    def test_garbage_keeps_a_valid_checksum_and_changes_the_payload(self):
        path = self.cache / ('c' * 64 + '.lpb')
        before = path.read_bytes()
        driver.corrupt_entries(self.cache, 'garbage', 1)
        after = path.read_bytes()
        self.assertEqual(len(after), len(before))
        self.assertNotEqual(after[HEADER:], before[HEADER:])
        self.assertEqual(hashlib.sha256(after[HEADER:]).digest(), after[52:HEADER])
        self.assertEqual(after[:52], before[:52])

    def test_unknown_mode_and_payloadless_entry_are_refused(self):
        with self.assertRaises(ValueError):
            driver.corrupted_bytes(entry_bytes(b'xy'), 'shred')
        with self.assertRaises(ValueError):
            driver.corrupted_bytes(bytes(HEADER), 'flip')

    def test_missing_cache_directory_has_no_entries(self):
        self.assertEqual(driver.corrupt_entries(self.cache / 'absent', 'flip', 1), [])


if __name__ == '__main__':
    unittest.main()
