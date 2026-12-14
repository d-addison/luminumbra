#!/usr/bin/env python3
"""Validate per-pass GPU timing CSV evidence (stdlib only).

Exit codes: 0 pass, 1 zero-duration measurements, 2 invalid input,
3 unevaluated (no measured passes). Each input is bounded to 16 MiB and
100,000 data rows. Verdicts are JSON on stdout, including invalid input.
"""

import argparse
import csv
import io
import json
import math
import os
from pathlib import Path
import re
import stat
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from fixture_paths import read_text
from gl_renderer import require_hardware_gl_renderer

SCHEMA = 'luminumbra.gpu_pass_timing_verdict.v1'
PASS_NAMES = (
    'shadow', 'gbuffer', 'ssao', 'ssao_blur', 'lighting', 'water',
    'skybox', 'particle', 'foliage', 'aerial', 'final_blit',
    'depth_blit_to_lighting', 'opaque_snapshot', 'froxel_inject',
    'froxel_integrate', 'taau_resolve', 'foliage_count', 'foliage_prefix',
    'foliage_emit', 'cloud_dome', 'cloud_composite',
)
UNCOVERED = frozenset(('foliage_count', 'foliage_prefix', 'foliage_emit'))
SUMMARY_HEADER = ('pass', 'frames_with_value', 'frames_unavailable',
                  'frames_not_run', 'p50_ms', 'p99_ms')
RAW_HEADER = ('frame', 'sequence', 'status', *PASS_NAMES)
MAX_FILE_BYTES = 16 * 1024 * 1024
MAX_ROWS = 100_000
MAX_UINT64 = 2**64 - 1
NUMBER = re.compile(r'[+-]?(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)(?:[eE][+-]?[0-9]+)?')
EXIT_CODES = {'pass': 0, 'fail': 1, 'invalid': 2, 'unevaluated': 3}


class InputError(Exception):
    """Malformed or unreadable evidence."""


def read_csv(path, header):
    """Open once, verify that descriptor, then read at most the byte cap plus one."""
    try:
        flags = (os.O_RDONLY | getattr(os, 'O_BINARY', 0)
                 | getattr(os, 'O_NONBLOCK', 0) | getattr(os, 'O_NOFOLLOW', 0))
        descriptor = os.open(path, flags)
        try:
            source = os.fdopen(descriptor, 'rb')
        except BaseException:
            os.close(descriptor)
            raise
        with source:
            info = os.fstat(source.fileno())
            if not stat.S_ISREG(info.st_mode):
                raise InputError('input must be a regular file')
            if info.st_size > MAX_FILE_BYTES:
                raise InputError('input exceeds byte cap')
            payload = source.read(MAX_FILE_BYTES + 1)
        if len(payload) > MAX_FILE_BYTES:
            raise InputError('input exceeds byte cap')
        text = payload.decode('utf-8')
        if '\x00' in text:
            raise InputError('input contains NUL')
        reader = csv.reader(io.StringIO(text, newline=''), strict=True)
        if tuple(next(reader, ())) != header:
            raise InputError('invalid CSV header')
        for index, row in enumerate(reader):
            if index >= MAX_ROWS:
                raise InputError('input exceeds row cap')
            if len(row) != len(header):
                raise InputError('invalid CSV row width')
            yield row
    except (OSError, ValueError, UnicodeError, csv.Error) as error:
        raise InputError('input is not readable CSV: ' + str(error)[:300]) from error


def count(text):
    if not re.fullmatch(r'[0-9]{1,20}', text):
        raise InputError('counts must be unsigned integers')
    value = int(text)
    if value > MAX_UINT64:
        raise InputError('count exceeds uint64 range')
    return value


def duration(text):
    if len(text) > 64 or not NUMBER.fullmatch(text):
        raise InputError('duration must be a finite nonnegative number')
    value = float(text)
    if not math.isfinite(value) or value < 0:
        raise InputError('duration must be a finite nonnegative number')
    return value


def check_summary(path):
    measured = []
    zero_passes = []
    names = []
    for row in read_csv(path, SUMMARY_HEADER):
        name = row[0]
        if name in names or name not in (*PASS_NAMES, 'samples_not_stored'):
            raise InputError('unknown or duplicate summary pass')
        names.append(name)
        values, unavailable, not_run = (count(cell) for cell in row[1:4])
        if name == 'samples_not_stored':
            if unavailable or not_run or row[4:] != ['unavailable', 'unavailable']:
                raise InputError('invalid samples_not_stored row')
            continue
        if values == 0:
            if row[4:] != ['unavailable', 'unavailable']:
                raise InputError('unmeasured pass must have unavailable percentiles')
            continue
        p50, p99 = (duration(cell) for cell in row[4:])
        if p50 > p99:
            raise InputError('p50 exceeds p99')
        if name in UNCOVERED:
            raise InputError('uninstrumented pass has measured values')
        measured.append(name)
        if p50 == 0.0 and p99 == 0.0:
            zero_passes.append(name)
    if names != [*PASS_NAMES, 'samples_not_stored']:
        raise InputError('summary must contain every pass in order and the final count row')
    findings = []
    if measured and len(zero_passes) == len(measured):
        findings.append({'code': 'all_measured_passes_zero'})
    findings.extend({'code': 'pass_zero_duration', 'pass': name} for name in zero_passes)
    return measured, findings


def check_raw(path):
    numeric = dict.fromkeys(PASS_NAMES, False)
    positive = dict.fromkeys(PASS_NAMES, False)
    for row in read_csv(path, RAW_HEADER):
        count(row[0])
        count(row[1])
        if row[2] not in ('ok', 'dropped', 'unsupported'):
            raise InputError('invalid timing status')
        for name, cell in zip(PASS_NAMES, row[3:]):
            if cell in ('unavailable', 'not_run', 'not_instrumented'):
                continue
            value = duration(cell)
            if row[2] != 'ok':
                raise InputError('numeric timing in a ' + row[2] + ' row')
            if name in UNCOVERED:
                raise InputError('numeric timing in uninstrumented pass ' + name)
            numeric[name] = True
            positive[name] |= value > 0.0
    return [{'code': 'pass_zero_in_every_frame', 'pass': name}
            for name in PASS_NAMES if numeric[name] and not positive[name]]


def read_renderer(csv_path):
    path = csv_path.with_name('gpu-pass-timing.json')
    try:
        evidence = json.loads(read_text(path.parent, path, limit=32 * 1024))
        renderer = require_hardware_gl_renderer(evidence)
        if evidence.get('schema') != 'luminumbra.gpu_pass_timing.v1':
            raise ValueError('unsupported GPU pass timing schema')
        return renderer
    except (OSError, ValueError, RecursionError) as error:
        raise InputError(f'cannot validate gl_renderer in {path.name}: {error}') from error


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('summary_csv', type=Path)
    parser.add_argument('--timing-csv', type=Path)
    args = parser.parse_args(argv)
    try:
        renderer = read_renderer(args.summary_csv)
        measured, findings = check_summary(args.summary_csv)
        if args.timing_csv is not None:
            if args.timing_csv.parent != args.summary_csv.parent and read_renderer(args.timing_csv) != renderer:
                raise InputError('GPU timing CSV gl_renderer differs from summary')
            findings.extend(check_raw(args.timing_csv))
        verdict = 'fail' if findings else ('pass' if measured else 'unevaluated')
        result = dict(schema=SCHEMA, verdict=verdict, gl_renderer=renderer,
                      measured_passes=measured, findings=findings)
    except InputError as error:
        result = dict(schema=SCHEMA, verdict='invalid', findings=[], error=str(error))
    print(json.dumps(result, allow_nan=False))
    return EXIT_CODES[result['verdict']]


if __name__ == '__main__':
    sys.exit(main())
