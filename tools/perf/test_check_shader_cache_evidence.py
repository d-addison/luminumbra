#!/usr/bin/env python3
"""Deterministic shader cache evidence and runtime wiring regressions."""
import codecs
import contextlib
import io
import json
import os
import stat
from pathlib import Path
import re
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_shader_cache_evidence as checker

ROOT = Path(__file__).resolve().parents[2]
# The same complete literals are pinned in ProgramBinaryCache_test.cpp. Reading
# them here too makes changes to either side fail until both grammars agree.
ENABLED = ('[shader-cache] summary state=enabled reason=none formats=2 hits=1 misses=2 '
           'rejects=3 stores=4 skip_zero_length=5 skip_too_large=6 skip_short_write=7 '
           'skip_unlisted_format=8 skip_write_failed=9 skip_exception=10')
DISABLED = ('[shader-cache] summary state=disabled reason=format_count_out_of_range formats=0 '
            'hits=0 misses=0 rejects=0 stores=0 skip_zero_length=0 skip_too_large=0 '
            'skip_short_write=0 skip_unlisted_format=0 skip_write_failed=0 skip_exception=0')
UNPROBED = ('[shader-cache] summary state=unprobed reason=none formats=0 hits=0 misses=0 '
            'rejects=0 stores=0 skip_zero_length=0 skip_too_large=0 skip_short_write=0 '
            'skip_unlisted_format=0 skip_write_failed=0 skip_exception=0')
# The client emits this only on the successful exit path, after the summary.
DONE = '[shader-cache] run complete exit_code=0'
COLD = ENABLED.replace('hits=1', 'hits=0').replace('rejects=3', 'rejects=0')
WARM = ENABLED.replace('rejects=3', 'rejects=0')


def complete(summary):
    """A successful client log: the teardown summary followed by the marker."""
    return summary + '\n' + DONE


class ShaderCacheEvidenceTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)

    def tearDown(self):
        self.temp.cleanup()

    def log(self, text, name='client.log', encoding='utf-8'):
        path = self.root / name
        path.write_bytes(text.encode(encoding))
        return path

    def cli(self, *args):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = checker.main(list(args))
        return code, out.getvalue(), err.getvalue()

    def judge(self, text, run='cold'):
        code, out, err = self.cli('--' + run, str(self.log(text)), '--json')
        return code, json.loads(out)['runs'][0] if out else err

    def test_evidence_shaped_log_missing_summary_is_red(self):
        text = ''.join(f'[12:01:54] LUMINUMBRA: {message}\n' for message in (
            'Starting client', 'Window created', 'GL vendor: Mesa',
            'GL renderer: D3D12', 'Loading shaders', 'Renderer initialized',
            'Main menu ready', 'Shutdown complete'))
        text += 'egl: failed to create dri2 screen\n'
        code, result = self.judge(text)
        self.assertEqual(code, 3)
        self.assertEqual(result['reason'], 'summary line missing')
        self.assertIsNone(result['counters'])

    def test_summary_without_completion_marker_is_unevaluated(self):
        # Refused startup or a failure after shaders loaded still reaches teardown,
        # which prints a valid summary. Counters alone must not be accepted.
        refused = ('[12:01:54] LUMINUMBRA: Loading shaders\n'
                   '[12:01:55] LUMINUMBRA: FATAL: Render pipeline startup failed.\n')
        for run, summary in (('cold', COLD), ('warm', WARM)):
            for text in (summary, refused + '[12:01:56] LUMINUMBRA: ' + summary,
                         summary + '\n[12:01:57] LUMINUMBRA: Shutdown complete'):
                with self.subTest(run=run, text=text):
                    code, result = self.judge(text, run)
                    self.assertEqual(code, 3)
                    self.assertEqual(result['verdict'], 'unevaluated')
                    self.assertIn('completion marker missing', result['reason'])
                    self.assertFalse(result['completed'])
                    self.assertEqual(result['counters']['state'], 'enabled')
        # Aggregate: one incomplete run keeps the whole verdict from passing.
        self.assertEqual(self.cli('--cold', str(self.log(complete(COLD))),
                                  '--warm', str(self.log(WARM, 'warm.log')))[0], 3)

    def test_complete_successful_logs_are_accepted(self):
        for run, summary in (('cold', COLD), ('warm', WARM)):
            for text in (complete(summary),
                         '[12:01:54] LUMINUMBRA: ' + summary + '\r\n[12:01:55] LUMINUMBRA: ' + DONE + '\r\n',
                         complete(summary) + '\ntrailing diagnostics'):
                with self.subTest(run=run, text=text):
                    code, result = self.judge(text, run)
                    self.assertEqual(code, 0)
                    self.assertTrue(result['completed'])

    def test_marker_must_follow_last_summary_and_be_unique_and_exact(self):
        for text in (DONE + '\n' + COLD,                       # before the summary
                     COLD + '\n' + DONE + '\n' + COLD,        # a later summary
                     complete(COLD) + '\n' + DONE,             # duplicated
                     COLD + '\n' + DONE + ' ',
                     COLD + '\n' + DONE.replace('0', '1'),
                     COLD + '\n' + DONE.replace('exit_code=0', 'exit_code=00'),
                     COLD + '\n' + DONE.replace('run complete', 'run completed'),
                     COLD + '\n[shader-cache] run complete'):
            for run in ('cold', 'warm'):
                with self.subTest(run=run, text=text):
                    self.assertEqual(self.judge(text.replace(COLD, WARM) if run == 'warm' else text, run)[0], 2)
        # An early marker with no summary at all stays an ordinary missing summary.
        self.assertEqual(self.judge(DONE)[0], 3)

    def test_each_unavailable_reason_is_unevaluated_for_both_runs(self):
        for reason in checker.REASONS:
            for run in ('cold', 'warm'):
                with self.subTest(reason=reason, run=run):
                    code, result = self.judge(complete(DISABLED.replace('format_count_out_of_range', reason)), run)
                    self.assertEqual(code, 3)
                    self.assertIn(reason, result['reason'])
                    self.assertEqual(result['counters']['state'], 'disabled')
        code, result = self.judge(complete(UNPROBED))
        self.assertEqual(code, 3)
        self.assertIn('unprobed reason=none', result['reason'])

    def test_cold_stored_nothing_reports_skip_counters(self):
        code, result = self.judge(complete(COLD.replace('stores=4', 'stores=0')))
        self.assertEqual(code, 3)
        self.assertEqual(result['reason'], 'cold run stored nothing')
        self.assertEqual(result['counters']['misses'], 2)
        for token, count in zip(checker.SKIPS, range(5, 11)):
            self.assertEqual(result['counters']['skip_' + token], count)

    def test_valid_cold_and_warm_cli_subprocess(self):
        cold = self.log('[12:01:54] LUMINUMBRA: ' + COLD + '\r\n[12:01:55] LUMINUMBRA: ' + DONE + '\r\n',
                        'cold.log')
        warm = self.log(complete(WARM).replace('\n', '\r\n') + '\r\n', 'warm.log', 'utf-16')
        result = subprocess.run([sys.executable, '-I', '-B', checker.__file__,
                                 '--cold', str(cold), '--warm', str(warm), '--json'],
                                capture_output=True, text=True, check=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        document = json.loads(result.stdout)
        self.assertEqual(document['verdict'], 'pass')
        self.assertEqual([run['verdict'] for run in document['runs']], ['pass', 'pass'])
        code, output, _ = self.cli('--cold', str(cold))
        self.assertEqual(code, 0)
        self.assertIn('cold: pass:', output)
        self.assertIn('skip_exception', output)
        self.assertEqual(self.judge(complete(WARM), 'warm')[0], 0)

    def test_cold_hits_and_warm_rejects_fail_even_with_missing_stores_or_hits(self):
        for text in (ENABLED, ENABLED.replace('stores=4', 'stores=0')):
            code, result = self.judge(complete(text))
            self.assertEqual(code, 1)
            self.assertIn('not a cold run', result['reason'])
        for text in (ENABLED, ENABLED.replace('hits=1', 'hits=0')):
            code, result = self.judge(complete(text), 'warm')
            self.assertEqual(code, 1)
            self.assertIn('rejected', result['reason'])
        code, result = self.judge(complete(COLD), 'warm')
        self.assertEqual(code, 3)
        self.assertIn('cannot be called warm', result['reason'])

    def test_corrupt_run_must_refuse_and_store_a_rebuild(self):
        refused = ENABLED.replace('rejects=3', 'rejects=1')
        code, result = self.judge(complete(refused), 'corrupt')
        self.assertEqual(code, 0)
        self.assertEqual(result['verdict'], 'pass')
        reused = refused.replace('rejects=1', 'rejects=0')
        code, result = self.judge(complete(reused), 'corrupt')
        self.assertEqual(code, 1)
        self.assertIn('was not refused', result['reason'])
        code, result = self.judge(complete(refused.replace('stores=4', 'stores=0')), 'corrupt')
        self.assertEqual(code, 1)
        self.assertIn('not rebuilt', result['reason'])

    def test_corrupt_run_is_unevaluated_without_an_enabled_completed_cache(self):
        self.assertEqual(self.judge(complete(DISABLED), 'corrupt')[0], 3)
        self.assertEqual(self.judge(ENABLED.replace('rejects=3', 'rejects=1'), 'corrupt')[0], 3)

    def test_corrupt_log_alone_satisfies_the_argument_requirement(self):
        path = self.log(complete(ENABLED))
        code, out, _ = self.cli('--corrupt', str(path), '--json')
        self.assertEqual(code, 0)
        self.assertEqual(json.loads(out)['runs'][0]['run'], 'corrupt')

    def test_aggregate_failure_and_invalid_input_dominate_missing_evidence(self):
        missing = self.log('ordinary client log', 'missing.log')
        failed = self.log(complete(ENABLED), 'failed.log')
        self.assertEqual(self.cli('--cold', str(missing), '--warm', str(failed))[0], 1)
        self.assertEqual(self.cli('--cold', str(failed), '--warm', str(missing))[0], 1)
        self.assertEqual(self.cli('--cold', str(self.log(complete(COLD))), '--warm', str(missing))[0], 3)
        invalid = self.log(COLD + ' unknown=1', 'invalid.log')
        self.assertEqual(self.cli('--cold', str(failed), '--warm', str(invalid))[0], 2)

    def test_last_summary_only_and_prefixes(self):
        self.assertEqual(self.judge(DISABLED + '\n[12:01:54] LUMINUMBRA: ' + complete(COLD))[0], 0)
        self.assertEqual(self.judge(complete(COLD + '\n' + DISABLED))[0], 3)
        self.assertEqual(self.judge(COLD + '\n' + complete(DISABLED))[0], 3)
        self.assertEqual(self.judge('[shader-cache] summary malformed\n' + complete(COLD))[0], 0)
        self.assertEqual(self.judge(COLD + '\n[shader-cache] summary malformed')[0], 2)

    def test_malformed_and_unknown_fields_are_invalid(self):
        cases = (
            COLD + ' unknown=1', COLD + ' hits=0', COLD.replace(' hits=0', ''),
            COLD.replace('hits=0', 'hits=-1'), COLD.replace('hits=0', 'hits=1.0'),
            COLD.replace('hits=0', 'hits=+1'), COLD.replace('hits=0', 'hits=one'),
            COLD.replace('state=enabled', 'state=unknown'),
            COLD.replace('reason=none', 'reason=exception'),
            DISABLED.replace('reason=format_count_out_of_range', 'reason=none'),
            DISABLED.replace('reason=format_count_out_of_range', 'reason=unknown'),
            COLD.replace('hits=0', f'hits={1 << 64}'),
            COLD.replace('hits=0', 'hits=' + '1' * 21),
            COLD.replace('hits=0 misses=2', 'misses=2 hits=0'),
            '[shader-cache] summary', COLD + ' ',
        )
        for text in cases:
            with self.subTest(text=text):
                self.assertEqual(self.judge(text)[0], 2)
        code, result = self.judge(complete(COLD.replace('stores=4', f'stores={checker.MAX_COUNTER}')))
        self.assertEqual(code, 0)
        self.assertEqual(result['counters']['stores'], checker.MAX_COUNTER)

    def test_limits_text_and_file_refusals(self):
        for text in ('x' * (checker.MAX_LINE_CHARS + 1),
                     'x\n' * (checker.MAX_RECORDS + 1), COLD + '\x00', COLD + '\n\x00'):
            with self.subTest(size=len(text)):
                self.assertEqual(self.judge(text)[0], 2)
        for text in ('x' * checker.MAX_LINE_CHARS, 'x\n' * checker.MAX_RECORDS):
            self.assertEqual(self.judge(text)[0], 3)
        oversized = self.root / 'oversized.log'
        with oversized.open('wb') as output:
            output.truncate(checker.MAX_FILE_BYTES + 1)
        self.assertEqual(self.cli('--cold', str(oversized))[0], 2)
        for path in (self.root, self.root / 'absent.log'):
            self.assertEqual(self.cli('--cold', str(path))[0], 2)
        invalid = self.root / 'invalid.log'
        for payload in (b'\xff', codecs.BOM_UTF16_LE + b'x'):
            invalid.write_bytes(payload)
            self.assertEqual(self.cli('--cold', str(invalid))[0], 2)
        # The byte cap also applies to growing inputs after the initial fstat.
        with mock.patch.object(checker, 'MAX_FILE_BYTES', 8):
            self.assertEqual(list(checker.read_log('stream', source=io.BytesIO(b'x' * 8))), ['x' * 8])
            with self.assertRaises(checker.InputError):
                list(checker.read_log('stream', source=io.BytesIO(b'x' * 9)))
        with mock.patch.object(checker.os, 'open', side_effect=PermissionError('denied')):
            self.assertEqual(self.cli('--cold', str(invalid))[0], 2)
        # Non-regular descriptors are refused before reading, on every platform.
        with mock.patch.object(checker.os, 'fstat', return_value=os.stat_result((0,) * 10)):
            self.assertEqual(self.cli('--cold', str(invalid))[0], 2)

    def test_read_errors_and_caller_owned_stream(self):
        class BrokenStream(io.BytesIO):
            def read(self, size=-1):
                raise OSError('partial read failure')

        with self.assertRaises(checker.InputError):
            list(checker.read_log('stream', source=BrokenStream()))
        source = io.BytesIO(b'first\r\nsecond\n')
        with mock.patch.object(checker, 'open_input', side_effect=AssertionError('reopened')):
            self.assertEqual(list(checker.read_log('stream', source=source)), ['first', 'second'])
        self.assertFalse(source.closed)
        for encoding in ('utf-16-le', 'utf-16-be'):
            bom = codecs.BOM_UTF16_LE if encoding.endswith('le') else codecs.BOM_UTF16_BE
            source = io.BytesIO(bom + (COLD + '\r\n').encode(encoding))
            self.assertEqual(list(checker.read_log('stream', source=source)), [COLD])

    def test_open_failures_release_owned_descriptors(self):
        path = self.log(COLD)
        original_close = os.close
        with mock.patch.object(checker.os, 'fdopen', side_effect=OSError('cannot wrap')):
            with mock.patch.object(checker.os, 'close', wraps=original_close) as close:
                self.assertEqual(self.cli('--cold', str(path))[0], 2)
                close.assert_called_once()
        source = path.open('rb')
        original_fdopen = os.fdopen
        # fdopen normally owns this descriptor; explicitly close the extra
        # descriptor in this mock while returning our observable stream.
        def wrap(descriptor, mode):
            original_fdopen(descriptor, mode).close()
            return source

        with mock.patch.object(checker.os, 'fdopen', side_effect=wrap):
            with mock.patch.object(checker.os, 'fstat', side_effect=OSError('cannot stat')):
                self.assertEqual(self.cli('--cold', str(path))[0], 2)
        self.assertTrue(source.closed)

    def test_named_identity_and_links_are_refused_without_nofollow(self):
        path = self.log(COLD)
        info = os.lstat(path)
        for mode, inode in ((stat.S_IFLNK | 0o777, info.st_ino),
                            (info.st_mode, info.st_ino + 1)):
            # os.stat_result(sequence) drops the Windows-only st_file_attributes field (it
            # reads back as None), so build the named identity explicitly on every host.
            named = SimpleNamespace(st_mode=mode, st_ino=inode, st_dev=info.st_dev,
                                    st_size=info.st_size,
                                    st_file_attributes=getattr(info, 'st_file_attributes', 0))
            with self.subTest(mode=mode, inode=inode):
                with mock.patch.object(checker.os, 'O_NOFOLLOW', 0, create=True):
                    with mock.patch.object(checker.os, 'lstat', return_value=named):
                        self.assertEqual(self.cli('--cold', str(path))[0], 2)

    def test_lstat_failure_releases_the_open_stream(self):
        path = self.log(COLD)
        with mock.patch.object(checker.os, 'lstat', side_effect=PermissionError('denied')):
            self.assertEqual(self.cli('--cold', str(path))[0], 2)

    def test_unexpected_validation_errors_still_release_the_open_stream(self):
        # A non-OSError raised while validating the opened descriptor must not leak it; on
        # Windows a leaked handle also blocks removing the log (WinError 32).
        path = self.log(COLD)
        source = path.open('rb')
        original_fdopen = os.fdopen

        def wrap(descriptor, mode):
            original_fdopen(descriptor, mode).close()
            return source

        with mock.patch.object(checker.os, 'fdopen', side_effect=wrap):
            with mock.patch.object(checker.os, 'lstat', side_effect=RuntimeError('unexpected')):
                with self.assertRaises(RuntimeError):
                    checker.open_input(str(path))
        self.assertTrue(source.closed)

    def test_unknown_identity_and_reparse_points_are_refused(self):
        path = self.log(COLD)
        info = os.stat(path)
        for inode, attributes in ((0, 0), (info.st_ino, stat.FILE_ATTRIBUTE_REPARSE_POINT)):
            metadata = SimpleNamespace(st_mode=info.st_mode, st_ino=inode, st_dev=info.st_dev,
                                       st_size=info.st_size, st_file_attributes=attributes)
            with self.subTest(inode=inode, attributes=attributes):
                with mock.patch.object(checker.os, 'lstat', return_value=metadata):
                    with mock.patch.object(checker.os, 'fstat', return_value=metadata):
                        self.assertEqual(self.cli('--cold', str(path))[0], 2)

    def test_no_arguments_is_invalid(self):
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as raised:
            checker.main([])
        self.assertEqual(raised.exception.code, 2)

    def test_cpp_literal_pins_and_runtime_consumers(self):
        source = (ROOT / 'test/rendering/ProgramBinaryCache_test.cpp').read_text(encoding='utf-8')
        # Collapse adjacent C++ string literals, preserving the full line grammar.
        source = re.sub(r'"\s*\n\s*"', '', source)
        for literal in (ENABLED, DISABLED, UNPROBED):
            self.assertIn('"' + literal + '"', source)
            self.assertEqual(list(checker.parse_summary(literal)), ['state', 'reason', *checker.COUNTERS])
        client = (ROOT / 'src/luminumbra_client/main_client.cpp').read_text(encoding='utf-8')
        self.assertEqual(client.count('Luminumbra::Rendering::LogShaderCacheSummary();'), 1)
        for hook, operation in (('shutdown_renderer', 'render_pipeline_owner->shutdown();'),
                                ('release_tools', 'LogShaderCacheSummary();')):
            body = client.split('factory.' + hook + ' =', 1)[1].split('\n    };', 1)[0]
            self.assertIn(operation, body)
        startup = (ROOT / 'src/luminumbra_client/rendering/rhi/Startup.cpp').read_text(encoding='utf-8')
        teardown = startup.split('void Startup::teardown_client(', 1)[1]
        self.assertLess(teardown.index('m_factory.shutdown_renderer();'),
                        teardown.index('m_factory.release_tools();'))
        # The completion marker is the success-only signal the checker requires. It
        # must be written once, after the final teardown, only for a zero exit code.
        self.assertEqual(client.count('"' + DONE + '"'), 1)
        tail = client.split('teardown_client(mark_shutdown, [&] {', 1)[1]
        self.assertEqual(tail.count('LUMINUMBRA_CORE_INFO("' + DONE + '");'), 1)
        self.assertRegex(tail, r'if \(exit_code == 0\)\s+LUMINUMBRA_CORE_INFO\("'
                         + re.escape(DONE) + r'"\);\s+return exit_code;\n}\s*$')
        self.assertEqual(client.count('teardown_client(mark_shutdown,'), 1)
        shader = (ROOT / 'src/luminumbra_client/rendering/Shader.cpp').read_text(encoding='utf-8')
        shader += (ROOT / 'src/luminumbra_client/rendering/rhi/gl/ProgramBinaryCache.cpp').read_text(encoding='utf-8')
        for token in ('ClassifyUnavailable(', 'NoteSessionAvailable(count)',
                      'NoteSessionUnavailable(reason, last_count)', 'logged.test_and_set(',
                      'LUMINUMBRA_CORE_WARN("[shader-cache] unavailable',
                      'LUMINUMBRA_CORE_INFO("{}", ProgramBinaryCache::FormatSummaryLine('):
            self.assertIn(re.sub(r'\s+', '', token), re.sub(r'\s+', '', shader))
        for reason in ('ZeroLength', 'TooLarge', 'ShortWrite', 'UnlistedFormat', 'WriteFailed', 'Exception'):
            self.assertIn('RecordStoreSkip(BinaryCache::StoreSkipReason::' + reason + ')', shader)
        pure = (ROOT / 'src/luminumbra_client/rendering/ProgramBinaryCache.cpp').read_text(encoding='utf-8')
        self.assertNotIn('core/Log.h', pure)
        self.assertNotIn('glad', pure)


if __name__ == '__main__':
    unittest.main()
