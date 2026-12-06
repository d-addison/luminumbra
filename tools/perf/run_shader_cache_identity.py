#!/usr/bin/env python3
"""Run one fixed capture cold, warm and over a corrupted program cache.

The same capture command runs three times against one cache directory:

1. cold: the directory is empty; every program is compiled and stored.
2. warm: the populated directory; programs load from their cached binaries.
3. corrupt: this driver first damages cache entries on disk (largest entries
   first), then runs again; each damaged entry must be refused, recompiled from
   source and stored again.

All three runs must render the same pixels. They only can if presentation time and
simulation are pinned to the same ticks: the foliage shaders consume presentation
time for sway, so a run on elapsed wall time renders different pixels after a
different startup time even with a healthy cache. Every run therefore uses the
render benchmark v4 scripted workload (--render-benchmark-schema v4 with
--traversal), which holds presentation time at tick zero during startup, advances
it one fixed tick per warmup and measured frame, and holds the final script tick for
the screenshot frame. The script is copied into the evidence directory and its
digest is recorded; the checker requires each run's own benchmark record to show the
same v4 script ran to its last tick. The default script (edit.traversal) holds the
camera still for its whole length; the script owns the world preset and the camera,
so there are no camera or preset options here.
 The evidence directory written here is
judged by check_shader_cache_identity.py, which this driver runs at the end unless
--no-check is given. Where the driver reports no program binary formats the cache
claims are unevaluated, never passed, while pixel identity is still checked.

Every client command carries --hidden-window and --no-audio. --dry-run prints the
planned environment and commands (and the corruption step) without creating files
or starting any process. Run it on the lane that owns the GPU being judged: a
software or translation-layer driver without program binary formats can only
produce unevaluated cache claims.

Corruption modes:
  flip      flip one payload byte; the stored checksum no longer matches.
  truncate  cut the entry to half its length; the length field no longer matches.
  garbage   replace the payload with deterministic bytes and recompute the stored
            checksum, so only the driver's link check can refuse the entry. Some
            drivers misbehave when handed garbage binaries; use deliberately.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import stat
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_shader_cache_identity as identity

HEADER_BYTES = identity.HEADER_BYTES
CHECKSUM_OFFSET = identity.CHECKSUM_OFFSET
MODES = ('flip', 'truncate', 'garbage')
ENTRY_SUFFIX = identity.ENTRY_SUFFIX
DEFAULT_TIMEOUT_SECONDS = 900
MAX_PAYLOAD_BYTES = identity.MAX_PAYLOAD_BYTES
DEFAULT_TRAVERSAL = Path(__file__).resolve().parent / 'fixtures' / 'edit.traversal'
TRAVERSAL_NAME = 'workload.traversal'
BENCHMARK_SCHEMA_OPTION = 'v4'  # the value of --render-benchmark-schema
MAX_TRAVERSAL_BYTES = 1024 * 1024


def sha256_file(path):
    digest = hashlib.sha256()
    with path.open('rb') as source:
        for block in iter(lambda: source.read(1024 * 1024), b''):
            digest.update(block)
    return digest.hexdigest()


def list_entries(cache_dir):
    """Cache entry files, largest first, ties by name, so the choice is deterministic."""
    try:
        directory = os.scandir(cache_dir)
    except FileNotFoundError:
        return []
    entries = []
    with directory:
        # Cap all directory items, including ignored files, before sorting or reading.
        for index, item in enumerate(directory):
            if index >= identity.MAX_ENTRIES:
                raise ValueError('cache directory exceeds entry count cap')
            if item.name.endswith(ENTRY_SUFFIX):
                info = os.lstat(item.path)
                if not stat.S_ISREG(info.st_mode):
                    raise ValueError('cache entry is not a regular file')
                entries.append((Path(item.path), info.st_size))
    return [path for path, _ in sorted(entries, key=lambda item: (-item[1], item[0].name))]


entry_is_valid = identity.entry_is_valid


def corrupted_bytes(data, mode):
    if len(data) <= HEADER_BYTES:
        raise ValueError('cache entry has no payload to corrupt')
    payload_length = len(data) - HEADER_BYTES
    if mode == 'flip':
        damaged = bytearray(data)
        damaged[HEADER_BYTES + payload_length // 2] ^= 0xFF
        return bytes(damaged)
    if mode == 'truncate':
        return data[:max(1, len(data) // 2)]
    if mode == 'garbage':
        payload = bytearray()
        counter = 0
        while len(payload) < payload_length:
            payload += hashlib.sha256(b'luminumbra-cache-garbage' + counter.to_bytes(8, 'little')).digest()
            counter += 1
        payload = bytes(payload[:payload_length])
        return (data[:CHECKSUM_OFFSET] + hashlib.sha256(payload).digest() + payload)
    raise ValueError(f'unknown corruption mode: {mode}')


def corrupt_entries(cache_dir, mode, count):
    """Damage `count` entries in place (None means all) and describe each one."""
    chosen = list_entries(cache_dir)
    if count is not None:
        chosen = chosen[:count]
    records = []
    for path in chosen:
        data = identity.read_regular(path, identity.MAX_ENTRY_BYTES)
        damaged = corrupted_bytes(data, mode)
        temporary = path.with_name(path.name + '.corrupting')
        temporary.write_bytes(damaged)
        os.replace(temporary, path)
        records.append(dict(name=path.name, bytes_before=len(data),
                            sha256_before=hashlib.sha256(data).hexdigest(),
                            bytes_corrupted=len(damaged),
                            sha256_corrupted=hashlib.sha256(damaged).hexdigest(),
                            sha256_after_run=None, valid_after_run=False))
    return records


def client_command(args, run_dir, traversal, script):
    """One run's command. The v4 scripted workload pins presentation time and simulation
    to fixed ticks and owns the camera, the world preset and the measured frame count,
    so none of those options may appear here (the client refuses them with v4)."""
    command = [args.client, '--hidden-window', '--no-audio', '--no-menu-backdrop',
               '--runtime-artifact-dir', str(run_dir / 'artifacts'),
               '--crash-dir', str(run_dir / 'crashes'),
               '--save-root', str(run_dir / 'saves'),
               '--hang-watchdog-seconds', str(args.timeout),
               '--render-benchmark', str(run_dir / 'benchmark.json'),
               '--render-benchmark-schema', BENCHMARK_SCHEMA_OPTION,
               '--traversal', str(traversal),
               '--render-benchmark-warmup', str(args.warmup),
               '--render-benchmark-screenshot', str(run_dir / identity.CAPTURE_NAME)]
    if script.kind != 'menu_entry':
        command.append('--no-ui')
    if args.runtime_root is not None:
        command += ['--runtime-root', str(args.runtime_root)]
    return command


class Script:
    """The scripted workload every run replays: its exact bytes, digest and shape."""

    def __init__(self, data):
        self.data = data
        self.sha256 = hashlib.sha256(data).hexdigest()
        tokens = data.decode('utf-8').split()
        if tokens[:2] != ['luminumbra.traversal.v2', 'workload']:
            raise ValueError('traversal must be a luminumbra.traversal.v2 workload script; '
                             'only v4 scripted workloads pin presentation time and simulation')
        self.kind = tokens[2]
        if self.kind not in identity.WORKLOAD_KINDS:
            raise ValueError(f'unsupported scripted workload: {self.kind}')
        self.expected_ticks = int(tokens[tokens.index('expected_ticks') + 1])


def read_script(path):
    try:
        data = identity.read_regular(path, MAX_TRAVERSAL_BYTES)
        return Script(data)
    except (OSError, identity.InputError, ValueError, IndexError, UnicodeError) as error:
        raise ValueError(f'unusable traversal script {path.name}: {str(error)[:200]}') from error


def command_fingerprint(command, run_dir):
    """Hash the command with this run's directory masked, so equal captures compare equal."""
    masked = [part.replace(str(run_dir), '<run>') for part in command]
    return hashlib.sha256(json.dumps(masked).encode('utf-8')).hexdigest()


def client_environment(cache_dir):
    env = dict(os.environ)
    env['LUMINUMBRA_SHADER_CACHE'] = '1'
    env['LUMINUMBRA_SHADER_CACHE_DIR'] = str(cache_dir)
    return env


def launch(command, env, log_path, timeout):
    """Run one client; stdout and stderr share one log file so line order is kept."""
    with log_path.open('wb') as log:
        with subprocess.Popen(command, env=env, stdin=subprocess.DEVNULL,
                              stdout=log, stderr=subprocess.STDOUT) as process:
            try:
                return process.wait(timeout=timeout), False
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
                return -1, True
            except BaseException:
                process.kill()
                process.wait()
                raise


def plan(args, out, cache_dir, script):
    steps = [dict(step='snapshot', source=str(args.traversal.resolve()),
                  destination=str(out / TRAVERSAL_NAME))]
    for name in identity.RUNS:
        run_dir = out / name
        if name == 'corrupt':
            steps.append(dict(step='corrupt', cache_dir=str(cache_dir), mode=args.corrupt_mode,
                              entries='all' if args.corrupt_entries is None
                              else args.corrupt_entries))
        steps.append(dict(step=name, command=client_command(args, run_dir, out / TRAVERSAL_NAME, script),
                          env=dict(LUMINUMBRA_SHADER_CACHE='1',
                                   LUMINUMBRA_SHADER_CACHE_DIR=str(cache_dir)),
                          log=str(run_dir / identity.LOG_NAME)))
    return steps


def run_all(args, out, script, launcher=launch):
    cache_dir = out / 'cache'
    cache_dir.mkdir()
    # Every run reads one snapshot, so the script cannot change between runs.
    (out / TRAVERSAL_NAME).write_bytes(script.data)
    env = client_environment(cache_dir)
    runs = {}
    corruption = dict(mode=args.corrupt_mode, entries=[])
    for name in identity.RUNS:
        if name == 'corrupt':
            corruption['entries'] = corrupt_entries(cache_dir, args.corrupt_mode,
                                                    args.corrupt_entries)
        run_dir = out / name
        run_dir.mkdir()
        (run_dir / 'saves').mkdir()
        command = client_command(args, run_dir, out / TRAVERSAL_NAME, script)
        exit_code, timed_out = launcher(command, env, run_dir / identity.LOG_NAME,
                                      args.timeout + 30)
        runs[name] = dict(exit_code=exit_code, timed_out=timed_out,
                          command_sha256=command_fingerprint(command, run_dir))
        if name == 'corrupt':
            for entry in corruption['entries']:
                path = cache_dir / entry['name']
                try:
                    data = identity.read_regular(path, identity.MAX_ENTRY_BYTES)
                except identity.InputError as error:
                    if isinstance(error.__cause__, FileNotFoundError):
                        continue
                    raise
                entry['sha256_after_run'] = hashlib.sha256(data).hexdigest()
                entry['valid_after_run'] = entry_is_valid(path.name, data)
        if exit_code != 0 or timed_out:
            raise RuntimeError(f'{name} client run failed (exit {exit_code}, '
                               f'timed out {timed_out}); see {run_dir / identity.LOG_NAME}')
    return runs, corruption


def write_manifest(out, runs, corruption, script, args):
    workload = dict(benchmark_schema=identity.BENCHMARK_SCHEMA, kind=script.kind,
                    traversal_sha256=script.sha256, expected_ticks=script.expected_ticks,
                    warmup_frames=args.warmup)
    manifest = dict(schema=identity.CAPTURE_SCHEMA, workload=workload, runs=runs,
                    corruption=corruption)
    (out / identity.MANIFEST_NAME).write_text(
        json.dumps(manifest, indent=2, sort_keys=True) + '\n', encoding='utf-8')


def build_parser():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--client', default='luminumbra_client_app',
                        help='Client executable: a bare name is looked up on PATH, a path '
                        '(./client included) is used as given, made absolute '
                        '(default: luminumbra_client_app)')
    parser.add_argument('--out', type=Path, required=True,
                        help='New evidence directory; must not exist or must be empty')
    parser.add_argument('--runtime-root', type=Path, help='Absolute runtime root for the client')
    parser.add_argument('--traversal', type=Path, default=DEFAULT_TRAVERSAL,
                        help='Scripted workload (luminumbra.traversal.v2) every run replays; '
                        'it owns the world preset, camera and measured tick count '
                        '(default: the committed edit workload, which holds the camera still)')
    parser.add_argument('--warmup', type=int, default=400, help='Benchmark warmup frames')
    parser.add_argument('--corrupt-mode', choices=MODES, default='flip')
    parser.add_argument('--corrupt-entries', default='1',
                        help='Number of entries to damage, largest first, or "all" (default 1)')
    parser.add_argument('--timeout', type=int, default=DEFAULT_TIMEOUT_SECONDS,
                        help='Per-run wall limit in seconds, also the client hang watchdog')
    parser.add_argument('--max-channel-delta', type=int, default=0)
    parser.add_argument('--max-differing-fraction', type=float, default=0.0)
    parser.add_argument('--qualified-renderer',
                        help='Exact GL_RENDERER the checker requires (native qualification)')
    parser.add_argument('--no-check', action='store_true', help='Do not judge the evidence')
    parser.add_argument('--dry-run', action='store_true',
                        help='Print the planned steps; start nothing and write nothing')
    return parser


def parse_arguments(argv):
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.corrupt_entries == 'all':
        args.corrupt_entries = None
    else:
        try:
            args.corrupt_entries = int(args.corrupt_entries)
        except ValueError:
            parser.error('--corrupt-entries must be a positive integer or "all"')
        if args.corrupt_entries < 1:
            parser.error('--corrupt-entries must be a positive integer or "all"')
    if not 1 <= args.warmup <= 18000:
        parser.error('--warmup must be 1..18000')
    if os.sep in args.client or (os.altsep and os.altsep in args.client):
        # A bare name is a PATH lookup; anything with a separator names a file. Parsing
        # it as a Path would drop a leading "./" and silently turn it into a PATH lookup.
        args.client = os.path.abspath(args.client)
    if args.timeout < 1:
        parser.error('--timeout must be positive')
    if (args.runtime_root is not None and not args.runtime_root.is_absolute()):
        parser.error('--runtime-root must be absolute')
    return args


def output_has_files(out, ignore=None):
    # scandir is lazy: at most two items are examined when ignoring our claim,
    # and one otherwise, even if an unrelated directory contains many files.
    with os.scandir(out) as items:
        return any(item.name != ignore for item in items)


def main(argv=None, launcher=launch):
    args = parse_arguments(argv)
    out = args.out.resolve()
    try:
        script = read_script(args.traversal)
    except ValueError as error:
        print(f'run_shader_cache_identity: {error}', file=sys.stderr)
        return 2
    if args.dry_run:
        for step in plan(args, out, out / 'cache', script):
            print(json.dumps(step))
        return 0
    try:
        if out.exists() and (not out.is_dir() or output_has_files(out)):
            raise ValueError(f'{out} must not exist or must be empty')
        out.mkdir(parents=True, exist_ok=True)
        # Exclusive creation is portable to Windows and POSIX. Keep the handle open
        # through checking, and retain the claim on failure: partial evidence must
        # never be reused as a fresh capture. No stale-lock deletion races.
        claim = (out / '.identity.lock').open('xb')
    except (OSError, ValueError) as error:
        print(f'run_shader_cache_identity: cannot claim output: {error}', file=sys.stderr)
        return 2
    with claim:
        try:
            if output_has_files(out, '.identity.lock'):
                raise ValueError('output changed while claiming it')
        except (OSError, ValueError) as error:
            print(f'run_shader_cache_identity: {error}', file=sys.stderr)
            return 2
        try:
            runs, corruption = run_all(args, out, script, launcher)
            write_manifest(out, runs, corruption, script, args)
        except (RuntimeError, OSError, identity.InputError, ValueError) as error:
            print(f'run_shader_cache_identity: {error}', file=sys.stderr)
            return 1
        if args.no_check:
            return 0
        check = [str(out), '--max-channel-delta', str(args.max_channel_delta),
                 '--max-differing-fraction', str(args.max_differing_fraction)]
        if args.qualified_renderer is not None:
            check += ['--qualified-renderer', args.qualified_renderer]
        return identity.main(check)


if __name__ == '__main__':
    sys.exit(main())
