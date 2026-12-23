#!/usr/bin/env python3
"""Qualification matrix: strict loader, cell expansion, and client/checker argv builders.

Pure library: no process launch and no file writes at import or call time. The
committed matrix is qualification/matrix.json; plan_qualification.py is the dry-run
CLI built on top of this module.
"""
import hashlib
import json
import math
import os
from decimal import Decimal
from pathlib import Path
import re
import stat

import render_contract

SCHEMA = 'luminumbra.qualification_matrix.v1'
PROFILE_IDS = ('quality', 'performance')
TOP_KEYS = frozenset(('schema', 'qualified_renderer', 'floor_ms', 'target_ms', 'profiles',
                      'preset_scenarios', 'displays', 'world', 'time_of_day', 'warmup_frames',
                      'fixed_view_measured_frames', 'workloads'))
PROFILE_KEYS = frozenset(('id', 'resolution_scale'))
PROFILE_SCALES = {'quality': 1.0, 'performance': 0.67}  # Hard-coded in main_client.cpp
DISPLAY_KEYS = frozenset(('id', 'width', 'height', 'refresh_hz'))
WORLD_KEYS = frozenset(('kind', 'note'))
FLOOR_MS = 16.67
TARGET_MS = 8.33
DEFAULT_PRESET = 'high'
PRESET_FPS = {'high': 120, 'ultra': 120, 'low': 60}
PRESET_REVISION = 5  # GraphicsPresets.h, independent of the world preset.
SETTINGS_SCHEMA_VERSION = 2  # SystemConfig.h
SETTINGS_NAME = 'settings'
SETTINGS_KEYS = ('HOME', 'USERPROFILE', 'APPDATA', 'XDG_CONFIG_HOME', 'XDG_DATA_HOME')
FIXED_KEYS = frozenset(('id', 'kind', 'pose', 'pose_provenance'))
POSE_SOURCE_KEYS = frozenset(('scene_id', 'sha256'))
SCENE_MATRIX = 'tools/rendering/acceptance/scene_matrix.json'
ROOT = Path(__file__).resolve().parents[2]
MAX_SCENE_BYTES = 1024 * 1024  # Bound the authored scene document and its JSON scans.
TRAVERSAL_KEYS = frozenset(('id', 'kind', 'script', 'script_sha256', 'blocked_by'))
TRAVERSAL_MAX_BYTES = 64 * 1024
POSE_KEYS = ('x', 'y', 'z', 'yaw', 'pitch')
WORKLOAD_ID = re.compile(r'[a-z0-9-]+')
VALIDATOR = 'tools/perf/validate_render_capture.py'
# Every native client run keeps its window hidden so the owner can use the host.
HIDDEN_WINDOW_FLAG = '--hidden-window'


class MatrixError(ValueError):
    """Raised for any malformed matrix, unknown cell, or cell that cannot run."""


# Mirrored from RenderWorkload.h and WorldPresentation.h; parity is tested.
MAX_BUDGET_OBSERVATIONS = 36000
MAX_BENCHMARK_FRAMES = 18000
WORLD_PRESENTATION_FRAME_DEADLINE = 1800
MAX_RELOAD_SETTLING_PASSES = 1800
MAX_BENCHMARK_UPLOAD_WAIT_FRAMES = 4096


def benchmark_observation_frames(warmup, measured, runtime_boot=0, reloads=0):
    """Refuse before any output mutation; integers are checked before arithmetic."""
    if any(type(value) is not int or value < 0
           for value in (warmup, measured, runtime_boot, reloads)):
        raise MatrixError('benchmark frame budgets require nonnegative integers')
    if warmup > MAX_BENCHMARK_FRAMES or not 1 <= measured <= MAX_BENCHMARK_FRAMES:
        raise MatrixError('benchmark windows exceed frame bounds')
    reload_frames = WORLD_PRESENTATION_FRAME_DEADLINE + MAX_RELOAD_SETTLING_PASSES
    total = WORLD_PRESENTATION_FRAME_DEADLINE + 2 * MAX_BENCHMARK_UPLOAD_WAIT_FRAMES
    for frames in (warmup, measured, runtime_boot):
        if frames > MAX_BUDGET_OBSERVATIONS - total:
            raise MatrixError('benchmark exceeds 36000 budget observations')
        total += frames
    if reloads > (MAX_BUDGET_OBSERVATIONS - total) // reload_frames:
        raise MatrixError('benchmark reloads exceed 36000 budget observations')
    return total + reloads * reload_frames


def admit_cell(cell):
    # Conservatively reserve the full traversal window. Neither canonical
    # scripted workload reloads.
    return benchmark_observation_frames(cell['warmup_frames'],
                                        cell['measured_frames']
                                        if cell['kind'] == 'fixed_view' else MAX_BENCHMARK_FRAMES)


def _reject_constant(name):
    raise MatrixError(f'matrix: non-standard JSON constant {name}')


def _no_duplicate_keys(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise MatrixError(f'matrix: duplicate JSON key {key!r}')
        result[key] = value
    return result


def load_matrix(path):
    try:
        text = Path(path).read_text(encoding='utf-8')
    except (OSError, UnicodeError) as error:
        raise MatrixError(f'matrix: cannot read {path}: {error}')
    try:
        matrix = json.loads(text, object_pairs_hook=_no_duplicate_keys,
                            parse_constant=_reject_constant)
    except MatrixError:
        raise
    except ValueError as error:
        raise MatrixError(f'matrix: invalid JSON: {error}')
    validate_matrix(matrix)
    return matrix


def validate_matrix(matrix):
    if not isinstance(matrix, dict):
        raise MatrixError('matrix: top level must be a JSON object')
    if matrix.get('schema') != SCHEMA:
        raise MatrixError(f'matrix: schema must be {SCHEMA!r}, got {matrix.get("schema")!r}')
    keys = set(matrix)
    if keys != TOP_KEYS:
        raise MatrixError(f'matrix: missing top-level keys {sorted(TOP_KEYS - keys)}, '
                          f'unexpected keys {sorted(keys - TOP_KEYS)}')
    _validate_renderer(matrix['qualified_renderer'])
    _validate_timing(matrix['floor_ms'], matrix['target_ms'])
    _validate_presets(matrix['preset_scenarios'])
    _validate_world(matrix['world'])
    _validate_time_of_day(matrix['time_of_day'])
    _validate_profiles(matrix['profiles'])
    _validate_displays(matrix['displays'])
    _validate_frames(matrix['warmup_frames'], 'warmup_frames')
    _validate_frames(matrix['fixed_view_measured_frames'], 'fixed_view_measured_frames')
    _validate_workloads(matrix['workloads'])


def _require_exact(obj, expected, label):
    if not isinstance(obj, dict):
        raise MatrixError(f'matrix: {label} must be an object')
    keys = set(obj)
    if keys != expected:
        raise MatrixError(f'matrix: {label} missing keys {sorted(expected - keys)}, '
                          f'unexpected keys {sorted(keys - expected)}')


def _validate_renderer(value):
    if not isinstance(value, str) or not value or value != value.strip():
        raise MatrixError('matrix: qualified_renderer must be a non-empty string without '
                          'leading or trailing spaces')


def _validate_timing(floor_ms, target_ms):
    for label, value in (('floor_ms', floor_ms), ('target_ms', target_ms)):
        if type(value) is not float:
            raise MatrixError(f'matrix: {label} must be a float')
    if floor_ms != FLOOR_MS or target_ms != TARGET_MS:
        raise MatrixError(f'matrix: floor_ms must be {FLOOR_MS} and target_ms {TARGET_MS}, '
                          f'got {floor_ms!r} and {target_ms!r}')
    if not floor_ms >= target_ms > 0:
        raise MatrixError('matrix: require floor_ms >= target_ms > 0')


def _validate_presets(scenarios):
    _require_exact(scenarios, set(PRESET_FPS), 'preset_scenarios')
    for preset, fps in PRESET_FPS.items():
        scenario = scenarios[preset]
        _require_exact(scenario, {'preset_revision', 'target_fps'}, f'preset {preset}')
        for key, expected in (('preset_revision', PRESET_REVISION), ('target_fps', fps)):
            if type(scenario[key]) is not int or scenario[key] != expected:
                raise MatrixError(f'matrix: preset {preset} {key} must be {expected}')


def settings_environment(out_dir):
    return dict.fromkeys(SETTINGS_KEYS, str(Path(out_dir) / SETTINGS_NAME))


def settings_overlay_path(out_dir):
    """Match SystemConfig::DefaultUserOverlayPath under the isolated APPDATA/XDG_CONFIG_HOME."""
    folder = 'Luminumbra' if os.name == 'nt' else 'luminumbra'
    return Path(out_dir) / SETTINGS_NAME / folder / 'settings.json'


def settings_overlay(preset):
    """Seed SystemConfig before startup detection. The profile sets scale for this session."""
    return {'settings_schema_version': SETTINGS_SCHEMA_VERSION,
            'user': {'graphics': {'base_preset': preset, 'preset_revision': PRESET_REVISION,
                                  'overrides': {}}}}


def preset_target_ms(preset):
    return round(1000 / PRESET_FPS[preset], 2)


def validate_preset_capture(data, preset):
    """Require the selected base and exactly the profile's session-only scale."""
    render_contract.validate_recorded_preset(data, expected=preset, revision=PRESET_REVISION)
    graphics = data['settings']['effective_render']['graphics']
    session = graphics.get('session_overrides')
    profile = data['profile']['name']
    if (type(graphics['preset_revision']) is not int or graphics.get('saved_overrides') != {}
            or not isinstance(session, dict) or set(session) != {'render_scale'}
            or type(session['render_scale']) not in (float, int)
            or session['render_scale'] != PROFILE_SCALES.get(profile)):
        raise ValueError('graphics_preset: expected only the profile render_scale override')


def _validate_world(world):
    _require_exact(world, WORLD_KEYS, 'world')
    if world['kind'] != 'fresh':
        raise MatrixError(f"matrix: world kind must be 'fresh', got {world['kind']!r}")
    if not isinstance(world['note'], str):
        raise MatrixError('matrix: world note must be a string')


def _validate_time_of_day(value):
    # The client fixes benchmark time of day at 0.04 (main_client.cpp set_time_of_day).
    if type(value) is not float or value != 0.04:
        raise MatrixError(f'matrix: time_of_day must be 0.04 (client-fixed), got {value!r}')


def _validate_profiles(profiles):
    if not isinstance(profiles, list):
        raise MatrixError('matrix: profiles must be a list')
    for profile in profiles:
        _require_exact(profile, PROFILE_KEYS, 'profile')
    ids = [profile['id'] for profile in profiles]
    if sorted(ids, key=str) != sorted(PROFILE_IDS):
        raise MatrixError(f'matrix: profiles must have exactly the ids {list(PROFILE_IDS)}, '
                          f'got {ids!r}')
    for profile in profiles:
        scale = profile['resolution_scale']
        expected = PROFILE_SCALES[profile['id']]
        if type(scale) is not float or scale != expected:
            raise MatrixError(f"matrix: profile {profile['id']!r} resolution_scale must be "
                              f'{expected}')


def _validate_bounded_int(value, minimum, maximum, label):
    if type(value) is not int or not minimum <= value <= maximum:
        raise MatrixError(f'matrix: {label} must be an integer in {minimum}..{maximum}, '
                          f'got {value!r}')


def _validate_displays(displays):
    if not isinstance(displays, list) or not displays:
        raise MatrixError('matrix: displays must be a non-empty list')
    seen = set()
    for display in displays:
        _require_exact(display, DISPLAY_KEYS, 'display')
        display_id = display['id']
        _validate_bounded_int(display['width'], 1, 16384, f'display {display_id!r} width')
        _validate_bounded_int(display['height'], 1, 16384, f'display {display_id!r} height')
        refresh = display['refresh_hz']
        if refresh is not None:
            _validate_bounded_int(refresh, 1, 1000, f'display {display_id!r} refresh_hz')
        expected = f"{display['width']}x{display['height']}"
        if display_id != expected:
            raise MatrixError(f'matrix: display id {display_id!r} must be {expected!r}')
        if display_id in seen:
            raise MatrixError(f'matrix: duplicate display id {display_id!r}')
        seen.add(display_id)


def _validate_frames(value, label):
    if type(value) is not int or not 1 <= value <= 18000:
        raise MatrixError(f'matrix: {label} must be an integer in 1..18000, got {value!r}')


def _validate_workloads(workloads):
    if not isinstance(workloads, list) or not workloads:
        raise MatrixError('matrix: workloads must be a non-empty list')
    seen = set()
    for workload in workloads:
        if not isinstance(workload, dict):
            raise MatrixError('matrix: workload entries must be objects')
        workload_id = workload.get('id')
        if not isinstance(workload_id, str) or WORKLOAD_ID.fullmatch(workload_id) is None:
            raise MatrixError(f'matrix: workload id {workload_id!r} must match [a-z0-9-]+')
        if workload_id in seen:
            raise MatrixError(f'matrix: duplicate workload id {workload_id!r}')
        seen.add(workload_id)
        kind = workload.get('kind')
        if kind == 'fixed_view':
            _validate_fixed_view(workload)
        elif kind == 'traversal':
            _validate_traversal(workload)
        else:
            raise MatrixError(f'matrix: workload {workload_id!r} kind must be fixed_view or '
                              f'traversal, got {kind!r}')


def _require_keys(workload, expected):
    keys = set(workload)
    if keys != expected:
        raise MatrixError(f'matrix: workload {workload.get("id")!r} missing keys '
                          f'{sorted(expected - keys)}, unexpected keys {sorted(keys - expected)}')


def _validate_fixed_view(workload):
    # Recorded operator poses remain valid without an authored-scene binding.
    expected = FIXED_KEYS | ({'pose_source'} if 'pose_source' in workload else set())
    _require_keys(workload, expected)
    pose = workload['pose']
    if pose is not None:
        _validate_pose(pose, workload['id'])
    provenance = workload['pose_provenance']
    if not isinstance(provenance, str) or not provenance:
        raise MatrixError(f'matrix: workload {workload["id"]!r} pose_provenance must be a '
                          'non-empty string')
    if 'pose_source' in workload:
        _validate_pose_source(workload['pose_source'], pose, workload['id'], ROOT)


def _scene_bytes(root):
    path = Path(root) / SCENE_MATRIX
    # Open once, reject devices/FIFOs before reading, and hash/parse the same content.
    descriptor = os.open(path, os.O_RDONLY | getattr(os, 'O_NONBLOCK', 0)
                         | getattr(os, 'O_BINARY', 0))
    with os.fdopen(descriptor, 'rb') as source:
        if not stat.S_ISREG(os.fstat(source.fileno()).st_mode):
            raise MatrixError('matrix: pose_source must name a regular scene document')
        payload = source.read(MAX_SCENE_BYTES + 1)
    if len(payload) > MAX_SCENE_BYTES:
        raise MatrixError('matrix: pose_source scene document exceeds byte cap')
    return payload


def _validate_pose_source(source, pose, workload_id, root):
    _require_exact(source, POSE_SOURCE_KEYS, 'pose_source')
    scene_id, digest = source['scene_id'], source['sha256']
    if not isinstance(scene_id, str) or re.fullmatch(r'[a-z0-9_-]+', scene_id) is None:
        raise MatrixError('matrix: pose_source scene_id must match [a-z0-9_-]+')
    if not isinstance(digest, str) or re.fullmatch(r'[0-9a-f]{64}', digest) is None:
        raise MatrixError('matrix: pose_source sha256 must be 64 lowercase hexadecimal digits')
    _validate_pose(pose, workload_id)
    try:
        payload = _scene_bytes(root)
        document = json.loads(payload.decode('utf-8'), object_pairs_hook=_no_duplicate_keys,
                              parse_constant=_reject_constant)
        # Match the qualification runner's canonical JSON identity, including all
        # scene metadata. Git's Windows CRLF checkout must not change this identity.
        identity = json.dumps(document, sort_keys=True, separators=(',', ':'),
                              allow_nan=False).encode('utf-8')
        if hashlib.sha256(identity).hexdigest() != digest:
            raise MatrixError('matrix: pose_source SHA-256 mismatch')
    except (OSError, UnicodeError, ValueError, RecursionError) as error:
        raise MatrixError(f'matrix: pose_source unavailable or invalid: {error}') from error
    if (not isinstance(document, dict)
            or document.get('schema') != 'luminumbra.scene_matrix.v1'
            or not isinstance(document.get('scenes'), list)):
        raise MatrixError('matrix: pose_source invalid scene matrix')
    matches = [scene for scene in document['scenes']
               if isinstance(scene, dict) and scene.get('id') == scene_id]
    if len(matches) != 1 or matches[0].get('pose_source') != 'explicit':
        raise MatrixError('matrix: pose_source needs exactly one explicit scene')
    body = matches[0].get('scene')
    camera = body.get('camera') if isinstance(body, dict) else None
    if not isinstance(camera, dict):
        raise MatrixError('matrix: pose_source scene camera missing')
    position = camera.get('pos')
    if not isinstance(position, list) or len(position) != 3:
        raise MatrixError('matrix: pose_source scene position missing')
    values = [*position, camera.get('yaw'), camera.get('pitch')]
    if any(type(value) not in (int, float) for value in values):
        raise MatrixError('matrix: pose_source scene camera must contain finite numbers')
    try:
        source_pose = dict(zip(POSE_KEYS, map(float, values)))
    except OverflowError as error:
        raise MatrixError('matrix: pose_source scene camera number out of range') from error
    _validate_pose(source_pose, workload_id)
    if source_pose != pose or body.get('time_of_day') != 0.04:
        raise MatrixError('matrix: pose_source pose/time identity mismatch')


def _validate_pose(pose, workload_id):
    if not isinstance(pose, dict) or set(pose) != set(POSE_KEYS):
        raise MatrixError(f'matrix: workload {workload_id!r} pose must be an object '
                          f'with exactly the keys {list(POSE_KEYS)}')
    for key in POSE_KEYS:
        value = pose[key]
        if type(value) is not float or not math.isfinite(value):
            raise MatrixError(f'matrix: workload {workload_id!r} pose {key} must be a finite '
                              'float')


def _validate_traversal(workload):
    _require_keys(workload, TRAVERSAL_KEYS)
    script = workload['script']
    blocked_by = workload['blocked_by']
    if (script is None) == (blocked_by is None):
        raise MatrixError(f'matrix: traversal {workload["id"]!r} needs exactly one of '
                          'script or blocked_by')
    for label, value in (('script', script), ('blocked_by', blocked_by)):
        if value is not None and (not isinstance(value, str) or not value.strip()):
            raise MatrixError(f'matrix: traversal {workload["id"]!r} {label} must be a non-empty string')
    digest = workload['script_sha256']
    if script is None:
        if digest is not None:
            raise MatrixError(f'matrix: traversal {workload["id"]!r} script_sha256 must be '
                              'null when script is null')
    elif not isinstance(digest, str) or re.fullmatch(r'[0-9a-f]{64}', digest) is None:
        raise MatrixError(f'matrix: traversal {workload["id"]!r} script_sha256 must be '
                          '64 lowercase hexadecimal digits')


def cells(matrix, preset=DEFAULT_PRESET):
    """Expand one preset over the stable workload x profile x display cell ids."""
    scenario = matrix['preset_scenarios'][preset]
    result = []
    for workload in matrix['workloads']:
        fixed = workload['kind'] == 'fixed_view'
        pose = workload.get('pose') if fixed else None
        for profile in matrix['profiles']:
            for display in matrix['displays']:
                result.append(dict(
                    id=f"{workload['id']}.{profile['id']}.{display['id']}",
                    workload=workload['id'],
                    kind=workload['kind'],
                    graphics_preset=preset,
                    preset_revision=scenario['preset_revision'],
                    target_fps=scenario['target_fps'],
                    target_ms=preset_target_ms(preset),
                    profile=profile['id'],
                    resolution_scale=profile['resolution_scale'],
                    display=display['id'],
                    width=display['width'],
                    height=display['height'],
                    refresh_hz=display['refresh_hz'],
                    pose=None if pose is None else dict(pose),
                    pose_provenance=workload['pose_provenance'] if fixed else None,
                    pose_source=dict(workload['pose_source'])
                    if fixed and 'pose_source' in workload else None,
                    script=None if fixed else workload['script'],
                    script_sha256=None if fixed else workload['script_sha256'],
                    blocked_by=None if fixed else workload['blocked_by'],
                    warmup_frames=matrix['warmup_frames'],
                    measured_frames=matrix['fixed_view_measured_frames'] if fixed else None,
                    time_of_day=matrix['time_of_day']))
    return result


def cell_metadata(cell):
    """Fields shared by planned, unevaluated and measured cells."""
    return {key: cell[key] for key in (
        'id', 'workload', 'kind', 'graphics_preset', 'preset_revision', 'target_fps',
        'target_ms', 'profile', 'resolution_scale', 'display', 'width', 'height', 'refresh_hz')}


def scripted_kind(cell):
    return {'cave-walk': 'cave', 'edited-world-tour': 'edit'}.get(cell['workload'])


def traversal_snapshot(cell, root):
    """Check the exact bytes that would be staged for the client and checker."""
    with (Path(root) / cell['script']).open('rb') as source:
        payload = source.read(TRAVERSAL_MAX_BYTES + 1)
    if len(payload) > TRAVERSAL_MAX_BYTES:
        return None, None, 'traversal exceeds 64 KiB'
    digest = hashlib.sha256(payload).hexdigest()
    if digest != cell['script_sha256']:
        return None, digest, 'traversal SHA-256 mismatch'
    try:
        manifest = render_contract.traversal_manifest(payload.decode('utf-8'))
    except ValueError as error:
        return None, digest, f'invalid traversal: {error}'
    kind = scripted_kind(cell)
    if kind != manifest.get('kind'):
        return None, digest, 'traversal kind mismatch (scripted traversal requires v4)'
    if kind and 'commit_and_bake' not in manifest:
        return None, digest, 'missing measured commit and bake checkpoint'
    return payload, digest, None


def readiness(cell, root):
    if cell['kind'] == 'fixed_view':
        if cell['pose'] is None:
            return ('unevaluated', 'pose-unrecorded')
        if cell.get('pose_source') is not None:
            try:
                _validate_pose_source(cell['pose_source'], cell['pose'], cell['workload'], root)
            except MatrixError as error:
                return ('unevaluated', str(error))
        # Confirmation is opt-in: keep authored/unknown provenance pending. The
        # suffix records the native evidence for the exact pose in this matrix.
        provenance = cell.get('pose_provenance')
        prefix = 'native-confirmed:'
        if (not isinstance(provenance, str) or not provenance.startswith(prefix)
                or not provenance[len(prefix):].strip()):
            return ('unevaluated', 'pose-native-unconfirmed')
        return ('ready', None)
    if cell['blocked_by'] is not None:
        return ('unevaluated', f"blocked: {cell['blocked_by']}")
    if cell['script'] is None or not (Path(root) / cell['script']).is_file():
        return ('unevaluated', 'traversal-script-missing')
    return ('ready', None)


def _require_ready(cell, root):
    state, reason = readiness(cell, root)
    if state != 'ready':
        raise MatrixError(f"cell {cell['id']!r} is not ready: {reason}")


def build_command(cell, *, client, artifact, root, recording=False):
    """Return the exact render-benchmark client argv for a ready cell."""
    admit_cell(cell)
    if recording and cell['kind'] == 'fixed_view':
        _validate_pose(cell['pose'], cell['workload'])
        if cell.get('pose_source') is not None:
            _validate_pose_source(cell['pose_source'], cell['pose'], cell['workload'], root)
    else:
        _require_ready(cell, root)
    command = [str(client), '--no-audio', '--no-menu-backdrop', HIDDEN_WINDOW_FLAG,
               '--render-benchmark', str(artifact), '--render-benchmark-schema',
               'v4' if scripted_kind(cell) else 'v3',
               '--capture-size', f"{cell['width']}x{cell['height']}",
               '--perf-profile', cell['profile'],
               '--render-benchmark-warmup', str(cell['warmup_frames'])]
    if cell['kind'] == 'fixed_view':
        pose = cell['pose']
        command += ['--render-benchmark-frames', str(cell['measured_frames']),
                    '--cam-pos', f"{pose['x']!r},{pose['y']!r},{pose['z']!r}",
                    '--cam-yaw', repr(pose['yaw']),
                    '--cam-pitch', repr(pose['pitch'])]
    else:
        command += ['--traversal', str(Path(root) / cell['script'])]
    return command


def checker_command(cell, *, artifact, verdict, qualified_renderer, root, python):
    """Return the validate_render_capture.py argv that checks a ready cell's artifact."""
    _require_ready(cell, root)
    command = [str(python), str(Path(root) / VALIDATOR), str(artifact),
               '--qualified-renderer', qualified_renderer,
               '--graphics-preset', cell['graphics_preset'],
               '--profile', cell['profile'],
               f"--width={cell['width']}", f"--height={cell['height']}",
               f"--warmup-frames={cell['warmup_frames']}",
               '--workload-kind', scripted_kind(cell) or cell['kind']]
    if cell['kind'] == 'fixed_view':
        pose = cell['pose']
        # nargs=3 cannot use --position=value. Expand exponents to decimals so
        # argparse recognises negative components as values rather than options.
        command += ['--position', *(format(Decimal(repr(pose[key])), 'f')
                                     for key in ('x', 'y', 'z')),
                    f"--yaw={pose['yaw']!r}", f"--pitch={pose['pitch']!r}",
                    f"--tod={cell['time_of_day']!r}",
                    f"--frames={cell['measured_frames']}",
                    '--require-geometry', '--require-settled']
    else:
        command += ['--traversal', str(Path(root) / cell['script'])]
    if scripted_kind(cell):
        return command + ['--require-checkpoint']
    return command + ['--enforce-floor', '--verdict-out', str(verdict)]
