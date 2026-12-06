#!/usr/bin/env python3
"""Judge cold/warm program binary cache evidence from bounded client logs.

Exit codes: 0 pass, 1 fail, 2 invalid input, 3 unevaluated. Each log is limited
to 16 MiB, 100,000 lines and 65,536 characters per line. UTF-8 and BOM-marked
UTF-16 are accepted. Only the last summary record is judged, and only when the
client also logged its successful-run completion marker exactly once after it:
teardown prints the summary on refused or failed runs too. A corrupt run (a cache
with a deliberately damaged entry) must refuse at least one entry and store its
rebuild; otherwise it fails.
"""
import argparse
import codecs
from contextlib import nullcontext
import json
import os
from pathlib import Path
import re
import stat
import sys

SCHEMA = 'luminumbra.shader_cache_evidence.v1'
MAX_FILE_BYTES = 16 * 1024 * 1024
MAX_RECORDS = 100_000
MAX_LINE_CHARS = 65_536
MAX_ERROR_CHARS = 300
MAX_COUNTER = (1 << 64) - 1
REASONS = ('missing_entry_points', 'switch_off', 'no_gl_strings',
           'format_count_out_of_range', 'no_cache_directory', 'exception')
SKIPS = ('zero_length', 'too_large', 'short_write', 'unlisted_format',
         'write_failed', 'exception')
COUNTERS = ('formats', 'hits', 'misses', 'rejects', 'stores',
            *(f'skip_{token}' for token in SKIPS))
MARKER = '[shader-cache] summary'
SUMMARY = re.compile(
    re.escape(MARKER) + r' state=(enabled|disabled|unprobed) reason=([a-z_]+)'
    + ''.join(r' ' + key + r'=([0-9]{1,20})' for key in COUNTERS))
# Logged by the client only on its successful exit path, after the teardown summary.
COMPLETE_MARKER = '[shader-cache] run complete'
COMPLETE = re.compile(re.escape(COMPLETE_MARKER) + r' exit_code=0')
EXIT_CODES = {'pass': 0, 'fail': 1, 'unevaluated': 3}


class InputError(Exception):
    """Unreadable or invalid log; reported with exit code 2."""


def open_input(path, limit=None):
    """Read only one opened, verified regular descriptor, never reopen by path."""
    if limit is None:
        limit = MAX_FILE_BYTES
    try:
        # Nonblocking prevents a FIFO from hanging before descriptor validation.
        flags = (os.O_RDONLY | getattr(os, 'O_BINARY', 0)
                 | getattr(os, 'O_NOFOLLOW', 0) | getattr(os, 'O_NONBLOCK', 0))
        descriptor = os.open(path, flags)
        try:
            source = os.fdopen(descriptor, 'rb')
        except BaseException:
            os.close(descriptor)
            raise
        try:
            info = os.fstat(source.fileno())
            # lstat supplies real file identities on Windows too (DirEntry.stat
            # does not), and refuses links where O_NOFOLLOW is unavailable.
            named = os.lstat(path)
            if (not stat.S_ISREG(info.st_mode) or not stat.S_ISREG(named.st_mode)
                    or (getattr(named, 'st_file_attributes', 0) or 0)
                    & stat.FILE_ATTRIBUTE_REPARSE_POINT
                    or not info.st_ino or not named.st_ino
                    or (info.st_dev, info.st_ino) != (named.st_dev, named.st_ino)):
                raise InputError(f'input is not a regular file or changed: {path}')
            if info.st_size > limit:
                raise InputError(f'input exceeds {limit} byte cap: {path}')
        except BaseException:
            # Any validation failure, not only OSError, must release the opened stream.
            source.close()
            raise
        return source
    except (OSError, ValueError) as error:
        raise InputError(f'input unreadable: {path}: {str(error)[:MAX_ERROR_CHARS]}') from error


def read_log(path, *, source=None):
    """Stream bounded UTF-8/UTF-16 lines, optionally from a caller-owned source."""
    try:
        with open_input(path) if source is None else nullcontext(source) as source:
            prefix = source.read(2)
            encoding = ('utf-16' if prefix in (codecs.BOM_UTF16_LE, codecs.BOM_UTF16_BE)
                        else 'utf-8')
            decoder = codecs.getincrementaldecoder(encoding)(errors='strict')
            pending = ''
            total = 0
            block = prefix
            while True:
                total += len(block)
                if total > MAX_FILE_BYTES:
                    raise InputError(f'input exceeds {MAX_FILE_BYTES} byte cap: {path}')
                pending += decoder.decode(block, final=not block)
                while '\n' in pending:
                    line, pending = pending.split('\n', 1)
                    if len(line) > MAX_LINE_CHARS:
                        raise InputError(f'log line exceeds {MAX_LINE_CHARS} character cap: {path}')
                    if '\x00' in line:
                        raise InputError(f'log contains NUL: {path}')
                    yield line.rstrip('\r')
                if len(pending) > MAX_LINE_CHARS:
                    raise InputError(f'log line exceeds {MAX_LINE_CHARS} character cap: {path}')
                if not block:
                    if '\x00' in pending:
                        raise InputError(f'log contains NUL: {path}')
                    if pending:
                        yield pending
                    break
                block = source.read(64 * 1024)
    except (OSError, ValueError, UnicodeError) as error:
        raise InputError(f'log is not valid readable text: {path}: {str(error)[:MAX_ERROR_CHARS]}') from error



def parse_summary(line):
    match = SUMMARY.fullmatch(line)
    if match is None:
        raise InputError('malformed shader-cache summary')
    state, reason = match.group(1, 2)
    if ((state == 'disabled' and reason not in REASONS)
            or (state != 'disabled' and reason != 'none')):
        raise InputError('invalid shader-cache summary reason for state')
    numbers = tuple(int(value) for value in match.groups()[2:])
    if any(value > MAX_COUNTER for value in numbers):
        raise InputError('shader-cache counter exceeds unsigned 64-bit range')
    return dict(state=state, reason=reason, **dict(zip(COUNTERS, numbers)))


def evaluate(path, run):
    last = None
    last_line = 0
    completions = []
    for line_number, line in enumerate(read_log(path), 1):
        if line_number > MAX_RECORDS:
            raise InputError(f'log exceeds {MAX_RECORDS} line/record cap')
        position = line.find(MARKER)
        if position >= 0:
            # Keep at most one bounded record. Validate the LAST record only.
            last, last_line = line[position:], line_number
        position = line.find(COMPLETE_MARKER)
        if position >= 0:
            if COMPLETE.fullmatch(line[position:]) is None:
                raise InputError('malformed shader-cache completion marker')
            completions.append(line_number)
    summary = parse_summary(last) if last is not None else None
    if len(completions) > 1:
        raise InputError('shader-cache completion marker appears more than once')
    if summary is not None and completions and completions[0] < last_line:
        raise InputError('shader-cache completion marker precedes the last summary')
    completed = bool(completions)
    verdict, reason = 'unevaluated', 'summary line missing'
    if summary is not None:
        if summary['state'] != 'enabled':
            reason = f"cache {summary['state']} reason={summary['reason']}; cannot judge {run} run"
        elif not completed:
            reason = f'run completion marker missing; cannot judge {run} run'
        elif run == 'cold' and summary['hits'] > 0:
            verdict, reason = 'fail', 'not a cold run: cache was already populated'
        elif run == 'cold' and summary['stores'] == 0:
            reason = 'cold run stored nothing'
        elif run == 'warm' and summary['rejects'] > 0:
            verdict, reason = 'fail', 'warm run rejected cache entries'
        elif run == 'warm' and summary['hits'] == 0:
            reason = 'warm run has no hits; cannot be called warm'
        elif run == 'corrupt' and summary['rejects'] == 0:
            verdict, reason = 'fail', 'corrupted cache entry was not refused'
        elif run == 'corrupt' and summary['stores'] == 0:
            verdict, reason = 'fail', 'refused cache entry was not rebuilt and stored'
        else:
            verdict, reason = 'pass', f'{run} run cache evidence accepted'
    return dict(run=run, verdict=verdict, reason=reason, completed=completed, counters=summary)


def build_parser():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cold', type=Path, help='Cold client log path')
    parser.add_argument('--warm', type=Path, help='Warm client log path')
    parser.add_argument('--corrupt', type=Path,
                        help='Log of a run over a cache with a corrupted entry')
    parser.add_argument('--json', action='store_true', help='Emit structured JSON')
    return parser


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.cold is None and args.warm is None and args.corrupt is None:
        parser.error('at least one of --cold, --warm or --corrupt is required')
    try:
        results = [evaluate(path, run) for run, path in
                   (('cold', args.cold), ('warm', args.warm), ('corrupt', args.corrupt))
                   if path is not None]
    except InputError as error:
        print(f'check_shader_cache_evidence: {str(error)[:MAX_ERROR_CHARS]}', file=sys.stderr)
        return 2
    # Failures dominate missing evidence; every supplied run must pass for exit 0.
    verdict = ('fail' if any(item['verdict'] == 'fail' for item in results)
               else 'unevaluated' if any(item['verdict'] == 'unevaluated' for item in results)
               else 'pass')
    if args.json:
        print(json.dumps(dict(schema=SCHEMA, verdict=verdict, runs=results), indent=2))
    else:
        for item in results:
            print(f"{item['run']}: {item['verdict']}: {item['reason']} "
                  f"counters={json.dumps(item['counters'], sort_keys=True)}")
    return EXIT_CODES[verdict]


if __name__ == '__main__':
    sys.exit(main())
