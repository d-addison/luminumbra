#!/usr/bin/env python3
"""Measure far streaming, propose limits, or enforce independently reviewed limits."""
import argparse
import json
import math
from pathlib import Path
import subprocess
import sys

# Support the documented isolated invocation without ambient Python imports.
sys.path.insert(0, str(Path(__file__).resolve().parent))

import far_budget as budget
import render_runner_process as process
import run_qualification as qualification
import qualification_matrix as matrix_lib


def outside_tree(path):
    selected = process.resolve_path(path)
    if selected == budget.ROOT or selected.is_relative_to(budget.ROOT):
        raise ValueError('evidence output must be outside the source tree')
    return selected


def paths(root, cell):
    base = Path(root) / 'cells' / cell['id']
    return {key: base.with_name(base.name + suffix) for key, suffix in
            (('capture', '.json'), ('retained', '.artifact.json'),
             ('receipt', '.process.json'), ('log', '.log'))}


def custody(root, cell, snapshots):
    """Reuse process custody while hashing only the already opened snapshots."""
    selected = paths(root, cell)
    receipt = budget.decode(snapshots['receipt'])
    if not isinstance(receipt, dict):
        raise ValueError('process receipt must be an object')
    digests = {selected[key]: budget.digest(snapshots[key]) for key in ('capture', 'retained')}
    reason = qualification.capture_ownership(receipt, selected['retained'], selected['capture'], root,
                                             hash_file=lambda path: digests[path])
    if reason is not None:
        raise ValueError(reason)
    client = receipt.get('client')
    if (not isinstance(client, dict) or client.get('kind') != 'native' or
            client.get('native_build') is not True or client.get('sha256_verified') is not True or
            client.get('sha256') != client.get('build_manifest_client_sha256') or
            client.get('sha256') != receipt.get('binary_sha256')):
        raise ValueError('native build identity unavailable or mismatched')
    budget.sha(client.get('sha256'), 'client')
    budget.sha(client.get('build_manifest_sha256'), 'build manifest')
    config = receipt.get('systems_config')
    if not isinstance(config, dict) or config.get('sha256_verified') is not True:
        raise ValueError('systems configuration identity unavailable')
    budget.sha(config.get('sha256'), 'systems configuration')
    return dict(client=client, systems_config=config,
                receipt_sha256=budget.digest(snapshots['receipt']))


def run_kind(calibration):
    return 'calibration' if calibration else 'production'


def inspect_cell(root, matrix, cell, world, reasons, traversal=None, *, calibration=False):
    result = dict(cell, run_kind=run_kind(calibration),
                  fixture_sha256=budget.fixture_identity(world), state='incomplete',
                  reasons=list(reasons), capture_sha256=None, sources={})
    snapshots = {}
    for key in ('capture', 'retained', 'receipt'):
        relative = paths(root, cell)[key].relative_to(root).as_posix()
        try:
            payload = budget.read(root, relative, qualification.MAX_CAPTURE_BYTES
                                  if key != 'receipt' else qualification.MAX_FILE_BYTES)
        except FileNotFoundError:
            result['reasons'].append('missing ' + key)
            continue
        except (OSError, ValueError) as error:
            result.update(state='invalid')
            result['reasons'].append(str(error))
            return result
        snapshots[key] = payload
        result['sources'][key] = dict(path=relative, sha256=budget.digest(payload))
        if key == 'capture':
            result['capture_sha256'] = budget.digest(payload)
    if len(snapshots) != 3:
        return result
    try:
        result['process'] = custody(root, cell, snapshots)
        data = checked_capture(root, matrix, cell, world, snapshots, calibration=calibration)
        # Missing dependency pins cannot bind a measurement, even with a valid receipt.
        if reasons:
            return result
        result.update(budget.evaluate(data, matrix, cell, world, traversal, calibration=calibration))
    except (OSError, ValueError, KeyError, TypeError, OverflowError, RecursionError) as error:
        result.update(state='invalid')
        result['reasons'].append(str(error))
    return result


def admit_cell(cell, matrix):
    return matrix_lib.benchmark_observation_frames(
        matrix['warmup_frames'], matrix_lib.MAX_BENCHMARK_FRAMES
        if budget.uses_script(cell) else matrix['measured_frames'])


def command(cell, world, matrix, client, capture, script, *, calibration=False):
    admit_cell(cell, matrix)
    argv = [str(client), '--no-audio', '--no-menu-backdrop', matrix_lib.HIDDEN_WINDOW_FLAG,
            '--render-benchmark', str(capture), '--render-benchmark-schema',
            'v4' if budget.uses_script(cell) and world['id'] in ('cave-dense', 'edited') else 'v3',
            '--capture-size', cell['display'],
            '--perf-profile', cell['profile'], '--render-benchmark-warmup', str(matrix['warmup_frames']),
            '--world-preset', world['preset']]
    if budget.uses_script(cell):
        argv += ['--traversal', str(script)]
    else:
        pose = world['pose']
        argv += ['--render-benchmark-frames', str(matrix['measured_frames']),
                 '--cam-pos', ','.join(repr(pose[key]) for key in ('x', 'y', 'z')),
                 '--cam-yaw', repr(pose['yaw']), '--cam-pitch', repr(pose['pitch'])]
    if calibration:
        argv.append(budget.DIAGNOSTICS_FLAG)
    return argv


def capture_request(root, matrix, cell, world, client, runtime_root, *, calibration):
    """Reconstruct the same command and declaration for launch, inspection and acceptance."""
    work = root / 'work' / cell['id']
    systems = Path(runtime_root) / 'data/common/systems.json'
    declaration = work / 'render-overrides.json'
    argv = command(cell, world, matrix, client, paths(root, cell)['capture'],
                   work / 'workload.traversal', calibration=calibration)
    argv += qualification.runtime_options(systems, runtime_root, work / 'storage')
    argv += ['--declare-render-overrides', str(declaration)]
    overrides = {'cli:--systems-config': str(systems)}
    if calibration:
        overrides[budget.DIAGNOSTICS_OVERRIDE] = 'true'
    return argv, declaration, overrides


def checked_capture(root, matrix, cell, world, snapshots, *, calibration):
    receipt = budget.decode(snapshots['receipt'])
    expected, _, overrides = capture_request(root, matrix, cell, world, receipt['client_path'],
                                              receipt['runtime_root'], calibration=calibration)
    if (receipt['command'] != expected or
            receipt['systems_config']['path'] != overrides['cli:--systems-config'] or
            receipt['save_root'] != str(root / 'work' / cell['id'] / 'storage')):
        raise ValueError('unapproved far budget capture command or override')
    data = budget.decode(snapshots['capture'])
    if not isinstance(data, dict):
        raise ValueError('far budget capture must be an object')
    if data.get('debug_overrides') != {'active': overrides, 'declared': overrides}:
        raise ValueError('unapproved far budget capture overrides')
    return data


def snapshot_script(work, world, source_root=budget.ROOT):
    payload = budget.read(source_root, world['script'], budget.MAX_SCRIPT_BYTES)
    text = budget.fixture_paths.decode_text(payload)
    if budget.digest(text.encode('utf-8')) != world['script_sha256']:
        raise ValueError('traversal changed before inspection or launch')
    script = work / 'workload.traversal'
    process.atomic_write(script, text.encode('utf-8'))
    return script


def launch_cell(out, matrix, cell, world, *, client, runtime_root, build_manifest, timeout,
                calibration=False):
    admit_cell(cell, matrix)
    request = capture_request(out, matrix, cell, world, client, runtime_root, calibration=calibration)
    return launch_request(out, cell, request, world if budget.uses_script(cell) else None,
                          client=client, runtime_root=runtime_root, build_manifest=build_manifest,
                          timeout=timeout)


def launch_request(out, cell, request, script_source, *, client, runtime_root, build_manifest,
                   timeout, preset=None):
    selected = paths(out, cell)
    work = out / 'work' / cell['id']
    work.mkdir(parents=True)
    save_root = work / 'storage'
    save_root.mkdir()
    if script_source is not None:
        snapshot_script(work, script_source)
    argv, declaration, overrides = request
    systems = runtime_root / 'data/common/systems.json'
    process.atomic_write(declaration, budget.canonical(overrides))
    environment = qualification.isolated_environment(work)
    qualification.reset_settings(work)
    if preset:
        qualification.seed_preset(work, preset)
    if str(client).endswith('.py'):
        argv = [sys.executable, '-I', '-B', str(client)] + argv[1:]
    try:
        completed, errors, _ = qualification.run_client_process(
            argv, client=client, build_manifest=build_manifest, systems_config=systems,
            runtime_root=runtime_root, save_root=save_root, cwd=work,
            environment=environment, log=selected['log'], artifact=selected['capture'],
            retained=selected['retained'], receipt_path=selected['receipt'], timeout_seconds=timeout)
    except subprocess.TimeoutExpired:
        return ['process deadline expired']
    except qualification.UsageError as error:
        return ['process refused: ' + str(error)]
    except OSError as error:
        return ['process failed: ' + str(error)]
    if completed.returncode != 0:
        errors.append('process exit ' + str(completed.returncode))
    return errors


def build_index(matrix, results, *, calibration=False):
    expected = [cell['id'] for cell in budget.cells(matrix)]
    if [cell['id'] for cell in results] != expected:
        raise ValueError('evidence index requires every world/profile/display/workload cell')
    kind = run_kind(calibration)
    if any(cell.get('run_kind') != kind for cell in results):
        raise ValueError('cannot mix calibration and production evidence')
    complete = all(cell['state'] == 'complete' for cell in results)
    state = 'fail' if any(cell['state'] == 'fail' for cell in results) else (
        'complete' if complete else 'incomplete')
    return dict(schema=budget.INDEX_SCHEMA, matrix_sha256=budget.digest(budget.canonical(matrix)),
                run_kind=kind, state=state,
                scope=('Diagnostic calibration only. A separate production run is required.'
                       if calibration else 'Production measurements only. No acceptance receipt.'),
                group_count=16, cells=results,
                candidate_caps=dict(status='awaiting measured proposal and owner approval',
                    tiers=[dict(tier=tier, resident_bytes=None, builds=None, uploads=None, upload_bytes=None)
                           for tier in range(1, 6)],
                    global_caps=dict(resident_bytes=None, builds=None, uploads=None, upload_bytes=None),
                    separately_measured_reserve_bytes=None))


def input_bytes(path, limit):
    path = path.absolute()
    return budget.fixture_paths.read_bytes(path.parent, path, limit=limit)


def assess(args, matrix):
    """Offline only. Replay retained sources before trusting any reported maximum."""
    if args.evidence_root is None or args.runtime_root or args.build_manifest:
        raise ValueError('propose and enforce require --evidence-root without capture options')
    root = outside_tree(args.evidence_root)
    out = outside_tree(args.out_dir)
    payload = (budget.read(root, 'index.json', budget.MAX_INDEX_BYTES) if args.index is None
               else input_bytes(args.index, budget.MAX_INDEX_BYTES))
    index = budget.decode(payload)
    if args.mode == 'propose':
        if not args.profile_id or args.budget or args.budget_approval or args.expected_revision:
            raise ValueError('propose requires --profile-id and cannot accept review inputs')
        budget.validate_index(index, matrix, calibration=args.calibration, allow_headless=True)
        budget.verify_sources(index, matrix, root)
        proposal = budget.propose_limits(index, budget.digest(payload), args.profile_id)
        out.mkdir(parents=True, exist_ok=False)
        process.atomic_write(out / 'proposal.json', budget.canonical(proposal))
        print(json.dumps(dict(state='proposed', profile_id=args.profile_id, run_kind=index['run_kind'])))
        return 0
    if (args.calibration or args.profile_id or not args.budget or not args.budget_approval
            or not args.expected_revision):
        raise ValueError('enforce requires production evidence, --budget, --budget-approval and --expected-revision')
    approval = budget.decode(input_bytes(args.budget_approval, budget.MAX_MATRIX_BYTES))
    failures = budget.enforce(index, matrix, root, input_bytes(args.budget, budget.MAX_MATRIX_BYTES),
                              approval, args.expected_revision)
    report = dict(schema='luminumbra.far_budget_verdict.v1', state='fail' if failures else 'pass',
                  scope='Far-tier residency and streaming counters only. Edited terrain requires a committed snapshot and bake.',
                  evidence_sha256=budget.digest(payload), approval_sha256=budget.digest(budget.canonical(approval)),
                  profile_id=approval['profile_id'], limits_sha256=approval['limits_sha256'],
                  violations=failures)
    out.mkdir(parents=True, exist_ok=False)
    process.atomic_write(out / 'verdict.json', budget.canonical(report))
    print(json.dumps(report))
    return 1 if failures else 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', nargs='?', default='measure', choices=('measure', 'propose', 'enforce'))
    parser.add_argument('--matrix', type=Path, default=budget.DEFAULT_MATRIX)
    parser.add_argument('--out-dir', type=Path, required=True, help='New directory outside the source tree')
    parser.add_argument('--calibration', action='store_true',
                        help='Capture or inspect diagnostic session authority. Omit for production.')
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--evidence-root', type=Path, help='Inspect an existing runner directory without launching')
    mode.add_argument('--client', type=Path, help='Capture ready cells using the existing process-custody runner')
    parser.add_argument('--index', type=Path, help='Use a reinspection index with the original --evidence-root')
    parser.add_argument('--profile-id', help='Name of the proposed limits profile')
    parser.add_argument('--budget', type=Path, help='Reviewed production limits JSON')
    parser.add_argument('--budget-approval', type=Path, help='Independent owner approval JSON')
    parser.add_argument('--expected-revision', help='Candidate commit approved for enforcement')
    parser.add_argument('--runtime-root', type=Path)
    parser.add_argument('--build-manifest', type=Path)
    parser.add_argument('--timeout-seconds', type=float, default=qualification.DEFAULT_TIMEOUT_SECONDS)
    args = parser.parse_args(argv)
    try:
        if not math.isfinite(args.timeout_seconds) or args.timeout_seconds <= 0:
            raise ValueError('timeout must be positive and finite')
        matrix = budget.load_matrix(args.matrix)
        if args.mode != 'measure':
            return assess(args, matrix)
        if any(value is not None for value in (args.index, args.profile_id, args.budget, args.budget_approval,
                                                args.expected_revision)):
            raise ValueError('measure cannot accept proposal or enforcement inputs')
        expanded = budget.cells(matrix)
        for cell in expanded:
            admit_cell(cell, matrix)
        worlds = {world['id']: world for world in matrix['worlds']}
        pending = {cell['id']: budget.dependencies(worlds[cell['world']], cell) for cell in expanded}
        out = outside_tree(args.out_dir)
        evidence = outside_tree(args.evidence_root) if args.evidence_root else out
        if args.evidence_root is not None and out == evidence:
            raise ValueError('report output must differ from the source evidence directory')
        build = qualification.load_build_manifest(args.build_manifest)
        if args.client is not None and (args.runtime_root is None or build is None):
            raise ValueError('capture requires --runtime-root and --build-manifest')
        client = None if args.client is None else qualification.resolve_client(str(args.client))
        runtime = None if args.runtime_root is None else process.resolve_path(args.runtime_root)
        # Refuse mismatched runtime fixtures before creating any output.
        if client is not None:
            for cell in expanded:
                if not pending[cell['id']]:
                    world = worlds[cell['world']]
                    for reference, expected in sorted(world['inputs'].items()):
                        payload = budget.read(runtime, reference, budget.MAX_MATRIX_BYTES)
                        if budget.digest(budget.canonical(budget.decode(payload))) != expected:
                            raise ValueError('runtime fixture differs: ' + reference)
        # An exclusive new directory is the publication/launch lock. Existing evidence
        # is never retired or replaced. The evidence index is the final commit marker.
        out.mkdir(parents=True, exist_ok=False)
        (out / 'cells').mkdir()
        results = []
        for cell in expanded:
            world = worlds[cell['world']]
            reasons = list(pending[cell['id']])
            script = None
            if client is not None and not reasons:
                reasons.extend(launch_cell(out, matrix, cell, world, client=client, runtime_root=runtime,
                                           build_manifest=build, timeout=args.timeout_seconds,
                                           calibration=args.calibration))
                script = out / 'work' / cell['id'] / 'workload.traversal' if budget.uses_script(cell) else None
            elif not reasons and budget.uses_script(cell) and world['script'] is not None:
                work = out / 'work' / cell['id']
                work.mkdir(parents=True)
                script = snapshot_script(work, world)
            results.append(inspect_cell(evidence, matrix, cell, world, reasons, script,
                                        calibration=args.calibration))
        index = build_index(matrix, results, calibration=args.calibration)
        index.update(matrix=matrix, evidence_root=str(evidence))
        process.atomic_write(out / 'review.md', budget.review(index))
        process.atomic_write(out / 'index.json', budget.canonical(index))
        print(json.dumps(dict(run_kind=index['run_kind'], state=index['state'],
                              groups=index['group_count'], cells=len(results))))
        return 0 if index['state'] == 'complete' else 3
    except (OSError, ValueError, KeyError, TypeError, OverflowError, RecursionError) as error:
        print('run_far_budget: ' + str(error), file=sys.stderr)
        return 2


if __name__ == '__main__':
    raise SystemExit(main())
