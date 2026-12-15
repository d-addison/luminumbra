#!/usr/bin/env python3
"""Judge that cold, warm and corrupted program cache runs render identically.

Input is the evidence directory written by run_shader_cache_identity.py:

    identity.json          manifest (schema luminumbra.shader_cache_identity_capture.v2)
    cold/client.log        client output of each run
    cold/capture.ppm       the fixed capture of each run (binary P6)
    cold/benchmark.json    the client's own render benchmark record of each run
    warm/...  corrupt/...

Three claims are judged, then combined:

* pinned workload: presentation time and simulation must run on fixed ticks, not
  on elapsed wall time. The foliage shaders consume presentation time for sway, so
  runs that start up in different amounts of wall time render different pixels even
  with a healthy cache. Only the render benchmark v4 scripted workload pins both
  clocks (a fixed tick per warmup and measured frame, then the final script tick for
  the screenshot frame). Every run's benchmark.json must therefore be a
  luminumbra.render_benchmark.v4 record of the same scripted workload (the script
  text must hash to the digest in the manifest) that completed every script tick.
  A v2 or v3 capture, a missing or different script, or an incomplete script is a
  failure, never a pass. The three adapters must also be identical, and
  --qualified-renderer requires an exact GL_RENDERER.

* pixel identity: the warm and corrupt captures equal the cold capture. The default
  is exact byte equality of the pixels. --max-channel-delta and
  --max-differing-fraction document a tolerance for a capture path that is not
  bit-exact; a pixel differs when any channel differs by more than the delta.
  A uniform reference capture (for example a black readback) is unevaluated.
* cache behaviour, judged with check_shader_cache_evidence: the cold run stored
  entries without hits, the warm run hit the cache without rejects, and the corrupt
  run refused at least as many entries as were damaged, stored at least as many
  rebuilds, and replaced every damaged file on disk with a valid entry (a deleted,
  unchanged or still invalid file fails).

Exit codes: 0 pass, 1 fail, 2 invalid input, 3 unevaluated. Pixel failures and
cache failures both exit 1. When the cache claims cannot be evaluated (for example
a driver with no program binary formats) the verdict is unevaluated even if the
pixels match, because the three runs then compared uncached renders.

The cache outcome is read from the client log summary line. A later change can read
the same counters from the runtime boot metrics record instead; the judgement
below only needs the counter values.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_shader_cache_evidence as evidence
from gl_renderer import is_mesa_d3d12_renderer

SCHEMA = 'luminumbra.shader_cache_identity.v1'
CAPTURE_SCHEMA = 'luminumbra.shader_cache_identity_capture.v2'
BENCHMARK_SCHEMA = 'luminumbra.render_benchmark.v4'
BENCHMARK_NAME = 'benchmark.json'
WORKLOAD_KINDS = ('cave', 'edit', 'region_crossing', 'save_load', 'menu_entry')
MANIFEST_NAME = 'identity.json'
RUNS = ('cold', 'warm', 'corrupt')
LOG_NAME = 'client.log'
CAPTURE_NAME = 'capture.ppm'
MAX_MANIFEST_BYTES = 1024 * 1024
MAX_PPM_BYTES = 128 * 1024 * 1024
MAX_BENCHMARK_BYTES = 32 * 1024 * 1024
MAX_DIMENSION = 16384
MAX_ENTRIES = 4096
SHA256 = re.compile(r'[0-9a-f]{64}')
ENTRY_NAME = re.compile(r'[0-9a-f]{64}\.lpb')
ENTRY_SUFFIX = '.lpb'
HEADER_BYTES = 84  # ProgramBinaryCache header: magic, version, key, format, length, sha256
CHECKSUM_OFFSET = 52
KEY_OFFSET = 8
FORMAT_VERSION = 1  # ProgramBinaryCache kFormatVersion
MAX_PAYLOAD_BYTES = 32 * 1024 * 1024  # ProgramBinaryCache kMaxEntryPayloadBytes
MAX_ENTRY_BYTES = HEADER_BYTES + MAX_PAYLOAD_BYTES
EXIT_CODES = {'pass': 0, 'fail': 1, 'unevaluated': 3}


class InputError(Exception):
    """Unreadable or invalid evidence; reported with exit code 2."""


def read_regular(path, limit):
    """Read at most `limit` bytes from one verified regular file, never a link."""
    try:
        with evidence.open_input(path, limit) as source:
            info = os.fstat(source.fileno())
            data = source.read(limit + 1)
        if len(data) > limit:
            raise InputError(f'input exceeds {limit} byte cap: {path.name}')
        if len(data) != info.st_size:
            raise InputError(f'input size changed while reading: {path.name}')
    except evidence.InputError as error:
        raise InputError(str(error)) from error.__cause__
    except OSError as error:
        raise InputError(f'input unreadable: {path.name}: {str(error)[:200]}') from error
    return data


def entry_is_valid(name, data):
    """Whether `data` decodes as the entry the cache would load for file `name`.

    Mirrors ProgramBinaryCache decoding except for the driver binary format, which only
    the driver can judge: magic, version, the key stored in the header equal to the file
    name, a nonzero bounded payload length matching the file, and the payload checksum.
    """
    if len(data) <= HEADER_BYTES or data[:4] != b'LPBC':
        return False
    if int.from_bytes(data[4:8], 'little') != FORMAT_VERSION:
        return False
    if name != data[KEY_OFFSET:KEY_OFFSET + 32].hex() + ENTRY_SUFFIX:
        return False
    length = int.from_bytes(data[44:52], 'little')
    if length == 0 or length > MAX_PAYLOAD_BYTES or length != len(data) - HEADER_BYTES:
        return False
    return hashlib.sha256(data[HEADER_BYTES:]).digest() == data[CHECKSUM_OFFSET:HEADER_BYTES]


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
    # PPM allows exactly one whitespace byte between maxval and the pixels. Pixel bytes
    # may themselves look like whitespace, so the separator is never skipped greedily.
    # A file that went through a text-mode copy carries CR LF there instead; that is
    # accepted only when the length shows it: with the single-byte reading the payload
    # is the wrong size and with the CR LF reading it is exactly width * height * 3.
    expected = width * height * 3
    separator = 1
    if (len(data) - position - 1 != expected and data[position:position + 2] == b'\r\n'
            and len(data) - position - 2 == expected):
        separator = 2
    pixels = data[position + separator:]
    if len(pixels) != expected:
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
    workload = manifest.get('workload')
    if (not isinstance(workload, dict) or not isinstance(workload.get('benchmark_schema'), str)
            or not isinstance(workload.get('kind'), str)
            or not isinstance(workload.get('traversal_sha256'), str)
            or not SHA256.fullmatch(workload['traversal_sha256'])
            or type(workload.get('expected_ticks')) is not int or workload['expected_ticks'] < 1):
        raise InputError('manifest workload record is malformed')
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
                or type(entry.get('valid_after_run')) is not bool
                or 'sha256_after_run' not in entry
                or entry.get('sha256_after_run') is not None
                and (not isinstance(entry['sha256_after_run'], str)
                     or not SHA256.fullmatch(entry['sha256_after_run']))):
            raise InputError('manifest corruption entry is malformed')
    return manifest


def load_benchmark(root, name):
    path = root / name / BENCHMARK_NAME
    try:
        record = json.loads(read_regular(path, MAX_BENCHMARK_BYTES).decode('utf-8'))
    except (UnicodeError, ValueError) as error:
        raise InputError(f'benchmark record is not valid JSON: {name}: {str(error)[:200]}') from error
    if not isinstance(record, dict):
        raise InputError(f'benchmark record is not an object: {name}')
    return record


def software_renderer(renderer):
    """Exclude software adapters and Mesa D3D12 from native qualification."""
    folded = renderer.casefold()
    return is_mesa_d3d12_renderer(renderer) or any(
        name in folded for name in
        ('llvmpipe', 'softpipe', 'swiftshader', 'microsoft basic render', 'lavapipe',
         'gdi generic'))


def judge_workload(root, manifest, qualified_renderer):
    """Failures that show a run was not the pinned, tick-driven scripted workload.

    The client's own benchmark record is the evidence, not the command line the driver
    claims to have used: a v2 record has no scripted workload and runs presentation
    time and simulation on elapsed wall time.
    """
    claimed = manifest['workload']
    failures = []
    if claimed['benchmark_schema'] != BENCHMARK_SCHEMA:
        failures.append(f"manifest workload schema is {claimed['benchmark_schema']}, "
                        f'not {BENCHMARK_SCHEMA}')
    if claimed['kind'] not in WORKLOAD_KINDS:
        failures.append(f"manifest workload kind {claimed['kind']} is not a scripted workload")
    adapters = {}
    for name in RUNS:
        record = load_benchmark(root, name)
        problems = []
        if record.get('schema') != BENCHMARK_SCHEMA:
            problems.append(f"schema is {record.get('schema')!r}, not {BENCHMARK_SCHEMA}: "
                            'time was not pinned to fixed ticks')
        workload = record.get('workload')
        if not isinstance(workload, dict):
            problems.append('no workload record')
        else:
            script = workload.get('script')
            if workload.get('kind') != claimed['kind']:
                problems.append(f"workload kind is {workload.get('kind')!r}, "
                                f"not {claimed['kind']!r}")
            if (not isinstance(script, str)
                    or hashlib.sha256(script.encode('utf-8')).hexdigest()
                    != claimed['traversal_sha256']):
                problems.append('workload script is missing or is not the recorded script')
            expected = workload.get('expected_ticks')
            actual = workload.get('actual_ticks')
            if (type(expected) is not int or expected != claimed['expected_ticks']
                    or type(actual) is not int or actual != expected):
                problems.append(f'script ticks incomplete or changed (expected {expected!r}, '
                                f'ran {actual!r}, recorded {claimed["expected_ticks"]})')
        adapter = record.get('adapter')
        if (not isinstance(adapter, dict)
                or any(not isinstance(adapter.get(field), str) or not adapter[field].strip()
                       for field in ('vendor', 'renderer', 'version'))):
            problems.append('adapter must identify nonempty vendor, renderer and version strings')
            adapter = None
        adapters[name] = adapter
        for problem in problems:
            failures.append(f'{name} run: {problem}')
    if len({json.dumps(item, sort_keys=True) for item in adapters.values()}) != 1:
        failures.append('runs used different adapters')
    adapter = adapters['cold']
    renderer = adapter.get('renderer') if adapter else None
    if qualified_renderer is not None and renderer != qualified_renderer:
        failures.append(f'renderer {renderer!r} is not the qualified renderer '
                        f'{qualified_renderer!r}')
    renderer_matches = qualified_renderer is not None and renderer == qualified_renderer
    return dict(failures=failures, adapter=adapter, kind=claimed['kind'],
                expected_ticks=claimed['expected_ticks'],
                traversal_sha256=claimed['traversal_sha256'],
                qualified_renderer=qualified_renderer,
                renderer_matches=renderer_matches,
                qualified=renderer_matches and not failures and not software_renderer(renderer))


def judge_pixels(root, manifest, max_channel_delta, max_differing_fraction,
                 qualified_renderer=None):
    images = {}
    for name in RUNS:
        data = read_regular(root / name / CAPTURE_NAME, MAX_PPM_BYTES)
        images[name] = parse_ppm(data, f'{name}/{CAPTURE_NAME}')
    result = dict(verdict='pass', reason='warm and corrupt captures match the cold capture',
                  tolerance=dict(max_channel_delta=max_channel_delta,
                                 max_differing_fraction=max_differing_fraction),
                  comparisons={})
    workload = judge_workload(root, manifest, qualified_renderer)
    result['workload'] = {key: value for key, value in workload.items() if key != 'failures'}
    failures = list(workload['failures'])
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
            and warm['counters'] is not None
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
    reasons = []
    if corrupt['verdict'] == 'pass':
        counters = corrupt['counters']
        if not entries:
            reasons.append('the driver damaged no cache entry')
        else:
            if counters['rejects'] < len(entries):
                reasons.append(f"{counters['rejects']} refusals for {len(entries)} damaged entries")
            if counters['stores'] < len(entries):
                # One rebuild store cannot stand in for several damaged entries.
                reasons.append(f"{counters['stores']} rebuild stores for "
                               f'{len(entries)} damaged entries')
    # Each damaged file must exist after the run, differ from the damaged bytes and
    # be a valid entry. A file that was deleted, left as damaged, or replaced by
    # other invalid bytes was not rebuilt, whatever the counters say.
    removed = [entry for entry in entries if entry.get('sha256_after_run') is None]
    reused = [entry for entry in entries
              if entry.get('sha256_after_run') == entry['sha256_corrupted']]
    invalid = [entry for entry in entries
               if entry.get('sha256_after_run') not in (None, entry['sha256_corrupted'])
               and not entry['valid_after_run']]
    if removed:
        reasons.append(f'{len(removed)} damaged entries were removed and not rebuilt')
    if reused:
        reasons.append(f'{len(reused)} damaged entries were left on disk unchanged')
    if invalid:
        reasons.append(f'{len(invalid)} damaged entries were replaced by an invalid entry')
    for entry in entries:
        try:
            data = read_regular(root / 'cache' / entry['name'], MAX_ENTRY_BYTES)
        except InputError as error:
            reasons.append(f"cache entry {entry['name']}: {error}")
            continue
        if hashlib.sha256(data).hexdigest() != entry['sha256_after_run']:
            reasons.append(f"cache entry {entry['name']}: on-disk hash differs from recorded rebuild")
        if not entry_is_valid(entry['name'], data):
            reasons.append(f"cache entry {entry['name']}: on-disk entry is invalid")
    if reasons:
        if corrupt['verdict'] != 'pass':
            reasons.insert(0, corrupt['reason'])
        runs['corrupt'] = dict(corrupt, verdict='fail', reason='; '.join(reasons))
    verdicts = {item['verdict'] for item in runs.values()}
    verdict = ('fail' if 'fail' in verdicts
               else 'unevaluated' if 'unevaluated' in verdicts else 'pass')
    return dict(verdict=verdict, runs=runs, corrupted_entries=len(entries),
                corruption_mode=corruption['mode'])


def judge(root, max_channel_delta=0, max_differing_fraction=0.0, qualified_renderer=None):
    manifest = load_manifest(root)
    try:
        pixels = judge_pixels(root, manifest, max_channel_delta, max_differing_fraction,
                              qualified_renderer)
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
    parser.add_argument('--qualified-renderer',
                        help='Exact GL_RENDERER the runs must report (native qualification)')
    parser.add_argument('--json', action='store_true', help='Emit structured JSON')
    return parser


def main(argv=None):
    args = build_parser().parse_args(argv)
    if (not 0 <= args.max_channel_delta <= 255
            or not 0.0 <= args.max_differing_fraction <= 1.0):
        print('check_shader_cache_identity: tolerance is out of range', file=sys.stderr)
        return 2
    try:
        report = judge(args.evidence_dir, args.max_channel_delta, args.max_differing_fraction,
                       args.qualified_renderer)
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
