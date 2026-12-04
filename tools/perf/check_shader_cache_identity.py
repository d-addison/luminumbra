#!/usr/bin/env python3
"""Judge that cold, warm and corrupted program cache runs render identically.

Input is the evidence directory written by run_shader_cache_identity.py:

    identity.json          manifest (schema luminumbra.shader_cache_identity_capture.v1)
    cold/client.log        client output of each run
    cold/capture.ppm       the fixed capture of each run (binary P6)
    warm/...  corrupt/...

Two claims are judged separately, then combined:

* pixel identity: the warm and corrupt captures equal the cold capture. The default
  is exact byte equality of the pixels. --max-channel-delta and
  --max-differing-fraction document a tolerance for a capture path that is not
  bit-exact; a pixel differs when any channel differs by more than the delta.
  A uniform reference capture (for example a black readback) is unevaluated.
* cache behaviour, judged with check_shader_cache_evidence: the cold run stored
  entries without hits, the warm run hit the cache without rejects, and the corrupt
  run refused at least as many entries as were damaged, stored a rebuild, and left
  none of the damaged files on disk unchanged.

Exit codes: 0 pass, 1 fail, 2 invalid input, 3 unevaluated. Pixel failures and
cache failures both exit 1. When the cache claims cannot be evaluated (for example
a driver with no program binary formats) the verdict is unevaluated even if the
pixels match, because the three runs then compared uncached renders.

The cache outcome is read from the client log summary line. A later change can read
the same counters from the runtime boot metrics record instead; the judgement
below only needs the counter values.
"""
import argparse
import json
import os
from pathlib import Path
import re
import stat
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_shader_cache_evidence as evidence

SCHEMA = 'luminumbra.shader_cache_identity.v1'
CAPTURE_SCHEMA = 'luminumbra.shader_cache_identity_capture.v1'
MANIFEST_NAME = 'identity.json'
RUNS = ('cold', 'warm', 'corrupt')
LOG_NAME = 'client.log'
CAPTURE_NAME = 'capture.ppm'
MAX_MANIFEST_BYTES = 1024 * 1024
MAX_PPM_BYTES = 128 * 1024 * 1024
MAX_DIMENSION = 16384
MAX_ENTRIES = 4096
SHA256 = re.compile(r'[0-9a-f]{64}')
ENTRY_NAME = re.compile(r'[0-9a-f]{64}\.lpb')
EXIT_CODES = {'pass': 0, 'fail': 1, 'unevaluated': 3}


class InputError(Exception):
    """Unreadable or invalid evidence; reported with exit code 2."""


def read_regular(path, limit):
    """Read at most `limit` bytes from one verified regular file, never a link."""
    flags = os.O_RDONLY | getattr(os, 'O_BINARY', 0) | getattr(os, 'O_NOFOLLOW', 0)
    try:
        descriptor = os.open(path, flags)
    except OSError as error:
        raise InputError(f'input unreadable: {path.name}: {str(error)[:200]}') from error
    with os.fdopen(descriptor, 'rb') as source:
        info = os.fstat(source.fileno())
        if not stat.S_ISREG(info.st_mode):
            raise InputError(f'input is not a regular file: {path.name}')
        if info.st_size > limit:
            raise InputError(f'input exceeds {limit} byte cap: {path.name}')
        data = source.read(limit + 1)
    if len(data) > limit:
        raise InputError(f'input exceeds {limit} byte cap: {path.name}')
    return data


def parse_ppm(data, name):
    """Return (width, height, pixel bytes) of a binary P6 image with maxval 255."""
    position = 0

    def token():
        nonlocal position
        while position < len(data):
            if data[position:position + 1] == b'#':
                while position < len(data) and data[position:position + 1] not in b'\r\n':
                    position += 1
            elif data[position:position + 1].isspace():
                position += 1
            else:
                break
        start = position
        while position < len(data) and not data[position:position + 1].isspace():
            position += 1
        return data[start:position]

    if token() != b'P6':
        raise InputError(f'capture is not a binary P6 image: {name}')
    values = []
    for _ in range(3):
        text = token()
        if not re.fullmatch(rb'[0-9]{1,6}', text):
            raise InputError(f'capture header is malformed: {name}')
        values.append(int(text))
    width, height, maxval = values
    if not (1 <= width <= MAX_DIMENSION and 1 <= height <= MAX_DIMENSION) or maxval != 255:
        raise InputError(f'capture dimensions or depth unsupported: {name}')
    position += 1  # exactly one whitespace byte separates the header from the pixels
    pixels = data[position:]
    if len(pixels) != width * height * 3:
        raise InputError(f'capture pixel payload has the wrong length: {name}')
    return width, height, pixels


def compare_pixels(reference, other, max_channel_delta):
    """Compare two equally sized pixel buffers under the declared tolerance."""
    total = len(reference) // 3
    if reference == other:
        return dict(differing_pixels=0, max_channel_delta=0, total_pixels=total, identical=True)
    differing = 0
    worst = 0
    block = 3 * 4096
    for start in range(0, len(reference), block):
        if reference[start:start + block] == other[start:start + block]:
            continue
        for offset in range(start, min(start + block, len(reference)), 3):
            if reference[offset:offset + 3] == other[offset:offset + 3]:
                continue
            delta = max(abs(reference[offset + index] - other[offset + index])
                        for index in range(3))
            worst = max(worst, delta)
            if delta > max_channel_delta:
                differing += 1
    return dict(differing_pixels=differing, max_channel_delta=worst, total_pixels=total,
                identical=False)


def load_manifest(root):
    path = root / MANIFEST_NAME
    try:
        manifest = json.loads(read_regular(path, MAX_MANIFEST_BYTES).decode('utf-8'))
    except (UnicodeError, ValueError) as error:
        raise InputError(f'manifest is not valid JSON: {str(error)[:200]}') from error
    if not isinstance(manifest, dict) or manifest.get('schema') != CAPTURE_SCHEMA:
        raise InputError('manifest schema is not ' + CAPTURE_SCHEMA)
    runs = manifest.get('runs')
    if not isinstance(runs, dict) or set(runs) != set(RUNS):
        raise InputError('manifest must describe exactly the cold, warm and corrupt runs')
    for name in RUNS:
        run = runs[name]
        if (not isinstance(run, dict) or type(run.get('exit_code')) is not int
                or type(run.get('timed_out')) is not bool
                or not isinstance(run.get('command_sha256'), str)
                or not SHA256.fullmatch(run['command_sha256'])):
            raise InputError(f'manifest run record is malformed: {name}')
    corruption = manifest.get('corruption')
    if (not isinstance(corruption, dict) or not isinstance(corruption.get('mode'), str)
            or not isinstance(corruption.get('entries'), list)
            or len(corruption['entries']) > MAX_ENTRIES):
        raise InputError('manifest corruption record is malformed')
    for entry in corruption['entries']:
        if (not isinstance(entry, dict) or not isinstance(entry.get('name'), str)
                or not ENTRY_NAME.fullmatch(entry['name'])
                or not isinstance(entry.get('sha256_corrupted'), str)
                or not SHA256.fullmatch(entry['sha256_corrupted'])
                or entry.get('sha256_after_run') is not None
                and (not isinstance(entry['sha256_after_run'], str)
                     or not SHA256.fullmatch(entry['sha256_after_run']))):
            raise InputError('manifest corruption entry is malformed')
    return manifest


def judge_pixels(root, manifest, max_channel_delta, max_differing_fraction):
    images = {}
    for name in RUNS:
        data = read_regular(root / name / CAPTURE_NAME, MAX_PPM_BYTES)
        images[name] = parse_ppm(data, f'{name}/{CAPTURE_NAME}')
    result = dict(verdict='pass', reason='warm and corrupt captures match the cold capture',
                  tolerance=dict(max_channel_delta=max_channel_delta,
                                 max_differing_fraction=max_differing_fraction),
                  comparisons={})
    failures = []
    for name in RUNS:
        run = manifest['runs'][name]
        if run['exit_code'] != 0 or run['timed_out']:
            failures.append(f'{name} client run did not exit cleanly')
    commands = {manifest['runs'][name]['command_sha256'] for name in RUNS}
    if len(commands) != 1:
        failures.append('runs used different capture commands')
    width, height, reference = images['cold']
    for name in ('warm', 'corrupt'):
        other_width, other_height, pixels = images[name]
        if (other_width, other_height) != (width, height):
            failures.append(f'{name} capture size differs from the cold capture')
            continue
        comparison = compare_pixels(reference, pixels, max_channel_delta)
        comparison['within_tolerance'] = (
            comparison['differing_pixels'] <= max_differing_fraction * comparison['total_pixels'])
        result['comparisons'][name] = comparison
        if not comparison['within_tolerance']:
            failures.append(f"{name} capture differs from the cold capture in "
                            f"{comparison['differing_pixels']} of {comparison['total_pixels']} pixels "
                            f"(max channel delta {comparison['max_channel_delta']})")
    if failures:
        result.update(verdict='fail', reason='; '.join(failures))
    elif reference == reference[:3] * (len(reference) // 3):
        result.update(verdict='unevaluated',
                      reason='cold capture is a single uniform color; identity proves nothing')
    return result


def judge_cache(root, manifest):
    runs = {name: evidence.evaluate(root / name / LOG_NAME, name) for name in RUNS}
    cold, warm = runs['cold'], runs['warm']
    if (warm['verdict'] == 'unevaluated' and warm['completed']
            and warm['counters']['state'] == 'enabled' and warm['counters']['hits'] == 0
            and cold['counters'] is not None and cold['counters']['state'] == 'enabled'
            and cold['counters']['stores'] > 0):
        # The cold run stored programs and the cache works, so a warm run without a
        # single hit missed the cache. That is a failure here, not missing evidence.
        runs['warm'] = dict(warm, verdict='fail',
                            reason='warm run missed the cache although the cold run stored entries')
    corruption = manifest['corruption']
    entries = corruption['entries']
    corrupt = runs['corrupt']
    if corrupt['verdict'] == 'pass':
        counters = corrupt['counters']
        reasons = []
        if not entries:
            reasons.append('the driver damaged no cache entry')
        elif counters['rejects'] < len(entries):
            reasons.append(f"{counters['rejects']} refusals for {len(entries)} damaged entries")
        reused = [entry['name'] for entry in entries
                  if entry.get('sha256_after_run') == entry['sha256_corrupted']]
        if reused:
            reasons.append(f'{len(reused)} damaged entries were left on disk unchanged')
        if reasons:
            corrupt = dict(corrupt, verdict='fail', reason='; '.join(reasons))
            runs['corrupt'] = corrupt
    verdicts = {item['verdict'] for item in runs.values()}
    verdict = ('fail' if 'fail' in verdicts
               else 'unevaluated' if 'unevaluated' in verdicts else 'pass')
    return dict(verdict=verdict, runs=runs, corrupted_entries=len(entries),
                corruption_mode=corruption['mode'])


def judge(root, max_channel_delta=0, max_differing_fraction=0.0):
    manifest = load_manifest(root)
    try:
        pixels = judge_pixels(root, manifest, max_channel_delta, max_differing_fraction)
        cache = judge_cache(root, manifest)
    except evidence.InputError as error:
        raise InputError(str(error)) from error
    verdicts = {pixels['verdict'], cache['verdict']}
    verdict = ('fail' if 'fail' in verdicts
               else 'unevaluated' if 'unevaluated' in verdicts else 'pass')
    return dict(schema=SCHEMA, verdict=verdict, pixel_identity=pixels, cache=cache)


def build_parser():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('evidence_dir', type=Path)
    parser.add_argument('--max-channel-delta', type=int, default=0,
                        help='Largest per-channel difference that still counts as equal')
    parser.add_argument('--max-differing-fraction', type=float, default=0.0,
                        help='Largest fraction of pixels allowed to exceed the channel delta')
    parser.add_argument('--json', action='store_true', help='Emit structured JSON')
    return parser


def main(argv=None):
    args = build_parser().parse_args(argv)
    if (not 0 <= args.max_channel_delta <= 255
            or not 0.0 <= args.max_differing_fraction <= 1.0):
        print('check_shader_cache_identity: tolerance is out of range', file=sys.stderr)
        return 2
    try:
        report = judge(args.evidence_dir, args.max_channel_delta, args.max_differing_fraction)
    except InputError as error:
        print(f'check_shader_cache_identity: {str(error)[:300]}', file=sys.stderr)
        return 2
    if args.json:
        print(json.dumps(report, indent=2, sort_keys=True))
    else:
        print(f"shader cache identity: {report['verdict']}")
        print(f"  pixel identity: {report['pixel_identity']['verdict']}: "
              f"{report['pixel_identity']['reason']}")
        for name, item in report['cache']['runs'].items():
            print(f"  cache {name}: {item['verdict']}: {item['reason']}")
    return EXIT_CODES[report['verdict']]


if __name__ == '__main__':
    sys.exit(main())
