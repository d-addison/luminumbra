#!/usr/bin/env python3
"""Plan, record and ingest the canonical fixtures without scoring performance."""
import argparse
import copy
import json
from pathlib import Path
import re
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))

import far_budget as far
import plan_qualification as planner
import qualification_matrix as qm
import render_contract as contract
import render_runner_process as process
import run_far_budget as launcher
import run_qualification as runner
import validate_render_capture as capture

DIRECTORY = planner.DEFAULT_MATRIX.parent
IDENTITIES = DIRECTORY / 'native-identities.json'
SCHEMA = 'luminumbra.native_fixtures.v1'
WORLD_KEYS = ('seed', 'preset', 'preset_revision', 'preset_identity', 'content_identity')
SCENES = {'ground-settled': 'ground', 'high-altitude-settled': 'high', 'cave-air-settled': 'cave_air'}
VIEWS = {name for name, kind in runner.CANONICAL_KINDS.items() if kind == 'fixed_view'}


def identity(value):
    return far.digest(far.canonical(value))


def world_identity(source):
    return {key: source[key] for key in WORLD_KEYS}


def camera_values(pose):
    return struct.pack('<5f', *(pose[key] for key in qm.POSE_KEYS))


def load(path):
    return far.decode(far.read(path.parent, path.name, far.MAX_MATRIX_BYTES))


def render_request(root, cell, client, runtime):
    work = root / 'work' / cell['id']
    systems = runtime / 'data/common/systems.json'
    declaration = work / 'render-overrides.json'
    argv = qm.build_command(cell, client=client, artifact=launcher.paths(root, cell)['capture'],
                            root=far.ROOT, recording=True)
    if cell['script']:
        argv[argv.index('--traversal') + 1] = str(work / 'workload.traversal')
    else:
        argv += ['--render-benchmark-screenshot', str(root / 'cells' / (cell['id'] + '.ppm'))]
    argv += runner.runtime_options(systems, runtime, work / 'storage')
    argv += ['--declare-render-overrides', str(declaration)]
    return argv, declaration, {'cli:--systems-config': str(systems)}


def recipes(matrix, budget, candidates, root, client, runtime):
    """Build the same requests for dry runs, native launch and independent replay."""
    qm.validate_matrix(matrix)
    rendering = qm.cells(matrix)
    distant = far.cells(budget)
    if (len(rendering) != 36 or {c['id'] for c in rendering} != runner.canonical_cell_ids()
            or len(distant) != 32 or matrix['qualified_renderer'] != runner.CANONICAL_RENDERER
            or matrix['warmup_frames'] != runner.CANONICAL_WARMUP or matrix['time_of_day'] != 0.04
            or matrix['fixed_view_measured_frames'] != runner.CANONICAL_FIXED_FRAMES):
        raise ValueError('incomplete or noncanonical qualification matrix')
    if not isinstance(candidates, dict) or set(candidates) != VIEWS - SCENES.keys():
        raise ValueError('recording poses must cover the three unauthored views')
    worlds = {w['id']: w for w in budget['worlds']}
    for world in worlds.values():
        if world['content_identity_placeholder']:
            raise ValueError('placeholder terrain identity: ' + world['id'])
    if identity(budget) != load(DIRECTORY / 'far-counts.json')['matrix_sha256']:
        raise ValueError('far matrix differs from pinned fixture identities')
    result = {}
    for cell in rendering + distant:
        name = cell['id']
        source = manifest = None
        if 'world' in cell:
            world = worlds[cell['world']]
            reasons = far.dependencies(world, cell, require_saved=True)
            if reasons:
                raise ValueError(name + ': ' + ', '.join(reasons))
            if far.uses_script(cell):
                source = world
            request = launcher.capture_request(root, budget, cell, world, client, runtime,
                                               calibration=False)
        else:
            world = worlds['default']
            workload = cell['workload']
            if (cell['kind'] != runner.CANONICAL_KINDS[workload]
                    or (cell['width'], cell['height']) != tuple(map(int, cell['display'].split('x')))):
                raise ValueError('wrong render cell semantics: ' + name)
            if cell['kind'] == 'fixed_view':
                if (cell['pose_source'] or {}).get('scene_id') != SCENES.get(workload):
                    raise ValueError('missing or stale authored pose: ' + name)
                if cell['pose'] is None:
                    cell['pose'] = candidates[workload]
                qm._validate_pose(cell['pose'], workload)
                camera_values(cell['pose'])
                if (not -90 < cell['pose']['pitch'] < 90
                        or any(abs(cell['pose'][axis]) > 32000 for axis in ('x', 'y', 'z'))):
                    raise ValueError('invalid recording pose: ' + name)
            else:
                if (cell['script'] != runner.BOUND_TRAVERSAL_SCRIPTS[workload]
                        or cell['script_sha256'] != runner.BOUND_TRAVERSAL_SHA256[workload]):
                    raise ValueError('noncanonical traversal: ' + name)
                _, _, reason = qm.traversal_snapshot(cell, far.ROOT)
                if reason:
                    raise ValueError(name + ': ' + reason)
                source = cell
            request = render_request(root, cell, client, runtime)
        argv = request[0]
        required = ['--hidden-window', '--no-audio', '--render-benchmark', '--render-benchmark-schema',
                    '--capture-size', '--perf-profile', '--render-benchmark-warmup', '--save-root',
                    '--runtime-root', '--declare-render-overrides']
        required += (['--traversal'] if source else
                     ['--cam-pos', '--cam-yaw', '--cam-pitch', '--render-benchmark-frames'])
        if (not argv or any(argv.count(flag) != 1 for flag in required)
                or ('--cam-pos' if source else '--traversal') in argv):
            raise ValueError('unexecutable cell: ' + name)
        plan = dict(command=argv, world=world['id'])
        if source:
            payload = far.read(far.ROOT, source['script'], far.MAX_SCRIPT_BYTES)
            if far.digest(payload) != source['script_sha256']:
                raise ValueError('traversal digest mismatch: ' + name)
            manifest = contract.traversal_manifest(payload.decode('utf-8'))
            if world_identity(manifest) != world_identity(world):
                raise ValueError('stale traversal identity: ' + name)
            plan.update(script=source['script'], script_sha256=source['script_sha256'])
            if 'commit_and_bake' in manifest:
                if argv[argv.index('--render-benchmark-schema') + 1] != 'v4':
                    raise ValueError('checkpoint requires v4: ' + name)
                plan['checkpoint'] = contract.checkpoint_plan(manifest, runner.CANONICAL_WARMUP)
        result[name] = dict(cell=cell, world=world, source=source, request=request,
                            manifest=manifest, plan=plan)
    if len(result) != 68:
        raise ValueError('missing or duplicate qualification cells')
    return result


def provenance(cells, view):
    group = {key: row for key, row in cells.items() if key.startswith(view + '.')}
    return 'native-confirmed: sha256:' + identity(group)


def validate(matrix, budget, native, jobs, revision=None):
    """Return outstanding measurements. Structural failures take priority over pending."""
    far.exact(native, ('schema', 'poses', 'worlds', 'run'), 'native evidence')
    if native['schema'] != SCHEMA:
        raise ValueError('wrong native evidence schema')
    poses, worlds, run = native['poses'], native['worlds'], native['run']
    far.exact(poses, VIEWS, 'native poses')
    far.exact(worlds, far.WORLDS, 'native worlds')
    pending = []
    for world in budget['worlds']:
        measured = worlds[world['id']]
        if measured is None:
            pending.append('world/' + world['id'])
        elif far.canonical(measured) != far.canonical(world_identity(world)):
            raise ValueError('stale native world identity: ' + world['id'])
    for view in matrix['workloads']:
        key = view['id']
        if key not in VIEWS:
            continue
        if poses[key] is None:
            pending.append('pose/' + key)
        else:
            qm._validate_pose(poses[key], key)
            if view['pose'] is None or camera_values(poses[key]) != camera_values(view['pose']):
                raise ValueError('stale native pose: ' + key)
            if run is None or view['pose_provenance'] != provenance(run['cells'], key):
                raise ValueError('unconfirmed native pose: ' + key)
    if run is None:
        return pending + ['run']
    far.exact(run, ('revision', 'cells_sha256', 'client_sha256', 'build_manifest_sha256', 'systems_config_sha256',
                    'matrix_sha256', 'far_matrix_sha256', 'cells'), 'native run')
    if (not re.fullmatch('[a-f0-9]{40}', run['revision'])
            or revision is not None and run['revision'] != revision):
        raise ValueError('native build revision mismatch')
    for field in ('client_sha256', 'build_manifest_sha256', 'systems_config_sha256'):
        far.sha(run[field], field)
    if run['matrix_sha256'] != identity(matrix) or run['far_matrix_sha256'] != identity(budget):
        raise ValueError('stale native matrix identity')
    far.exact(run['cells'], jobs, 'native cells')
    for name, job in jobs.items():
        row = run['cells'][name]
        if not isinstance(row, dict):
            raise ValueError('missing native cell evidence: ' + name)
        fields = {'capture_sha256', 'receipt_sha256'}
        if 'checkpoint' in job['plan']:
            fields.add('checkpoint')
            contract.validate_checkpoint(row.get('checkpoint'), job['manifest'], runner.CANONICAL_WARMUP)
        if job['cell']['workload'] in VIEWS:
            fields.add('screenshot_sha256')
            far.sha(row['screenshot_sha256'], name)
        far.exact(row, fields, name)
        for field in ('capture_sha256', 'receipt_sha256'):
            far.sha(row[field], name)
    if identity(run['cells']) != run['cells_sha256']:
        raise ValueError('stale native cell evidence')
    return pending


def screenshot_digest(root, cell):
    width, height = cell['width'], cell['height']
    header = f'P6\n{width} {height}\n255\n'.encode('ascii')
    size = len(header) + width * height * 3
    screenshot = far.read(root, 'cells/' + cell['id'] + '.ppm', size)
    if not screenshot.startswith(header) or len(screenshot) != size:
        raise ValueError('invalid pose screenshot')
    return far.digest(screenshot)


def observe(root, job, budget, build):
    cell = job['cell']
    paths = launcher.paths(root, cell)
    snapshots = {key: far.read(root, paths[key].relative_to(root).as_posix(),
                               runner.MAX_FILE_BYTES if key == 'receipt' else runner.MAX_CAPTURE_BYTES)
                 for key in ('capture', 'retained', 'receipt')}
    proof = launcher.custody(root, cell, snapshots)
    receipt = far.decode(snapshots['receipt'])
    client = proof['client']
    argv, _, overrides = job['request']
    if (client.get('build_revision') != build['revision']
            or client['sha256'] != build['client_sha256']
            or client['build_manifest_sha256'] != build['build_manifest_sha256']
            or client.get('systems_config_sha256') != build['systems_config_sha256']
            or proof['systems_config']['sha256'] != build['systems_config_sha256']
            or proof['systems_config']['path'] != overrides['cli:--systems-config']
            or receipt['command'] != argv or receipt['client_path'] != argv[0]
            or receipt['runtime_root'] != argv[argv.index('--runtime-root') + 1]
            or receipt['save_root'] != argv[argv.index('--save-root') + 1]):
        raise ValueError('wrong command or native build')
    data = far.decode(snapshots['capture'])
    effective = data['settings']['effective_render']
    if (effective['window_mode'] != 'headless' or effective['window_visible'] is not False
            or data['debug_overrides'] != dict(active=overrides, declared=overrides)):
        raise ValueError('wrong visibility or render overrides')
    observed = world_identity(data['workload'])
    if (observed != world_identity(job['world'])
            or data['world_content_identity'] != observed['content_identity']):
        raise ValueError('capture world identity mismatch')
    source = job['source']
    path = far.ROOT / source['script'] if source else None
    if source and far.digest(data['workload']['script'].encode('utf-8')) != source['script_sha256']:
        raise ValueError('embedded script digest mismatch')
    if 'world' in cell:
        far.validate_capture(data, budget, cell, job['world'], path)
    else:
        pose = cell['pose']
        capture.validate(data, argparse.Namespace(
            position=[pose[k] for k in ('x', 'y', 'z')] if pose else None,
            yaw=pose and pose['yaw'], pitch=pose and pose['pitch'],
            tod=pose and cell['time_of_day'], fov=pose and runner.EXPECTED_FOV,
            profile=cell['profile'], width=cell['width'], height=cell['height'],
            warmup_frames=cell['warmup_frames'], frames=cell['measured_frames'],
            workload_kind=qm.scripted_kind(cell) or cell['kind'], traversal=path,
            graphics_preset=cell['graphics_preset'], qualified_renderer=runner.CANONICAL_RENDERER,
            require_geometry=bool(pose), require_settled=bool(pose), require_camera_chunk=bool(pose),
            require_controller=False, require_distinct_controller=False,
            require_checkpoint='checkpoint' in job['plan']))
    row = dict(capture_sha256=far.digest(snapshots['capture']), receipt_sha256=proof['receipt_sha256'])
    if 'checkpoint' in job['plan']:
        row['checkpoint'] = data['workload']['checkpoint']
    measured = None
    if cell['workload'] in VIEWS:
        row['screenshot_sha256'] = screenshot_digest(root, cell)
        camera = data['camera']
        measured = dict(zip(qm.POSE_KEYS, map(float, [*camera['position'], camera['yaw'], camera['pitch']])))
        if camera_values(measured) != camera_values(cell['pose']):
            raise ValueError('native camera differs from recording request')
    return row, measured, observed


def ingest(root, jobs, matrix, budget, build):
    matrix = copy.deepcopy(matrix)
    cells, poses, worlds = {}, {}, {}
    for name, job in jobs.items():
        try:
            row, pose, world = observe(root, job, budget, build)
        except (ValueError, KeyError, OSError, TypeError) as error:
            raise ValueError(f'{name}: {error}') from error
        cells[name] = row
        cell = job['cell']
        if pose and poses.setdefault(cell['workload'], pose) != pose:
            raise ValueError('native cameras disagree: ' + name)
        if 'world' in cell and worlds.setdefault(cell['world'], world) != world:
            raise ValueError('native worlds disagree: ' + name)
    for view in matrix['workloads']:
        key = view['id']
        if key in VIEWS:
            if key not in SCENES:
                view['pose'] = poses[key]
            view['pose_provenance'] = provenance(cells, key)
    qm.validate_matrix(matrix)
    native = dict(schema=SCHEMA, poses=poses, worlds=worlds,
                  run=dict(build, cells=cells, cells_sha256=identity(cells), matrix_sha256=identity(matrix),
                           far_matrix_sha256=identity(budget)))
    if validate(matrix, budget, native, jobs, build['revision']):
        raise ValueError('incomplete native recording')
    return matrix, native


def native_build(args, client, runtime, budget):
    manifest = runner.load_build_manifest(args.build_manifest)
    if (not manifest or not args.expected_revision or manifest.get('revision') != args.expected_revision
            or not runner.native_executable(client)
            or process.file_sha256(client) != manifest['client_sha256']):
        raise ValueError('expected a matching native executable, build manifest and revision')
    runner.resolve_runtime_root(client, runtime)
    for world in budget['worlds']:
        for reference, expected in world['inputs'].items():
            if identity(far.decode(far.read(runtime, reference, far.MAX_MATRIX_BYTES))) != expected:
                raise ValueError('runtime fixture differs: ' + reference)
    build = dict(revision=manifest['revision'], client_sha256=manifest['client_sha256'],
                 build_manifest_sha256=manifest['sha256'],
                 systems_config_sha256=process.file_sha256(runtime / 'data/common/systems.json'))
    return manifest, build


def publish(path, value):
    process.atomic_write(path, (json.dumps(value, indent=2, allow_nan=False) + '\n').encode('utf-8'))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', choices=('check', 'plan', 'record', 'ingest'), nargs='?', default='check')
    parser.add_argument('--out-dir', type=Path, help='Native evidence directory outside this checkout')
    parser.add_argument('--client', type=Path)
    parser.add_argument('--runtime-root', type=Path, default=far.ROOT)
    parser.add_argument('--build-manifest', type=Path)
    parser.add_argument('--expected-revision')
    args = parser.parse_args(argv)
    try:
        if args.mode != 'check' and not args.out_dir:
            raise ValueError('supply --out-dir for the native run')
        if args.mode in ('record', 'ingest') and not args.client:
            raise ValueError('supply --client for the native run')
        root = launcher.outside_tree(args.out_dir) if args.out_dir else Path('evidence')
        client = process.resolve_path(args.client) if args.client else 'luminumbra_client_app'
        runtime = process.resolve_path(args.runtime_root)
        matrix, budget = qm.load_matrix(planner.DEFAULT_MATRIX), far.load_matrix()
        jobs = recipes(matrix, budget, load(DIRECTORY / 'recording-poses.json'), root, client, runtime)
        if args.mode in ('record', 'ingest'):
            manifest, build = native_build(args, client, runtime, budget)
            if args.mode == 'record':
                root.mkdir(parents=True, exist_ok=False)
                (root / 'cells').mkdir()
                for name, job in jobs.items():
                    print('Recording ' + name, file=sys.stderr, flush=True)
                    errors = launcher.launch_request(
                        root, job['cell'], job['request'], job['source'], client=client,
                        runtime_root=runtime, build_manifest=manifest, timeout=runner.DEFAULT_TIMEOUT_SECONDS,
                        preset=job['cell'].get('graphics_preset'))
                    if errors:
                        raise ValueError(name + ': ' + ', '.join(errors))
                print(json.dumps(dict(state='recorded', cells=len(jobs))))
                return 0
            matrix, native = ingest(root, jobs, matrix, budget, build)
            publish(planner.DEFAULT_MATRIX, matrix)
            publish(IDENTITIES, native)
        else:
            native = load(IDENTITIES)
        pending = validate(matrix, budget, native, jobs, args.expected_revision)
        report = dict(state='pending_native' if pending else 'complete', pending=pending,
                      rendering=36, far_budget=32)
        if args.mode == 'plan':
            report['cells'] = {key: job['plan'] for key, job in jobs.items()}
        print(json.dumps(report, indent=2))
        return 3 if pending else 0
    except (OSError, KeyError, TypeError, ValueError, IndexError, ArithmeticError, RecursionError,
            struct.error) as error:
        print(json.dumps(dict(state='invalid', error=str(error))), file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
