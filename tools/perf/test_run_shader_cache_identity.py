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
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_shader_cache_identity as checker
import run_shader_cache_identity as driver

HEADER = driver.HEADER_BYTES
COUNTER_KEYS = ('hits', 'misses', 'rejects', 'stores', 'skip_zero_length', 'skip_too_large',
                'skip_short_write', 'skip_unlisted_format', 'skip_write_failed', 'skip_exception')


def entry_name(index):
    return f'{index:064x}.lpb'


def entry_bytes(payload, index=0):
    """A well-formed entry image: magic, version, key, format, length, checksum, payload.

    The key stored in the header is the one named by the file, as the cache writes it.
    """
    return (b'LPBC' + (1).to_bytes(4, 'little') + bytes.fromhex(entry_name(index)[:64])
            + (7).to_bytes(4, 'little') + len(payload).to_bytes(8, 'little')
            + hashlib.sha256(payload).digest() + payload)


def summary(state='enabled', reason='none', formats=2, **counters):
    values = dict.fromkeys(COUNTER_KEYS, 0)
    values.update(counters)
    return (f'[shader-cache] summary state={state} reason={reason} formats={formats} '
            + ' '.join(f'{key}={values[key]}' for key in COUNTER_KEYS))


def ppm():
    return b'P6\n4 2\n255\n' + bytes(range(24))


ADAPTER = dict(vendor='Test Vendor', renderer='Test Renderer', version='4.6 test')


class FakeClient:
    """Stands in for the client: writes a log, a capture and, cold, cache entries."""

    def __init__(self, enabled=True, refuse=True, corrupt_pixels=False, fail_on=None,
                 schema=checker.BENCHMARK_SCHEMA, delete_damaged=False, rebuild_invalid=False):
        self.enabled, self.refuse = enabled, refuse
        self.corrupt_pixels, self.fail_on = corrupt_pixels, fail_on
        self.schema, self.delete_damaged, self.rebuild_invalid = (schema, delete_damaged,
                                                                  rebuild_invalid)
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
                (cache / entry_name(index)).write_bytes(
                    entry_bytes(bytes([index]) * size, index))
            line = summary(misses=3, stores=3)
        elif run == 'warm':
            line = summary(hits=3)
        else:
            damaged = [path for path in cache.iterdir()
                       if path.read_bytes() != entry_bytes(path.read_bytes()[HEADER:],
                                                           int(path.name[:64], 16))]
            line = summary(hits=2, rejects=1 if self.refuse else 0, stores=1 if self.refuse else 0)
            if self.refuse:
                for path in damaged:
                    if self.delete_damaged:
                        path.unlink()
                    elif self.rebuild_invalid:
                        path.write_bytes(b'not an entry')
                    else:
                        path.write_bytes(entry_bytes(bytes([9]) * 90, int(path.name[:64], 16)))
        log_path.write_text(line + '\n[shader-cache] run complete exit_code=0\n', encoding='utf-8')
        image = ppm()
        if self.corrupt_pixels and run == 'corrupt':
            image = image[:-1] + b'\xff'
        capture = Path(command[command.index('--render-benchmark-screenshot') + 1])
        capture.write_bytes(image)
        # The client's own record: it echoes the script it was given, as the real one does.
        script = Path(command[command.index('--traversal') + 1]).read_text(encoding='utf-8')
        record = dict(schema=self.schema, adapter=ADAPTER)
        if self.schema == checker.BENCHMARK_SCHEMA:
            workload = driver.Script(script.encode('utf-8'))
            record['workload'] = dict(kind=workload.kind, script=script,
                                      expected_ticks=workload.expected_ticks,
                                      actual_ticks=workload.expected_ticks)
        Path(command[command.index('--render-benchmark') + 1]).write_text(
            json.dumps(record), encoding='utf-8')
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
                         ['snapshot', 'cold', 'warm', 'corrupt', 'corrupt'])
        self.assertEqual(steps[3]['mode'], 'flip')
        self.assertEqual(steps[3]['entries'], 1)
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

    def test_every_command_pins_presentation_and_simulation_to_fixed_ticks(self):
        # Wall-clock time drives foliage sway under the default benchmark schema, so cold
        # and warm runs would differ by startup time alone. Only the v4 scripted workload
        # holds both clocks on script ticks, and the script owns camera, preset and frames.
        client = FakeClient()
        self.assertEqual(self.run_main(client)[0], 0)
        snapshot = str(self.out.resolve() / driver.TRAVERSAL_NAME)
        for _, command, _, _ in client.calls:
            self.assertEqual(command[command.index('--render-benchmark-schema') + 1], 'v4')
            self.assertEqual(command[command.index('--traversal') + 1], snapshot)
            for refused in ('--cam-pos', '--cam-yaw', '--cam-pitch', '--world-preset',
                            '--render-benchmark-frames', '--auto-create-world',
                            '--auto-enter-world', '--scene-config', '--load-world',
                            '--temporal-audit-plan'):
                self.assertNotIn(refused, command)
        self.assertTrue(checker.BENCHMARK_SCHEMA.endswith('.' + driver.BENCHMARK_SCHEMA_OPTION))

    def test_all_runs_replay_one_snapshot_of_the_script(self):
        self.assertEqual(self.run_main(FakeClient())[0], 0)
        snapshot = (self.out / driver.TRAVERSAL_NAME).read_bytes()
        self.assertEqual(snapshot, driver.DEFAULT_TRAVERSAL.read_bytes())
        manifest = json.loads((self.out / 'identity.json').read_text(encoding='utf-8'))
        workload = manifest['workload']
        self.assertEqual(workload['benchmark_schema'], checker.BENCHMARK_SCHEMA)
        self.assertEqual(workload['traversal_sha256'], hashlib.sha256(snapshot).hexdigest())
        self.assertEqual((workload['kind'], workload['expected_ticks']), ('edit', 1800))

    def test_unpinned_v2_capture_is_red_end_to_end(self):
        # A client that writes the default v2 record (wall-clock time) can never pass.
        code, out, _ = self.run_main(FakeClient(schema='luminumbra.render_benchmark.v2'))
        self.assertEqual(code, 1)
        self.assertIn('pixel identity: fail', out)
        self.assertIn('time was not pinned to fixed ticks', out)

    def test_traversal_v1_and_unusable_scripts_are_refused_before_any_run(self):
        fixtures = driver.DEFAULT_TRAVERSAL.parent
        bad = self.root / 'bad.traversal'
        bad.write_text('luminumbra.traversal.v2\nworkload unknown\n', encoding='utf-8')
        for path in (fixtures / 'surface-flight.traversal', bad, self.root / 'absent'):
            with self.subTest(path=path.name):
                client = FakeClient()
                code, _, err = self.run_main(client, '--traversal', str(path))
                self.assertEqual(code, 2)
                self.assertIn('unusable traversal script', err)
                self.assertEqual(client.calls, [])
                self.assertFalse(self.out.exists())

    def test_explicit_relative_client_path_keeps_its_directory(self):
        # Path('./client') parses to 'client', which launches by PATH lookup instead.
        _, out, _ = self.run_main(FakeClient(), '--dry-run')
        self.assertEqual(json.loads(out.splitlines()[1])['command'][0], 'client')
        with contextlib.redirect_stdout(io.StringIO()) as printed:
            driver.main(['--out', str(self.out), '--client', './client', '--dry-run'])
        command = json.loads(printed.getvalue().splitlines()[1])['command']
        self.assertEqual(command[0], str(Path.cwd() / 'client'))
        self.assertTrue(Path(command[0]).is_absolute())

    def test_dry_run_commands_use_the_same_flags(self):
        _, out, _ = self.run_main(FakeClient(), '--dry-run', '--runtime-root',
                                  str(self.root / 'runtime'))
        for line in out.splitlines():
            step = json.loads(line)
            if 'command' in step:
                self.assertIn('--hidden-window', step['command'])
                self.assertIn('--no-audio', step['command'])
                self.assertIn('--runtime-root', step['command'])

    def test_only_menu_entry_preserves_the_gameplay_ui(self):
        seen = set()
        for fixture in driver.DEFAULT_TRAVERSAL.parent.glob('*.traversal'):
            try:
                script = driver.read_script(fixture)
            except ValueError:
                continue
            with self.subTest(kind=script.kind):
                seen.add(script.kind)
                _, out, _ = self.run_main(FakeClient(), '--dry-run', '--traversal', str(fixture))
                for line in out.splitlines():
                    command = json.loads(line).get('command')
                    if command:
                        self.assertEqual('--no-ui' in command, script.kind != 'menu_entry')
        self.assertEqual(seen, set(checker.WORKLOAD_KINDS))

    def test_menu_entry_capture_uses_the_same_ui_flags_as_the_plan(self):
        client = FakeClient()
        fixture = driver.DEFAULT_TRAVERSAL.parent / 'menu-entry.traversal'
        self.assertEqual(self.run_main(client, '--traversal', str(fixture))[0], 0)
        for _, command, _, _ in client.calls:
            self.assertNotIn('--no-ui', command)

    def test_overlapping_run_refuses_before_touching_the_shared_cache(self):
        # Pause at the last boundary before cache creation: the output is still empty
        # on the old runner, allowing another invocation to pass its emptiness check.
        nested = []

        def before_cache(*args):
            if not nested:
                nested.append(None)
                nested[0] = self.run_main(FakeClient(), '--no-check')[0]
            return {}, dict(mode='flip', entries=[])

        with mock.patch.object(driver, 'run_all', side_effect=before_cache):
            self.assertEqual(self.run_main(FakeClient(), '--no-check')[0], 0)
        self.assertEqual(nested, [2])

    def test_existing_empty_output_is_accepted(self):
        self.out.mkdir()
        self.assertEqual(self.run_main(FakeClient())[0], 0)

    def test_output_claim_errors_are_refused_without_starting_a_client(self):
        client = FakeClient()
        with mock.patch.object(driver.Path, 'mkdir', side_effect=PermissionError('denied')):
            code, _, _ = self.run_main(client)
        self.assertEqual(code, 2)
        self.assertEqual(client.calls, [])

    def test_exclusive_claim_refuses_a_race_after_the_empty_directory_check(self):
        self.out.mkdir()
        original_open = Path.open

        def raced(path, *args, **kwargs):
            if path.name == '.identity.lock':
                raise FileExistsError('claimed concurrently')
            return original_open(path, *args, **kwargs)

        client = FakeClient()
        with mock.patch.object(Path, 'open', raced):
            self.assertEqual(self.run_main(client)[0], 2)
        self.assertEqual(client.calls, [])

    def test_claim_is_kept_after_failure_and_no_manifest_is_written(self):
        client = FakeClient(fail_on='cold')
        self.assertEqual(self.run_main(client)[0], 1)
        self.assertFalse((self.out / 'identity.json').exists())
        self.assertEqual(self.run_main(client)[0], 2)
        self.assertEqual(len(client.calls), 1)

    def test_output_scan_errors_are_refused_before_and_after_claiming(self):
        for existing in (False, True):
            with self.subTest(existing=existing):
                if existing:
                    self.out.mkdir(exist_ok=True)
                client = FakeClient()
                with mock.patch.object(driver.os, 'scandir', side_effect=PermissionError('denied')):
                    self.assertEqual(self.run_main(client)[0], 2)
                self.assertEqual(client.calls, [])
                self.assertFalse((self.out / 'identity.json').exists())

    def test_output_populated_during_claim_is_refused(self):
        original_open = Path.open

        def changed(path, *args, **kwargs):
            source = original_open(path, *args, **kwargs)
            if path.name == '.identity.lock':
                (path.parent / 'foreign').write_bytes(b'keep')
            return source

        client = FakeClient()
        with mock.patch.object(Path, 'open', changed):
            self.assertEqual(self.run_main(client)[0], 2)
        self.assertEqual(client.calls, [])
        self.assertEqual((self.out / 'foreign').read_bytes(), b'keep')

    def test_timed_out_run_does_not_publish_a_manifest(self):
        self.assertEqual(self.run_main(lambda *args: (0, True))[0], 1)
        self.assertFalse((self.out / 'identity.json').exists())

    def test_cache_read_failure_does_not_publish_a_manifest(self):
        real_read = checker.read_regular

        def denied(path, limit):
            if path.suffix == '.lpb':
                raise checker.InputError('cache unreadable')
            return real_read(path, limit)

        with mock.patch.object(checker, 'read_regular', side_effect=denied):
            self.assertEqual(self.run_main(FakeClient())[0], 1)
        self.assertFalse((self.out / 'identity.json').exists())

    def test_correct_run_passes_and_records_the_corruption(self):
        client = FakeClient()
        code, out, err = self.run_main(client)
        self.assertEqual(code, 0, out + err)
        manifest = json.loads((self.out / 'identity.json').read_text(encoding='utf-8'))
        self.assertEqual(manifest['schema'], checker.CAPTURE_SCHEMA)
        self.assertEqual(len(manifest['corruption']['entries']), 1)
        record = manifest['corruption']['entries'][0]
        self.assertTrue(record['valid_after_run'])
        self.assertEqual(record['bytes_before'], HEADER + 90)
        self.assertNotEqual(record['sha256_corrupted'], record['sha256_before'])
        self.assertNotEqual(record['sha256_after_run'], record['sha256_corrupted'])
        fingerprints = {run['command_sha256'] for run in manifest['runs'].values()}
        self.assertEqual(len(fingerprints), 1)

    def test_reused_corrupt_entry_is_red(self):
        code, out, _ = self.run_main(FakeClient(refuse=False))
        self.assertEqual(code, 1)
        self.assertIn('was not refused', out)

    def test_deleted_damaged_entry_is_red_end_to_end(self):
        code, out, _ = self.run_main(FakeClient(delete_damaged=True))
        self.assertEqual(code, 1)
        self.assertIn('removed and not rebuilt', out)
        manifest = json.loads((self.out / 'identity.json').read_text(encoding='utf-8'))
        record = manifest['corruption']['entries'][0]
        self.assertIsNone(record['sha256_after_run'])
        self.assertFalse(record['valid_after_run'])

    def test_invalid_replacement_is_red_end_to_end(self):
        code, out, _ = self.run_main(FakeClient(rebuild_invalid=True))
        self.assertEqual(code, 1)
        self.assertIn('replaced by an invalid entry', out)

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
                      ['--warmup', '0'], ['--timeout', '0'], ['--runtime-root', 'relative']):
            with self.subTest(extra=extra), contextlib.redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit):
                    driver.main(['--out', str(self.out), *extra, '--dry-run'])

    def test_corrupt_all_damages_every_entry(self):
        code, _, _ = self.run_main(FakeClient(), '--corrupt-entries', 'all', '--no-check')
        self.assertEqual(code, 0)
        manifest = json.loads((self.out / 'identity.json').read_text(encoding='utf-8'))
        self.assertEqual(len(manifest['corruption']['entries']), 3)


class EntryValidityTest(unittest.TestCase):
    def test_a_well_formed_entry_is_valid_and_each_defect_is_not(self):
        name = entry_name(5)
        good = entry_bytes(b'payload', 5)
        self.assertTrue(driver.entry_is_valid(name, good))
        defects = {
            'empty': b'',
            'header only': good[:HEADER],
            'magic': b'XXXX' + good[4:],
            'version': good[:4] + (2).to_bytes(4, 'little') + good[8:],
            'key': good[:8] + bytes(32) + good[40:],
            'length': good[:44] + (3).to_bytes(8, 'little') + good[52:],
            'zero length': good[:44] + bytes(8) + good[52:HEADER],
            'checksum': good[:-1] + bytes([good[-1] ^ 1]),
            'truncated': good[:-2],
        }
        for label, data in defects.items():
            with self.subTest(defect=label):
                self.assertFalse(driver.entry_is_valid(name, data))
        self.assertFalse(driver.entry_is_valid(entry_name(6), good))

    def test_flip_and_truncate_make_an_entry_invalid_but_garbage_keeps_it_decodable(self):
        good = entry_bytes(b'x' * 40, 5)
        for mode in ('flip', 'truncate'):
            with self.subTest(mode=mode):
                self.assertFalse(driver.entry_is_valid(
                    entry_name(5), driver.corrupted_bytes(good, mode)))
        # garbage keeps a valid checksum on purpose, so only the driver can refuse it.
        self.assertTrue(driver.entry_is_valid(
            entry_name(5), driver.corrupted_bytes(good, 'garbage')))


class CorruptionTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.cache = Path(self.temp.name)
        for name, size in (('b', 30), ('a', 30), ('c', 80), ('d', 10)):
            (self.cache / (name * 64 + '.lpb')).write_bytes(
                entry_bytes(bytes([ord(name)]) * size))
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
        self.assertFalse(record['valid_after_run'])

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

    def test_scan_and_entry_size_caps_are_enforced_before_corruption(self):
        before = {path.name: path.read_bytes() for path in self.cache.iterdir()}
        with mock.patch.object(checker, 'MAX_ENTRIES', 2):
            with self.assertRaisesRegex(ValueError, 'count cap'):
                driver.corrupt_entries(self.cache, 'flip', 1)
        with mock.patch.object(checker, 'MAX_ENTRY_BYTES', HEADER):
            with self.assertRaises(checker.InputError):
                driver.corrupt_entries(self.cache, 'flip', 1)
        self.assertEqual({path.name: path.read_bytes() for path in self.cache.iterdir()}, before)

    def test_nonregular_cache_entry_is_refused(self):
        (self.cache / entry_name(10)).mkdir()
        with self.assertRaisesRegex(ValueError, 'not a regular file'):
            driver.corrupt_entries(self.cache, 'flip', 1)


if __name__ == '__main__':
    unittest.main()
