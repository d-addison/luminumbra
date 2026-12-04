#!/usr/bin/env python3
"""Run one fixed capture cold, warm and over a corrupted program cache.

The same capture command runs three times against one cache directory:

1. cold: the directory is empty; every program is compiled and stored.
2. warm: the populated directory; programs load from their cached binaries.
3. corrupt: this driver first damages cache entries on disk (largest entries
   first), then runs again; each damaged entry must be refused, recompiled from
   source and stored again.

All three runs must render the same pixels. The evidence directory written here is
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
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_shader_cache_identity as identity

HEADER_BYTES = 84  # ProgramBinaryCache entry header: magic, version, key, format, length, sha256
CHECKSUM_OFFSET = 52
MODES = ('flip', 'truncate', 'garbage')
ENTRY_SUFFIX = '.lpb'
DEFAULT_TIMEOUT_SECONDS = 900


def sha256_file(path):
    digest = hashlib.sha256()
    with path.open('rb') as source:
        for block in iter(lambda: source.read(1024 * 1024), b''):
            digest.update(block)
    return digest.hexdigest()


def list_entries(cache_dir):
    """Cache entry files, largest first, ties by name, so the choice is deterministic."""
    if not cache_dir.is_dir():
        return []
    entries = [item for item in cache_dir.iterdir()
               if item.is_file() and not item.is_symlink() and item.name.endswith(ENTRY_SUFFIX)]
    return sorted(entries, key=lambda item: (-item.stat().st_size, item.name))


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
        data = path.read_bytes()
        damaged = corrupted_bytes(data, mode)
        temporary = path.with_name(path.name + '.corrupting')
        temporary.write_bytes(damaged)
        os.replace(temporary, path)
        records.append(dict(name=path.name, bytes_before=len(data),
                            sha256_before=hashlib.sha256(data).hexdigest(),
                            bytes_corrupted=len(damaged),
                            sha256_corrupted=hashlib.sha256(damaged).hexdigest(),
                            sha256_after_run=None))
    return records


def client_command(args, run_dir):
    command = [str(args.client), '--hidden-window', '--no-audio', '--no-ui', '--no-menu-backdrop',
               '--auto-create-world', '--auto-enter-world', '--world-preset', args.world_preset,
               '--cam-pos', args.cam_pos, '--cam-yaw', str(args.cam_yaw),
               '--cam-pitch', str(args.cam_pitch),
               '--runtime-artifact-dir', str(run_dir / 'artifacts'),
               '--crash-dir', str(run_dir / 'crashes'),
               '--save-root', str(run_dir / 'saves'),
               '--hang-watchdog-seconds', str(args.timeout),
               '--render-benchmark', str(run_dir / 'benchmark.json'),
               '--render-benchmark-warmup', str(args.warmup),
               '--render-benchmark-frames', str(args.frames),
               '--render-benchmark-screenshot', str(run_dir / identity.CAPTURE_NAME)]
    if args.runtime_root is not None:
        command += ['--runtime-root', str(args.runtime_root)]
    return command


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


def plan(args, out, cache_dir):
    steps = []
    for name in identity.RUNS:
        run_dir = out / name
        if name == 'corrupt':
            steps.append(dict(step='corrupt', cache_dir=str(cache_dir), mode=args.corrupt_mode,
                              entries='all' if args.corrupt_entries is None
                              else args.corrupt_entries))
        steps.append(dict(step=name, command=client_command(args, run_dir),
                          env=dict(LUMINUMBRA_SHADER_CACHE='1',
                                   LUMINUMBRA_SHADER_CACHE_DIR=str(cache_dir)),
                          log=str(run_dir / identity.LOG_NAME)))
    return steps


def run_all(args, out, launcher=launch):
    cache_dir = out / 'cache'
    cache_dir.mkdir()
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
        command = client_command(args, run_dir)
        exit_code, timed_out = launcher(command, env, run_dir / identity.LOG_NAME,
                                      args.timeout + 30)
        runs[name] = dict(exit_code=exit_code, timed_out=timed_out,
                          command_sha256=command_fingerprint(command, run_dir))
        if name == 'corrupt':
            for entry in corruption['entries']:
                path = cache_dir / entry['name']
                entry['sha256_after_run'] = sha256_file(path) if path.is_file() else None
        if exit_code != 0 or timed_out:
            raise RuntimeError(f'{name} client run failed (exit {exit_code}, '
                               f'timed out {timed_out}); see {run_dir / identity.LOG_NAME}')
    return runs, corruption


def write_manifest(out, runs, corruption):
    manifest = dict(schema=identity.CAPTURE_SCHEMA, runs=runs, corruption=corruption)
    (out / identity.MANIFEST_NAME).write_text(
        json.dumps(manifest, indent=2, sort_keys=True) + '\n', encoding='utf-8')


def build_parser():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--client', type=Path, default=Path('luminumbra_client_app'),
                        help='Client executable (default: luminumbra_client_app)')
    parser.add_argument('--out', type=Path, required=True,
                        help='New evidence directory; must not exist or must be empty')
    parser.add_argument('--runtime-root', type=Path, help='Absolute runtime root for the client')
    parser.add_argument('--world-preset', default='default')
    parser.add_argument('--cam-pos', default='8,56,8')
    parser.add_argument('--cam-yaw', type=float, default=35)
    parser.add_argument('--cam-pitch', type=float, default=-6)
    parser.add_argument('--warmup', type=int, default=400, help='Benchmark warmup frames')
    parser.add_argument('--frames', type=int, default=60, help='Benchmark measured frames')
    parser.add_argument('--corrupt-mode', choices=MODES, default='flip')
    parser.add_argument('--corrupt-entries', default='1',
                        help='Number of entries to damage, largest first, or "all" (default 1)')
    parser.add_argument('--timeout', type=int, default=DEFAULT_TIMEOUT_SECONDS,
                        help='Per-run wall limit in seconds, also the client hang watchdog')
    parser.add_argument('--max-channel-delta', type=int, default=0)
    parser.add_argument('--max-differing-fraction', type=float, default=0.0)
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
    if not 1 <= args.frames <= 18000 or not 1 <= args.warmup <= 18000:
        parser.error('--frames and --warmup must be 1..18000')
    if args.timeout < 1:
        parser.error('--timeout must be positive')
    if (args.runtime_root is not None and not args.runtime_root.is_absolute()):
        parser.error('--runtime-root must be absolute')
    return args


def main(argv=None, launcher=launch):
    args = parse_arguments(argv)
    out = args.out.resolve()
    if args.dry_run:
        for step in plan(args, out, out / 'cache'):
            print(json.dumps(step))
        return 0
    if out.exists() and (not out.is_dir() or any(out.iterdir())):
        print(f'run_shader_cache_identity: {out} must not exist or must be empty', file=sys.stderr)
        return 2
    out.mkdir(parents=True, exist_ok=True)
    try:
        runs, corruption = run_all(args, out, launcher)
    except RuntimeError as error:
        print(f'run_shader_cache_identity: {error}', file=sys.stderr)
        return 1
    write_manifest(out, runs, corruption)
    if args.no_check:
        return 0
    check = [str(out), '--max-channel-delta', str(args.max_channel_delta),
             '--max-differing-fraction', str(args.max_differing_fraction)]
    return identity.main(check)


if __name__ == '__main__':
    sys.exit(main())
