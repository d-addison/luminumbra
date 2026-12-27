"""Build pinned asset/animation tooling with private source, dependencies and caches.

The default build is the recorded baseline (PIN, no action tools). The action
tools (asset_processor with ActionCompression) do not exist at PIN. To build them,
point LUMINUMBRA_AUTHOR_SOURCE at a clean independent clone of the commit that holds
them and name that commit with --engine-commit; the receipt records it and the
outputs go to their own build/install directories, so the baseline binaries that
compiled_readback.py reads are never replaced.
"""
import argparse
import json
import os
import re
import signal
import subprocess
import sys
import time
from datetime import datetime, timezone
from pathlib import Path

from common import ROOT, SOURCE, PIN, file_digest


BASE_DEPENDENCIES = (
    ('meshoptimizer', '4affad044571506a5724c9a6f15424f43e86f731'),
    ('stb', '31c1ad37456438565541f4919958214b6e762fb4'),
    ('entt', 'd4014c74dc3793aba95ae354d6e23a026c2796db'),
)
ACTION_DEPENDENCIES = (
    ('glm', '0af55ccecd98d4e5a8d1fad7de25ba429d60e863'),
    ('nlohmann_json', '55f93686c01528224f448c19128836e7df245f72'),
)
# One limit for the whole run (every git, cmake, ninja and ctest call together). A cold
# action build compiles the full BasisU encoder with two jobs, far beyond a short
# per-command limit.
DEFAULT_TIME_LIMIT = 3600
COMMIT = re.compile(r'[0-9a-f]{40}')
# What basisu.pack must be, since the build has no network: a git object pack
# (starts with PACK) holding the revision named in tools/ci/dependency_source.py.
PACK_HELP = ('supply <dependency-source>/basisu.pack: a Git object pack of the Basis Universal '
             'revision pinned in tools/ci/dependency_source.py (BASISU), for example made with '
             '`git -C <basis_universal clone> rev-list --objects <revision> | '
             'git -C <basis_universal clone> pack-objects --stdout > basisu.pack`')


class BuildError(RuntimeError):
    """A build step failed, the time limit ran out, or an input is unusable."""


def commit_argument(text):
    if not COMMIT.fullmatch(text):
        raise argparse.ArgumentTypeError(
            'needs the full 40-character lowercase commit id of the source clone, not a branch or short id')
    return text


def limit_argument(text):
    try:
        seconds = int(text)
    except ValueError:
        raise argparse.ArgumentTypeError('needs a whole number of seconds') from None
    if seconds <= 0:
        raise argparse.ArgumentTypeError('needs a positive number of seconds')
    return seconds


def check_basisu_pack(pack):
    """Refuse a missing or non-pack file before any clone or compile starts."""
    if not pack.is_file():
        raise BuildError('The action tools need Basis Universal sources and the build has no network: '
                         + PACK_HELP + '. Not found: ' + str(pack))
    with pack.open('rb') as stream:
        head = stream.read(4)
    if head != b'PACK' or pack.stat().st_size <= 32:
        raise BuildError(str(pack) + ' is not a Git object pack (it must start with PACK): ' + PACK_HELP)


def run_limited(argv, cwd, seconds):
    """Run argv for at most seconds; on expiry stop the whole process group. Returns
    (returncode, stdout, stderr), returncode None on expiry."""
    options = {'start_new_session': True} if os.name == 'posix' else {}
    process = subprocess.Popen([str(x) for x in argv], cwd=cwd, text=True, encoding='utf-8', errors='replace',
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, **options)
    try:
        stdout, stderr = process.communicate(timeout=seconds)
    except subprocess.TimeoutExpired:
        try:
            if os.name == 'posix':
                os.killpg(process.pid, signal.SIGKILL)
            else:
                process.kill()
        except OSError:
            pass
        try:
            stdout, stderr = process.communicate(timeout=60)
        except subprocess.TimeoutExpired:
            stdout, stderr = '', ''
        return None, stdout or '', stderr or ''
    return process.returncode, stdout, stderr


class Runner:
    """Runs commands against one shared deadline and keeps the receipt current."""

    def __init__(self, cwd, receipt, output, time_limit):
        self.cwd = cwd
        self.receipt = receipt
        self.output = output
        self.time_limit = time_limit
        self.deadline = time.monotonic() + time_limit

    def fail(self, message):
        self.receipt['passed'] = False
        self.receipt['error'] = message
        self.output.parent.mkdir(parents=True, exist_ok=True)
        self.output.write_text(json.dumps(self.receipt, indent=2), encoding='utf-8')
        raise BuildError(message)

    def __call__(self, command):
        argv = [str(x) for x in command]
        remaining = self.deadline - time.monotonic()
        if remaining <= 0:
            self.fail('The time limit of %d s for the whole build was used up before: %s. '
                      'Raise it with --time-limit.' % (self.time_limit, ' '.join(argv[:4])))
        code, stdout, stderr = run_limited(argv, self.cwd, remaining)
        self.receipt['commands'].append({'argv': argv, 'returncode': code, 'stdout': stdout, 'stderr': stderr})
        if code is None:
            self.fail('The time limit of %d s for the whole build ran out during: %s. The command was '
                      'stopped; raise --time-limit and run again.' % (self.time_limit, ' '.join(argv[:4])))
        self.output.write_text(json.dumps(self.receipt, indent=2), encoding='utf-8')
        if code:
            self.fail('Command failed (%d): %s\n%s%s' % (code, ' '.join(argv[:4]), stdout, stderr))
        return stdout.strip()


def build(dependency_source, engine_commit, time_limit):
    (ROOT / 'evidence').mkdir(exist_ok=True)
    receipt = {'scope': 'CPU asset/animation evidence build only; no release build tree', 'commands': [],
               'time_limit_seconds': time_limit}
    output = ROOT / 'evidence' / ('tool-build-' + datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%S.%fZ') + '.json')
    run = Runner(ROOT, receipt, output, time_limit)
    head = run(['git', '-C', SOURCE, 'rev-parse', 'HEAD'])
    if head != engine_commit or run(['git', '-C', SOURCE, 'status', '--porcelain']):
        run.fail('LUMINUMBRA_AUTHOR_SOURCE must be a clean clone at %s (found %s); select it with '
                 'LUMINUMBRA_AUTHOR_SOURCE%s' % (engine_commit, head,
                                                  '' if engine_commit == PIN else ' and name it with --engine-commit'))
    baseline = engine_commit == PIN
    needs_actions = (SOURCE / 'tools/ActionCompression.cpp').exists()
    if not baseline and not needs_actions:
        run.fail('Commit %s has no tools/ActionCompression.cpp: nothing to build beyond the baseline. '
                 'Use the commit that holds the action tools.' % engine_commit)
    basisu_pack = dependency_source / 'basisu.pack'
    if needs_actions:
        try:
            check_basisu_pack(basisu_pack)
        except BuildError as error:
            run.fail(str(error))
    receipt['source_commit'] = engine_commit
    receipt['baseline'] = baseline
    deps = ROOT / 'dependencies'
    deps.mkdir(exist_ok=True)
    receipt['dependencies'] = {}
    staged_specs = list(BASE_DEPENDENCIES)
    for name, commit in ACTION_DEPENDENCIES:
        if needs_actions or (dependency_source / (name + '-src')).exists():
            staged_specs.append((name, commit))
    for name, commit in staged_specs:
        target = deps / name
        source = dependency_source / (name + '-src')
        if not target.exists():
            run(['git', 'clone', '--no-hardlinks', '--no-checkout', source, target])
            run(['git', '-C', target, 'checkout', '--detach', commit])
        if run(['git', '-C', target, 'rev-parse', 'HEAD']) != commit or run(['git', '-C', target, 'status', '--porcelain']):
            run.fail('Dependency identity/cleanliness mismatch: ' + name)
        receipt['dependencies'][name] = commit
    # The baseline keeps its fixed directories (compiled_readback.py reads them); any other
    # commit builds beside them.
    label = 'asset-evidence' if baseline else 'asset-evidence-' + engine_commit[:12]
    build_dir = ROOT / 'build' / label
    install = ROOT / 'install' / label
    configure_cmd = [
        'cmake', '-S', ROOT / 'probes/tool_build', '-B', build_dir, '-G', 'Ninja',
        '-DPROBE_ROOT=' + str(ROOT), '-DENGINE_SOURCE=' + str(SOURCE),
        '-DPython3_EXECUTABLE=' + sys.executable,
        '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_INSTALL_PREFIX=' + str(install),
    ]
    if needs_actions:
        configure_cmd.append('-DLUMINUMBRA_BASISU_PACK=' + str(basisu_pack))
    run(configure_cmd)
    run(['cmake', '--build', build_dir, '--parallel', '2'])
    if needs_actions:
        run(['ctest', '--test-dir', build_dir, '-R', 'AuthoringProcessorLinks', '--output-on-failure'])
    run(['cmake', '--install', build_dir])
    receipt['binaries'] = {str(path.relative_to(ROOT)): file_digest(path) for path in (install / 'bin').iterdir()}
    receipt['passed'] = True
    output.write_text(json.dumps(receipt, indent=2), encoding='utf-8')
    return receipt, output


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--dependency-source', type=Path, required=True,
                        help='Read-only CMake dependency cache containing meshoptimizer-src, stb-src, entt-src '
                             '(and glm-src, nlohmann_json-src and basisu.pack, which action builds require)')
    parser.add_argument('--engine-commit', type=commit_argument, default=PIN,
                        help='full commit id of the clean clone selected by LUMINUMBRA_AUTHOR_SOURCE '
                             '(default: the recorded baseline, which has no action tools)')
    parser.add_argument('--time-limit', type=limit_argument, default=DEFAULT_TIME_LIMIT,
                        help='seconds for the whole build, all commands together (default %(default)s)')
    args = parser.parse_args(argv)
    try:
        receipt, output = build(args.dependency_source, args.engine_commit, args.time_limit)
    except BuildError as error:
        print('build_tools: ' + str(error), file=sys.stderr)
        return 1
    print(json.dumps({'passed': True, 'receipt': str(output), 'binaries': receipt['binaries']}, indent=2))
    return 0


if __name__ == '__main__':
    sys.exit(main())
