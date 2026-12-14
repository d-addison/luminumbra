#!/usr/bin/env python3
"""Deterministic GPU timing verdict regressions using synthetic CSVs."""

import contextlib
import csv
import io
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_gpu_pass_timing as checker


def csv_text(rows):
    output = io.StringIO(newline='')
    csv.writer(output, lineterminator='\n').writerows(rows)
    return output.getvalue()


def summary_rows(kind='valid'):
    rows = [list(checker.SUMMARY_HEADER)]
    for name in checker.PASS_NAMES:
        if name in checker.UNCOVERED:
            cells = ['0', '0', '0', 'unavailable', 'unavailable']
        elif kind == 'unavailable':
            cells = ['0', '1081', '63', 'unavailable', 'unavailable']
        else:
            cells = ['1078', '3', '63', '0.0000', '0.0000'] if kind == 'zero' else [
                '1078', '3', '63', '1.0000', '2.0000']
        rows.append([name, *cells])
    rows.append(['samples_not_stored', '0', '0', '0', 'unavailable', 'unavailable'])
    return rows


def raw_text(shadow_cells, status='ok'):
    rows = [checker.RAW_HEADER]
    for index, shadow in enumerate(shadow_cells):
        cells = ['not_instrumented' if name in checker.UNCOVERED else 'unavailable'
                 for name in checker.PASS_NAMES]
        cells[0] = shadow
        rows.append([str(index + 1), str(index), status, *cells])
    return csv_text(rows)


class GpuPassTimingCheckerTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.evidence = dict(schema='luminumbra.gpu_pass_timing.v1',
                             gl_renderer=dict(vendor='Intel', renderer='Xe', version='4.5', software=False))
        self.device = self.write('gpu-pass-timing.json', json.dumps(self.evidence))

    def write(self, name, text):
        path = self.root / name
        path.write_bytes(text.encode('utf-8'))
        return path

    def verdict(self, rows=None, raw=None):
        path = self.write('summary.csv', csv_text(summary_rows() if rows is None else rows))
        args = [str(path)]
        if raw is not None:
            args.extend(['--timing-csv', str(self.write('timing.csv', raw))])
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            code = checker.main(args)
        document = json.loads(output.getvalue())
        self.assertEqual(document['schema'], checker.SCHEMA)
        return code, document

    def test_pass_order_matches_shipping_csv(self):
        source = (Path(__file__).resolve().parents[2]
                  / 'src/luminumbra_client/app/RenderMeasurement.h').read_text(encoding='utf-8')
        names = re.search(r'kPassNames\s*=\s*\{(.*?)\};', source, re.S)
        self.assertIsNotNone(names)
        self.assertEqual(tuple(re.findall(r'"([a-z_]+)"', names.group(1))), checker.PASS_NAMES)
        self.assertEqual(len(checker.PASS_NAMES) - len(checker.UNCOVERED), 18)

    def test_run_shaped_zero_summary_is_red_with_both_finding_kinds(self):
        code, document = self.verdict(summary_rows('zero'))
        self.assertEqual(code, 1)
        self.assertEqual(document['verdict'], 'fail')
        self.assertEqual(document['findings'][0], {'code': 'all_measured_passes_zero'})
        self.assertEqual(document['findings'][1:], [
            {'code': 'pass_zero_duration', 'pass': name}
            for name in checker.PASS_NAMES if name not in checker.UNCOVERED])

    def test_requires_hardware_renderer_evidence(self):
        self.evidence['gl_renderer']['software'] = True
        self.device.write_text(json.dumps(self.evidence), encoding='utf-8')
        code, report = self.verdict()
        self.assertEqual(code, 2)
        self.assertIn('software', report['error'])
        self.device.unlink()
        code, report = self.verdict()
        self.assertEqual(code, 2)
        self.assertIn('gl_renderer', report['error'])

    def test_valid_summary_is_quiet(self):
        code, document = self.verdict()
        self.assertEqual(code, 0)
        self.assertEqual(document['findings'], [])

    def test_all_unavailable_is_unevaluated(self):
        code, document = self.verdict(summary_rows('unavailable'))
        self.assertEqual(code, 3)
        self.assertEqual(document['verdict'], 'unevaluated')
        self.assertEqual(document['findings'], [])

    def test_one_zero_pass_only_reports_that_pass(self):
        rows = summary_rows()
        rows[1][4:] = ['0.0000', '0.0000']
        code, document = self.verdict(rows)
        self.assertEqual(code, 1)
        self.assertEqual(document['findings'], [{'code': 'pass_zero_duration', 'pass': 'shadow'}])

    def test_zero_median_with_positive_tail_is_valid(self):
        rows = summary_rows()
        rows[1][4] = '0.0000'
        self.assertEqual(self.verdict(rows)[0], 0)

    def test_malformed_summaries(self):
        for mutation in ('header', 'width', 'unknown', 'duplicate', 'missing', 'order',
                         'negative_count', 'float_count', 'count_overflow', 'missing_p99',
                         'missing_both', 'unexpected_values', 'reversed_percentiles',
                         'negative_duration', 'nan', 'infinity', 'huge_duration', 'bad_count_row',
                         'bad_count_percentiles', 'missing_count_row', 'uncovered_value'):
            rows = summary_rows()
            if mutation == 'header':
                rows[0][0] = 'stage'
            elif mutation == 'width':
                rows[1].pop()
            elif mutation == 'unknown':
                rows[1][0] = 'unknown'
            elif mutation == 'duplicate':
                rows[2][0] = rows[1][0]
            elif mutation == 'missing':
                rows.pop(1)
            elif mutation == 'order':
                rows[1], rows[2] = rows[2], rows[1]
            elif mutation in ('negative_count', 'float_count', 'count_overflow'):
                rows[1][1] = {'negative_count': '-1', 'float_count': '1.0',
                              'count_overflow': str(2**64)}[mutation]
            elif mutation == 'missing_p99':
                rows[1][5] = 'unavailable'
            elif mutation == 'missing_both':
                rows[1][4:] = ['unavailable', 'unavailable']
            elif mutation == 'unexpected_values':
                rows[1][1] = '0'
            elif mutation == 'reversed_percentiles':
                rows[1][4] = '3.0000'
            elif mutation in ('negative_duration', 'nan', 'infinity', 'huge_duration'):
                rows[1][4] = {'negative_duration': '-1', 'nan': 'nan',
                              'infinity': '1e309', 'huge_duration': '1' * 65}[mutation]
            elif mutation == 'bad_count_row':
                rows[-1][2] = '1'
            elif mutation == 'bad_count_percentiles':
                rows[-1][4] = '0'
            elif mutation == 'missing_count_row':
                rows.pop()
            elif mutation == 'uncovered_value':
                rows[17][1:] = ['1', '0', '0', '1', '1']
            with self.subTest(mutation=mutation):
                self.assertEqual(self.verdict(rows)[0], 2)

    def test_raw_zero_mixed_unavailable_and_non_ok(self):
        for cells, status, expected in ((['0.0000', '0'], 'ok', 1),
                                        (['0.0000', '1.0000'], 'ok', 0),
                                        (['unavailable'], 'ok', 0),
                                        (['not_run'], 'ok', 0),
                                        (['unavailable'], 'dropped', 0),
                                        (['unavailable'], 'unsupported', 0)):
            with self.subTest(cells=cells, status=status):
                code, document = self.verdict(raw=raw_text(cells, status))
                self.assertEqual(code, expected)
                self.assertEqual(document['findings'], [
                    {'code': 'pass_zero_in_every_frame', 'pass': 'shadow'}] if expected else [])

    def engine_raw_row(self, status, frame=1, **overrides):
        # Mirrors write_gpu_pass_timing_csv_row: uncovered passes are not_instrumented and
        # every covered pass of a non-ok row is unavailable.
        cells = {name: 'not_instrumented' if name in checker.UNCOVERED else 'unavailable'
                 for name in checker.PASS_NAMES}
        cells.update(overrides)
        return [str(frame), str(frame - 1), status, *(cells[name] for name in checker.PASS_NAMES)]

    def invalid_raw(self, rows):
        code, document = self.verdict(raw=csv_text([checker.RAW_HEADER, *rows]))
        self.assertEqual(code, 2)
        self.assertEqual(document['verdict'], 'invalid')
        return document['error']

    def test_raw_numeric_cells_in_dropped_and_unsupported_rows_are_invalid(self):
        valid = self.engine_raw_row('ok', 1, shadow='1.0000')
        for status in ('dropped', 'unsupported'):
            for cell in ('0', '0.0000', '1.0000'):
                with self.subTest(status=status, cell=cell):
                    bad = self.engine_raw_row(status, 2, shadow=cell, gbuffer=cell)
                    self.assertEqual(self.invalid_raw([valid, bad]),
                                     'numeric timing in a ' + status + ' row')
                    self.assertEqual(self.invalid_raw([bad, valid]),
                                     'numeric timing in a ' + status + ' row')

    def test_raw_numeric_cell_in_uncovered_column_is_invalid(self):
        valid = self.engine_raw_row('ok', 1, shadow='1.0000')
        for name in sorted(checker.UNCOVERED):
            for cell in ('0', '0.0000', '1.0000'):
                with self.subTest(name=name, cell=cell):
                    bad = self.engine_raw_row('ok', 2, shadow='1.0000', **{name: cell})
                    self.assertEqual(self.invalid_raw([valid, bad]),
                                     'numeric timing in uninstrumented pass ' + name)

    def test_raw_engine_shaped_non_ok_rows_are_accepted(self):
        rows = [self.engine_raw_row('ok', 1, shadow='1.0000', gbuffer='0.5000', ssao='not_run'),
                self.engine_raw_row('dropped', 2),
                self.engine_raw_row('unsupported', 3),
                self.engine_raw_row('ok', 4, shadow='2.0000', gbuffer='0.2500')]
        code, document = self.verdict(raw=csv_text([checker.RAW_HEADER, *rows]))
        self.assertEqual((code, document['verdict'], document['findings']), (0, 'pass', []))
        only_non_ok = [self.engine_raw_row('dropped', 1), self.engine_raw_row('unsupported', 2)]
        self.assertEqual(self.verdict(raw=csv_text([checker.RAW_HEADER, *only_non_ok]))[0], 0)

    def test_raw_failure_takes_precedence_over_no_summary_values(self):
        self.assertEqual(self.verdict(summary_rows('unavailable'), raw_text(['0']))[0], 1)

    def test_raw_invalid_inputs(self):
        valid = raw_text(['1.0000'])
        for raw in (valid.replace('frame,', 'label,', 1), valid.replace(',ok,', ',unknown,'),
                    valid.replace('1.0000', 'invalid'), valid.replace('1.0000', '-1'),
                    valid.replace('1.0000', 'inf'), valid.replace('1,0,ok', '-1,0,ok'),
                    valid.replace(',unavailable', '', 1)):
            with self.subTest(raw=raw):
                self.assertEqual(self.verdict(raw=raw)[0], 2)

    def test_bounded_regular_file_input_and_text_refusals(self):
        for payload in (b'', b'\xff', b'\x00', b'"unterminated'):
            path = self.root / 'invalid.csv'
            path.write_bytes(payload)
            with self.subTest(payload=payload), self.assertRaises(checker.InputError):
                checker.check_summary(path)
        for path in (self.root / 'missing.csv', self.root):
            with self.subTest(path=path), self.assertRaises(checker.InputError):
                checker.check_summary(path)
        path = self.write('bounded.csv', csv_text(summary_rows()))
        with mock.patch.object(checker, 'MAX_FILE_BYTES', 10), self.assertRaises(checker.InputError):
            checker.check_summary(path)
        with mock.patch.object(checker, 'MAX_ROWS', 1), self.assertRaises(checker.InputError):
            checker.check_summary(path)
        # A growing file cannot bypass the read cap even with an earlier short fstat size.
        with mock.patch.object(checker.os, 'fstat', return_value=os.stat_result(
                (0o100600, 0, 0, 1, 0, 0, 0, 0, 0, 0))), \
                mock.patch.object(checker, 'MAX_FILE_BYTES', 10), \
                self.assertRaises(checker.InputError):
            checker.check_summary(path)
        if hasattr(os, 'mkfifo'):
            fifo = self.root / 'input.fifo'
            os.mkfifo(fifo)
            with self.assertRaises(checker.InputError):
                checker.check_summary(fifo)

    def test_crlf_and_header_only_raw_are_valid(self):
        path = self.write('crlf.csv', csv_text(summary_rows()).replace('\n', '\r\n'))
        measured, findings = checker.check_summary(path)
        self.assertEqual(len(measured), 18)
        self.assertEqual(findings, [])
        self.assertEqual(self.verdict(raw=csv_text([checker.RAW_HEADER]))[0], 0)

    def test_cli_exit_codes_in_isolated_subprocesses(self):
        for kind, expected in (('valid', 0), ('zero', 1), ('invalid', 2), ('unavailable', 3)):
            rows = summary_rows(kind)
            if kind == 'invalid':
                rows[0][0] = 'invalid'
            path = self.write('cli.csv', csv_text(rows))
            result = subprocess.run([sys.executable, '-I', '-B', checker.__file__, str(path)],
                                    capture_output=True, text=True, check=False)
            with self.subTest(kind=kind):
                self.assertEqual(result.returncode, expected, result.stderr)
                self.assertEqual(json.loads(result.stdout)['schema'], checker.SCHEMA)
        raw = self.write('raw.csv', raw_text(['0.0000']))
        path = self.write('cli.csv', csv_text(summary_rows()))
        result = subprocess.run([sys.executable, '-I', '-B', checker.__file__, str(path),
                                 '--timing-csv', str(raw)], capture_output=True, text=True, check=False)
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertEqual(json.loads(result.stdout)['findings'][0]['code'], 'pass_zero_in_every_frame')


if __name__ == '__main__':
    unittest.main()
