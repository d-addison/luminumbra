#!/usr/bin/env python3
"""Bounded world-matrix measurements and independently approved receipt evidence."""
import hashlib
import json
import re
import tempfile
from argparse import Namespace
from pathlib import Path

import fixture_paths
import perf
import render_budget
import render_contract
import run_qualification as qualification
import validate_render_capture

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_MATRIX = ROOT / 'tools/perf/qualification/far-budgets.json'
SCHEMA = 'luminumbra.far_budget_matrix.v2'
INDEX_SCHEMA = 'luminumbra.far_budget_evidence.v2'
DIAGNOSTICS_FLAG = '--far-ladder-diagnostics'
DIAGNOSTICS_OVERRIDE = 'cli:' + DIAGNOSTICS_FLAG
WORLDS = ('default', 'mountains', 'cave-dense', 'edited')
PROFILES = ('quality', 'performance')
DISPLAYS = ('3840x1600', '3440x1440')
WORKLOADS = ('settled', 'traversal')
WORK = ('build_attempts', 'dispatched', 'completed', 'upload_attempts', 'uploaded',
        'upload_bytes', 'successful_upload_bytes', 'rejected', 'evicted')
# 32 captures, each with at most 36000 budget rows and five tiers. JSON depth,
# capture byte limits and frame limits are shared with the existing render tools.
MAX_MATRIX_BYTES = 1024 * 1024
MAX_SCRIPT_BYTES = 64 * 1024
# Index summaries include distributions for 32 cells; source captures are read
# one cell at a time under the existing capture bound, never accumulated.
MAX_INDEX_BYTES = 16 * 1024 * 1024
APPROVAL_SCHEMA = 'luminumbra.far_budget_approval.v1'
LIMITS_SCHEMA = 'luminumbra.far_budget_limits.v1'
HEADLESS_TIMING = 'luminumbra.far_budget_headless_timing.v1'
STREAMING = {'builds': 'build_attempts', 'uploads': 'upload_attempts', 'upload_bytes': 'upload_bytes'}
APPROVAL_HASHES = ('matrix_sha256', 'baseline_sha256', 'limits_sha256',
                   'client_sha256', 'build_manifest_sha256', 'systems_config_sha256')


class LimitsApprovalError(ValueError):
    """The selected limits are outside the owner-reviewed release policy."""


def validate_approval(approval, revision):
    """The operator supplies owner-reviewed authority separately from the receipt.

    The reviewed executable/configuration pair identifies the installed limits;
    a receipt cannot approve its own profile or substitute candidate cap values.
    """
    exact(approval, ('schema', 'revision', 'profile_id', *APPROVAL_HASHES), 'budget approval')
    if approval['schema'] != APPROVAL_SCHEMA:
        raise ValueError('unsupported budget approval schema')
    if (not isinstance(revision, str) or re.fullmatch('[0-9a-f]{40}', revision) is None or
            approval['revision'] != revision):
        raise ValueError('budget approval revision differs from expected candidate')
    validate_profile(approval['profile_id'])
    for key in APPROVAL_HASHES:
        sha(approval[key], 'budget approval ' + key)


def validate_profile(profile):
    if (not isinstance(profile, str) or re.fullmatch('[a-z0-9][a-z0-9._-]{0,127}', profile) is None or
            profile in ('legacy', 'development', 'unavailable')):
        raise ValueError('approved budget profile identity unavailable')


def reviewed_limits(payload, approval, revision, matrix):
    """Only an independently pinned, reviewed production file may supply ceilings."""
    validate_approval(approval, revision)
    if approval['limits_sha256'] != digest(payload):
        raise LimitsApprovalError('reviewed limits identity mismatch')
    limits = decode(payload)
    exact(limits, ('schema', 'status', 'run_kind', 'profile_id', 'baseline_sha256',
                   'matrix_sha256', 'tiers', 'global_caps'), 'far budget limits')
    if (limits['schema'] != LIMITS_SCHEMA or limits['status'] != 'reviewed' or
            limits['run_kind'] != 'production'):
        raise LimitsApprovalError('enforcement requires reviewed production limits')
    for key in ('profile_id', 'baseline_sha256', 'matrix_sha256'):
        if limits[key] != approval[key]:
            raise LimitsApprovalError('reviewed limits differ from approval: ' + key)
    if limits['matrix_sha256'] != digest(canonical(matrix)):
        raise LimitsApprovalError('reviewed limits require the approved matrix')
    tiers = limits['tiers']
    if not isinstance(tiers, list) or len(tiers) != 5:
        raise ValueError('limits require V1 through V5')
    for tier, caps in enumerate([limits['global_caps'], *tiers]):
        fields = ('resident_bytes', *STREAMING)
        exact(caps, ('tier', *fields) if tier else fields, 'far budget caps')
        if tier:
            render_contract.integer(caps['tier'], 'tier', tier, tier)
        for key in fields:
            render_contract.integer(caps[key], key, 0, 2**64 - 1)
    return limits


def observations(index):
    """Use the same phase, tier and frame-aggregate counters in both directions."""
    for cell in index['cells']:
        phases = cell['metrics']['phases']
        for name in ('cold_or_settling', 'measured'):
            phase = phases[name]
            if not phase or len(phase['tiers']) != 5:
                raise ValueError('missing budget phase or tiers: ' + cell['id'])
            for tier, sample in enumerate([phase, *phase['tiers']]):
                if tier:
                    render_contract.integer(sample['tier'], 'tier', tier, tier)
                    memory = sample['memory_peaks']
                    resident = max(memory['total_bytes'], memory['peak_bytes'])
                else:
                    # Simultaneous sums, never the sum of independent peaks.
                    resident = phase['combined_resident_peak_bytes']
                yield cell['id'], name, tier, dict(resident_bytes=resident, **{
                    key: sample['work'][counter]['max'] for key, counter in STREAMING.items()})


def observed_maxima(index):
    maxima = [{} for _ in range(6)]
    for _, _, tier, observed in observations(index):
        for key, value in observed.items():
            maxima[tier][key] = max(maxima[tier].get(key, 0), value)
    return maxima


def propose_limits(index, baseline_sha256, profile):
    """One conservative profile across all worlds, displays and render profiles."""
    validate_profile(profile)
    maxima = observed_maxima(index)
    return dict(schema=LIMITS_SCHEMA, status='proposed', run_kind=index['run_kind'],
                matrix_sha256=index['matrix_sha256'], baseline_sha256=baseline_sha256,
                profile_id=profile, global_caps=maxima[0],
                tiers=[dict(tier=i, **maxima[i]) for i in range(1, 6)])


def enforce(index, matrix, root, payload, approval, revision, *, acceptance=False):
    """Bind independent approval and replay source measurements before comparison."""
    validate_index(index, matrix, allow_headless=not acceptance)
    limits = reviewed_limits(payload, approval, revision, matrix)
    verify_sources(index, matrix, root, approval=approval, require_saved=acceptance)
    return _overages(index, limits)


def _overages(index, limits):
    caps = [limits['global_caps'], *limits['tiers']]
    failures = []
    for cell, phase, tier, observed in observations(index):
        for key, value in observed.items():
            allowed = caps[tier][key]
            if value > allowed:
                label = f'V{tier}' if tier else 'global'
                failures.append(f'{cell} {phase} {label} {key}: {value} > {allowed}')
    return failures


def validate_index(index, matrix, *, calibration=False, allow_headless=False):
    """Reject omitted, duplicated, reordered or failed cells before reading sources."""
    if not isinstance(index, dict) or index.get('schema') != INDEX_SCHEMA:
        raise ValueError('missing or unsupported far budget evidence index')
    kind = 'calibration' if calibration else 'production'
    if index.get('run_kind') != kind:
        raise ValueError('far budget requires a separate ' + kind + ' run')
    if (index.get('state') != 'complete' or type(index.get('group_count')) is not int or
            index['group_count'] != 16 or index.get('matrix') != matrix or
            index.get('matrix_sha256') != digest(canonical(matrix)) or
            digest(canonical(index['matrix'])) != index['matrix_sha256']):
        raise ValueError('incomplete or stale far budget evidence matrix')
    expected = cells(matrix)
    observed = index.get('cells')
    if not isinstance(observed, list) or len(observed) != len(expected):
        raise ValueError('far budget evidence requires every matrix cell')
    for actual, cell in zip(observed, expected):
        if (not isinstance(actual, dict) or any(actual.get(key) != value for key, value in cell.items()) or
                actual.get('state') != 'complete' or actual.get('reasons') != []):
            raise ValueError('failed, incomplete or mismatched far budget cell: ' + cell['id'])
        if actual.get('run_kind') != kind:
            raise ValueError(f"far budget cell requires {kind} evidence: {cell['id']}")
        verdict = actual.get('verdict')
        floor = verdict.get('floor') if isinstance(verdict, dict) else None
        if (not isinstance(floor, dict) or
                floor.get('limit_ms') != render_budget.FLOOR_MS or
                type(floor.get('p99_ms')) not in (int, float) or
                not 0 <= floor['p99_ms'] <= render_budget.FLOOR_MS):
            raise ValueError('far budget timing check failed: ' + cell['id'])
        if (allow_headless and verdict.get('schema') == HEADLESS_TIMING and
                floor.get('verdict') == 'unqualified' and uses_script(cell) and
                cell['world'] in ('cave-dense', 'edited')):
            continue
        if verdict.get('schema') != render_budget.VERDICT_SCHEMA or not render_budget.verdict_passes(verdict):
            raise ValueError('far budget timing check failed: ' + cell['id'])


def qualify_receipt(section, root, approval, revision):
    """Recheck reporter inputs; summary claims alone never qualify acceptance.

    Baseline bytes and all profile identities are pinned by independent owner
    approval. No budget numbers are selected here. Missing dependency contracts
    (including committed edits/all-tier bake) retain the measurement refusals.
    """
    validate_approval(approval, revision)
    matrix = load_matrix()
    if approval['matrix_sha256'] != digest(canonical(matrix)):
        raise ValueError('approved matrix differs from current qualification matrix')
    for key in ('profile_id', 'limits_sha256', 'baseline_sha256'):
        if section.get(key) != approval[key]:
            raise ValueError('budget profile or approval identity mismatch: ' + key)
    if section.get('approval_sha256') != digest(canonical(approval)):
        raise ValueError('budget approval identity mismatch')
    baseline = read(root, section.get('baseline'), MAX_INDEX_BYTES)
    if digest(baseline) != approval['baseline_sha256']:
        raise ValueError('approved baseline identity mismatch')
    validate_index(decode(baseline), matrix)
    index = decode(read(root, section.get('evidence'), MAX_INDEX_BYTES))
    payload = read(root, section.get('limits'), MAX_MATRIX_BYTES)
    violations = enforce(index, matrix, root, payload, approval, revision, acceptance=True)
    if violations:
        raise ValueError('far budget exceeded: ' + violations[0])


def verify_sources(index, matrix, root, *, approval=None, require_saved=False):
    """Replay each validated index cell against its retained bytes and native receipt."""
    import run_far_budget as runner

    calibration = index['run_kind'] == 'calibration'
    # The reporter records an absolute original source root. It may name only a
    # subtree of the receipt evidence root; never follow it to arbitrary storage.
    source_reference = index.get('evidence_root')
    if not isinstance(source_reference, str) or not source_reference:
        raise ValueError('missing far budget source root')
    source_root = Path(source_reference)
    if not source_root.is_absolute():
        raise ValueError('far budget source root must identify the original runner directory')
    try:
        relative = fixture_paths.contain_path(root, source_root).relative_to(root.resolve())
    except ValueError as error:
        raise ValueError('far budget source root outside receipt evidence root') from error
    # Preserve lexical spelling for custody and use the shared contained reader
    # for every source. Junction/symlink escapes are refused on both platforms.
    worlds = {world['id']: world for world in matrix['worlds']}
    for actual, cell in zip(index['cells'], cells(matrix)):
        world = worlds[cell['world']]
        if actual.get('fixture_sha256') != fixture_identity(world):
            raise ValueError('far budget fixture identity mismatch: ' + cell['id'])
        sources = actual.get('sources')
        exact(sources, ('capture', 'retained', 'receipt'), 'far budget sources')
        snapshots = {}
        selected = runner.paths(source_root, cell)
        for key in ('capture', 'retained', 'receipt'):
            source = sources[key]
            exact(source, ('path', 'sha256'), 'far budget source')
            reference = selected[key].relative_to(source_root).as_posix()
            if source['path'] != reference:
                raise ValueError('far budget source path mismatch')
            payload = read(root, (relative / reference).as_posix(),
                           qualification.MAX_FILE_BYTES if key == 'receipt' else qualification.MAX_CAPTURE_BYTES)
            if digest(payload) != source['sha256']:
                raise ValueError('far budget source identity mismatch')
            snapshots[key] = payload
        process = runner.custody(source_root, cell, snapshots)
        if (actual.get('process') != process or
                actual.get('capture_sha256') != digest(snapshots['capture'])):
            raise ValueError('far budget process or capture summary mismatch')
        for key, observed in (('client_sha256', process['client']['sha256']),
                              ('build_manifest_sha256', process['client']['build_manifest_sha256']),
                              ('systems_config_sha256', process['systems_config']['sha256'])):
            if approval is not None and observed != approval[key]:
                raise ValueError('unapproved executable/configuration identity: ' + key)
        data = runner.checked_capture(source_root, matrix, cell, world, snapshots, calibration=calibration)
        reasons = dependencies(world, cell, require_saved=require_saved)
        if reasons:
            raise ValueError('far budget dependency unavailable: ' + '; '.join(reasons))
        # Snapshot the verified traversal bytes for the path-based validator.
        # A single private, closed file of at most 64 KiB is live at a time;
        # Windows never reads an open NamedTemporaryFile or removes open files.
        if uses_script(cell):
            text = fixture_paths.decode_text(read(ROOT, world['script'], MAX_SCRIPT_BYTES))
            workload = data.get('workload')
            if (digest(text.encode('utf-8')) != world['script_sha256'] or
                    not isinstance(workload, dict) or workload.get('script') != text):
                raise ValueError('far budget embedded traversal differs from pinned fixture')
            with tempfile.TemporaryDirectory(prefix='far-budget-traversal-') as directory:
                traversal = Path(directory) / 'workload.traversal'
                traversal.write_bytes(text.encode('utf-8'))
                checked = evaluate(data, matrix, cell, world, traversal, calibration=calibration)
        else:
            checked = evaluate(data, matrix, cell, world, calibration=calibration)
        if checked['state'] != 'complete' or any(canonical(actual.get(key)) != canonical(value) for key, value in checked.items()):
            raise ValueError('far budget timing/coverage evidence failed or summary differs: ' + cell['id'])


def digest(payload):
    return hashlib.sha256(payload).hexdigest()


def canonical(value):
    return (json.dumps(value, sort_keys=True, separators=(',', ':'),
                       ensure_ascii=True, allow_nan=False) + '\n').encode('utf-8')


def unique_object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError('duplicate JSON key: ' + key)
        result[key] = value
    return result


def decode(payload):
    text = payload.decode('utf-8-sig')
    qualification.check_host_json_depth(text)
    def refuse_constant(value):
        raise ValueError('non-finite JSON constant: ' + value)
    return json.loads(text, object_pairs_hook=unique_object, parse_constant=refuse_constant)


def read(root, reference, limit):
    path = fixture_paths.resolve_reference(root, reference, max_depth=32)
    return fixture_paths.read_bytes(root, path, limit=limit)


def exact(value, keys, label):
    if not isinstance(value, dict) or set(value) != set(keys):
        raise ValueError(label + ': missing or unknown fields')


def sha(value, label):
    if not isinstance(value, str) or re.fullmatch('[0-9a-f]{64}', value) is None:
        raise ValueError(label + ': expected SHA-256')


def validate_matrix(matrix):
    exact(matrix, ('schema', 'renderer', 'profiles', 'displays', 'worlds', 'workloads',
                   'warmup_frames', 'measured_frames'), 'matrix')
    if (matrix['schema'] != SCHEMA or matrix['renderer'] != qualification.CANONICAL_RENDERER or
            matrix['profiles'] != list(PROFILES) or matrix['displays'] != list(DISPLAYS) or
            matrix['workloads'] != list(WORKLOADS) or
            type(matrix['warmup_frames']) is not int or matrix['warmup_frames'] != 400 or
            type(matrix['measured_frames']) is not int or matrix['measured_frames'] != 240):
        raise ValueError('matrix must retain every contracted profile, display and workload')
    worlds = matrix['worlds']
    if not isinstance(worlds, list) or len(worlds) != len(WORLDS):
        raise ValueError('matrix requires every world/profile/display group')
    if [world.get('id') if isinstance(world, dict) else None for world in worlds] != list(WORLDS):
        raise ValueError('matrix requires every world/profile/display group in canonical order')
    for world in worlds:
        exact(world, ('id', 'preset', 'preset_revision', 'preset_identity', 'content_identity',
                      'content_identity_placeholder', 'seed', 'inputs', 'script', 'script_sha256',
                      'pose', 'recipe', 'blocked_by'), 'world')
        if world['preset'] != {'cave-dense': 'cave_dense', 'edited': 'default'}.get(world['id'], world['id']):
            raise ValueError('world preset differs')
        if type(world['preset_revision']) is not int or world['preset_revision'] != 9:
            raise ValueError('world preset revision differs')
        render_contract.integer(world['seed'], 'seed', 0, 2**32 - 1)
        for key, pattern in (('preset_identity', '[0-9a-f]{16}'),
                             ('content_identity', '0|[1-9][0-9]{0,19}')):
            value = world[key]
            if value is not None and (not isinstance(value, str) or re.fullmatch(pattern, value) is None):
                raise ValueError('invalid world ' + key)
        if world['content_identity'] is not None and int(world['content_identity']) > 2**64 - 1:
            raise ValueError('world content identity exceeds uint64')
        # The traversal header always needs a decimal value. No uint64 is reserved.
        if type(world['content_identity_placeholder']) is not bool:
            raise ValueError('content identity placeholder marker must be boolean')
        if world['content_identity_placeholder'] and world['blocked_by'] is None:
            raise ValueError('placeholder world content identity requires a blocked_by reason')
        inputs = world['inputs']
        if not isinstance(inputs, dict) or not 1 <= len(inputs) <= 32:
            raise ValueError('missing or excessive fixture inputs')
        required = {'worlds/atlas/presets/' + world['preset'] + '.json', 'data/common/atlas_biomes.json'}
        if not required.issubset(inputs):
            raise ValueError('fixture must pin preset and referenced biome data')
        for path, identity in inputs.items():
            fixture_paths.reference_parts(path)
            sha(identity, 'fixture input')
        script, identity = world['script'], world['script_sha256']
        if script is not None:
            fixture_paths.reference_parts(script)
            sha(identity, 'traversal')
        elif identity is not None:
            raise ValueError('missing script cannot have an identity')
        reason = world['blocked_by']
        if reason is not None and (not isinstance(reason, str) or not reason.strip() or len(reason) > 1024):
            raise ValueError('invalid dependency reason')
        recipe = world['recipe']
        if world['id'] == 'edited':
            exact(recipe, ('edits',), 'recipe')
            edits = recipe['edits']
            if not isinstance(edits, list) or not 1 <= len(edits) <= 64:
                raise ValueError('recipe requires 1..64 ordered edits')
            for edit in edits:
                exact(edit, ('op', 'x', 'y', 'z', 'radius'), 'recipe edit')
                if edit['op'] not in ('dig', 'fill'):
                    raise ValueError('invalid recipe operation')
                for key in ('x', 'y', 'z'):
                    render_contract.number(edit[key], 'recipe ' + key, -32000)
                    if edit[key] > 32000:
                        raise ValueError('recipe coordinate outside supported bounds')
                render_contract.number(edit['radius'], 'recipe radius')
                if not 0 < edit['radius'] <= 16:
                    raise ValueError('recipe radius outside supported bounds')
        elif recipe is not None:
            raise ValueError('generation world cannot have a recipe')
        pose = world['pose']
        if pose is not None:
            exact(pose, ('x', 'y', 'z', 'yaw', 'pitch'), 'pose')
            for key, value in pose.items():
                render_contract.number(value, 'pose ' + key, -32000)
                if abs(value) > (89.99 if key == 'pitch' else 32000):
                    raise ValueError('pose outside supported bounds')


def load_matrix(path=DEFAULT_MATRIX):
    path = Path(path).absolute()
    matrix = decode(fixture_paths.read_bytes(path.parent, path, limit=MAX_MATRIX_BYTES))
    validate_matrix(matrix)
    return matrix


def cells(matrix):
    validate_matrix(matrix)
    return [dict(id='.'.join((world['id'], profile, display, workload)),
                 world=world['id'], profile=profile, display=display, workload=workload,
                 phases=['cold', 'settled' if workload == 'settled' else 'traversal'])
            for world in matrix['worlds'] for profile in PROFILES for display in DISPLAYS
            for workload in WORKLOADS]


def fixture_identity(world):
    return digest(canonical(world))


def uses_script(cell):
    # A fixed view in fresh storage would measure pristine terrain for edited.
    return cell['workload'] == 'traversal' or cell['world'] == 'edited'


def dependencies(world, cell, root=ROOT, *, require_saved=False):
    """Missing pins are incomplete; present but invalid/escaping inputs are refused."""
    reasons = []
    for reference, expected in sorted(world['inputs'].items()):
        try:
            payload = read(root, reference, MAX_MATRIX_BYTES)
        except FileNotFoundError:
            reasons.append('missing fixture input: ' + reference)
            continue
        if digest(canonical(decode(payload))) != expected:
            raise ValueError('fixture input identity differs: ' + reference)
    if world['blocked_by'] is not None:
        reasons.append(world['blocked_by'])
    if any(world[key] is None for key in ('preset_identity', 'content_identity')):
        reasons.append('native preset/content identity unavailable')
    if cell['workload'] == 'settled':
        if world['pose'] is None:
            reasons.append('settled pose unavailable')
    if uses_script(cell) and world['script'] is None:
        reasons.append('traversal unavailable')
    elif uses_script(cell):
        try:
            payload = read(root, world['script'], MAX_SCRIPT_BYTES)
        except FileNotFoundError:
            reasons.append('traversal missing')
        else:
            # Match pinned text on CRLF checkouts without changing the script itself.
            text = fixture_paths.decode_text(payload)
            if digest(text.encode('utf-8')) != world['script_sha256']:
                raise ValueError('traversal identity differs')
            manifest = render_contract.traversal_manifest(text)
            for key in ('preset', 'preset_revision', 'preset_identity', 'content_identity', 'seed'):
                if world[key] is not None and manifest[key] != world[key]:
                    raise ValueError('traversal fixture differs: ' + key)
            if manifest.get('kind', 'traversal') != script_kind(world):
                raise ValueError('traversal kind differs from world')
            if world['id'] == 'edited':
                check_recipe(world, manifest)
            if script_kind(world) in ('cave', 'edit') and 'commit_and_bake' not in manifest:
                reasons.append('missing measured snapshot commit and all-tier bake')
    if require_saved and world['content_identity_placeholder']:
        reasons.append('placeholder world identity')
    return list(dict.fromkeys(reasons))


def script_kind(world):
    return {'edited': 'edit', 'cave-dense': 'cave'}.get(world['id'], 'traversal')


def check_recipe(world, manifest):
    actions = [dict(op=a['name'], **dict(zip(('x', 'y', 'z'), a['position'])), radius=a['radius'])
               for a in manifest['actions']]
    if actions != world['recipe']['edits']:
        raise ValueError('traversal actions differ from ordered recipe')


def distribution(values, unit):
    result = perf.summarize(values, unit)
    result.pop('samples')
    return result


def summarize_rows(rows):
    result = {'frames': len(rows), 'render_wall_ms': distribution([r['render_wall_ms'] for r in rows], 'ms'),
              'tiers': [], 'combined_resident_peak_bytes': max(sum(t['memory']['total_bytes'] for t in r['tiers']) for r in rows)}
    result['resident_peaks'] = {key: max(sum(t['memory'][key] for t in row['tiers']) for row in rows)
                                for key in ('cpu_bytes', 'gpu_bytes', 'total_bytes')}
    for index in range(5):
        tiers = [row['tiers'][index] for row in rows]
        result['tiers'].append(dict(tier=index + 1,
            memory_peaks={key: max(t['memory'][key] for t in tiers)
                          for key in ('cpu_bytes', 'gpu_bytes', 'total_bytes', 'peak_bytes', 'admission_refusals')},
            work={key: distribution([t['work'][key] for t in tiers], 'bytes' if 'bytes' in key else 'count') for key in WORK},
            draws={key: distribution([t[key] for t in tiers], 'count')
                   for key in ('draws', 'indices', 'draw_refusals')}))
    result['work'] = {key: distribution([sum(t['work'][key] for t in r['tiers']) for r in rows],
                                        'bytes' if 'bytes' in key else 'count') for key in WORK}
    return result


def eviction_order(rows):
    """First observed eviction frames; ties do not establish horizon-first eviction."""
    return dict(horizon_first_frame=next((row['render_frame'] for row in rows
                                         if row['tiers'][4]['work']['evicted'] > 0), None),
                inner_first_frame=next((row['render_frame'] for row in rows
                                       if any(t['work']['evicted'] > 0 for t in row['tiers'][:4])), None))


def measurements(data, *, settled_start=None):
    if not isinstance(data.get('far_budget'), dict):
        raise ValueError('far budget evidence is missing')
    perf.require_hardware_gl_renderer(data)
    render_contract.validate_far_budget(data)
    rows = data['far_budget']['frames']
    grouped = {'cold_or_settling': [], 'measured': []}
    for row in rows:
        phase = row['phase']
        # Retain the whole scripted setup when measuring the final held window.
        if settled_start is not None and phase == 'measured' and row['timing_frame'] < settled_start:
            phase = 'cold_or_settling'
        grouped[phase].append(row)
    phases = {name: summarize_rows(group) if group else None for name, group in grouped.items()}
    # Timing results can arrive later. Only timing_frame identifies the originating
    # sample; render_frame or list position must never substitute for this key.
    timings = {row['frame']: row for row in data['frame_samples']}
    hitches = []
    for row in rows:
        timing = timings.get(row['timing_frame'])
        if timing is not None and timing['frame_wall_ms'] > render_budget.FLOOR_MS:
            hitches.append(dict(timing_frame=timing['frame'], render_frame=row['render_frame'],
                frame_wall_ms=timing['frame_wall_ms'], event=row['event'],
                tiers=[dict(tier=tier['tier'], work=tier['work'], draws=tier['draws']) for tier in row['tiers']]))
    fills = []
    for fill in data['far_budget']['fills']:
        origin, accepted = fill['origin_ms'], fill['accepted_ms']
        fills.append(dict(fill, elapsed_from_origin_ms=None if fill['completed_ms'] is None else fill['completed_ms'] - origin,
                          elapsed_from_acceptance_ms=None if accepted is None or fill['completed_ms'] is None else fill['completed_ms'] - accepted,
                          tier_elapsed_ms=[None if value is None else value - origin for value in fill['tier_completed_ms']]))
    return dict(phases=phases, fills=fills, hitches=hitches, eviction_order=eviction_order(rows))


def validate_authority(data, *, calibration):
    """Check the requested run against the validated override, binding and measured frames."""
    far = data.get('far_world')
    if not far or not far.get('frames'):
        raise ValueError('missing far mode evidence')
    binding = far.get('diagnostics_binding')
    active = data['debug_overrides']['active']  # render_contract also checks the declaration.
    if not binding:
        raise ValueError('missing far ladder diagnostics binding')
    if binding['refused'] or binding['refusal'] != 'None' or binding['error']:
        raise ValueError(f"far ladder binding refused ({binding['refusal']}): {binding['error']}")
    if calibration:
        if (active.get(DIAGNOSTICS_OVERRIDE) != 'true' or not binding['attached'] or
                not binding['epoch']):
            raise ValueError('calibration requires attached far ladder diagnostics')
    elif DIAGNOSTICS_OVERRIDE in active or binding['enabled'] or binding['epoch']:
        raise ValueError('diagnostic evidence cannot qualify as a production run')

    session = binding if calibration else far.get('session_binding')
    if session is not None and (not session['attached'] or not session['epoch'] or
                                session['refused'] or session['refusal'] != 'None' or session['error']):
        raise ValueError('session authority requires an attached far ladder binding')
    for row in far['frames']:
        if (row['requested_mode'] != 'ladder' or row['effective_mode'] != 'ladder' or
                row['refusal'] != 'None' or row['submission_refusal'] != 'None' or row['suppressed']):
            raise ValueError('Legacy fallback or refused far submission cannot qualify')
        if session is not None:
            if row.get('authority_kind') != 'session' or row['world_epoch'] != session['epoch']:
                raise ValueError('expected session authority at the attached epoch')
            # A traversal can include streaming work. Require fresh authority without
            # applying the settled view's empty-queue rule to a moving camera.
            perf._validate_far_authority(row, ladder_baseline=True)
        elif row.get('authority_kind') == 'session' or int(row['content_identity']) == 0:
            raise ValueError('production requires a bound session or a nonzero far fixture identity')
    return session


def validate_edits(data, matrix, cell, world):
    """V4 validation has already checked every edit tick, success and modified chunk count."""
    workload = data['workload']
    manifest = render_contract.traversal_manifest(workload['script'])
    check_recipe(world, manifest)
    checkpoint = workload['checkpoint']
    rows = data['far_budget']['frames']
    if not any(row['timing_frame'] is not None and
               row['timing_frame'] > checkpoint['frame'] and
               row['current_coverage'] for row in rows):
        raise ValueError('no all-tier coverage after committed edits')
    if cell['workload'] != 'settled':
        return None
    count = matrix['measured_frames']
    if data['frames'] - checkpoint['tick'] < count:
        raise ValueError('edited settled window must follow the final edit and bake')
    pose = world['pose']
    first = data['frame_samples'][-count]['frame']
    for camera, observation, far in zip(workload['camera_samples'][-count:],
                                         workload['observations'][-count:],
                                         data['far_world']['frames'][-count:]):
        if (camera['position'] + [camera['yaw'], camera['pitch']] !=
                [pose[k] for k in ('x', 'y', 'z', 'yaw', 'pitch')] or
                not observation['settled'] or not far['coverage_settled'] or
                any(far['streaming'].values())):
            raise ValueError('edited settled camera or queues differ')
    tail = [row for row in rows if row['timing_frame'] is not None and row['timing_frame'] >= first]
    if len({row['timing_frame'] for row in tail}) != count or not all(row['current_coverage'] for row in tail):
        raise ValueError('edited settled window lacks all-tier coverage')
    return first


def validate_capture(data, matrix, cell, world, traversal=None, *, calibration=False):
    """Check fixture, authority and observations independently of performance verdicts."""
    if world['id'] != cell['world']:
        raise ValueError('capture world differs from cell')
    width, height = map(int, cell['display'].split('x'))
    if (data['profile']['name'] != cell['profile'] or data['width'] != width or data['height'] != height or
            data['warmup_frames'] != matrix['warmup_frames']):
        raise ValueError('capture profile/display/warmup differs from cell')
    expected = {key: world[key] for key in ('preset', 'preset_revision', 'preset_identity', 'content_identity', 'seed')}
    if any(value is None for value in expected.values()):
        raise ValueError('capture cannot bind unavailable native fixture identities')
    fixed = not uses_script(cell)
    expected['kind'] = 'fixed_view' if fixed else script_kind(world)
    if fixed and data['frames'] != matrix['measured_frames']:
        raise ValueError('settled frame count differs')
    render_contract.validate(data, matrix['renderer'], traversal=traversal, workload=expected,
                             ladder_baseline=fixed, far_observation=True)
    if fixed:
        pose = world['pose']
        if pose is None:
            raise ValueError('settled pose unavailable')
        validate_render_capture.validate(data, Namespace(
            position=[pose[key] for key in ('x', 'y', 'z')], yaw=pose['yaw'], pitch=pose['pitch'],
            tod=0.04, fov=qualification.EXPECTED_FOV, qualified_renderer=matrix['renderer'],
            traversal=None, require_geometry=True, require_settled=True, require_camera_chunk=True,
            require_controller=False, require_distinct_controller=False, ladder_baseline=True))
    if expected['kind'] in ('cave', 'edit') and 'checkpoint' not in data['workload']:
        raise ValueError('missing measured checkpoint')
    session = validate_authority(data, calibration=calibration)
    settled_start = None
    if world['id'] == 'edited':
        if not isinstance(data.get('far_budget'), dict):
            raise ValueError('far budget evidence is missing')
        settled_start = validate_edits(data, matrix, cell, world)
    metrics = measurements(data, settled_start=settled_start)
    if expected['kind'] in ('cave', 'edit'):
        metrics['checkpoint'] = data['workload']['checkpoint']
    if world['id'] == 'edited':
        actions = data['workload']['actions']
        metrics['edits'] = dict(scope='committed', actions=len(actions), last_tick=actions[-1]['tick'],
                                settled_start_frame=settled_start)
    if metrics['phases']['cold_or_settling'] is None:
        raise ValueError('cold/settling phase is missing')
    if metrics['phases']['measured'] is None:
        raise ValueError('measured phase is missing')
    for row in data['far_budget']['frames']:
        if session is not None and row['accepted'] and (
                row['world_epoch'] != session['epoch'] or
                not row['target_serial']):
            raise ValueError('accepted budget cohort lacks the attached session epoch or target')
        for tier in row['tiers']:
            memory = tier['memory']
            # The pool peak can lag an independently sampled allocation.
            if memory['cpu_bytes'] + memory['gpu_bytes'] != memory['total_bytes']:
                raise ValueError('tier memory components do not reconcile')
    return metrics, settled_start


def evaluate(data, matrix, cell, world, traversal=None, *, calibration=False):
    metrics, settled_start = validate_capture(data, matrix, cell, world, traversal, calibration=calibration)
    if settled_start is not None:
        samples = data['frame_samples'][-matrix['measured_frames']:]
        wall = distribution([row['frame_wall_ms'] for row in samples], 'ms')
        wall['unavailable_count'] = 0
        data = dict(data, frames=len(samples), distribution={'frame_wall_ms': wall})
    if (data['schema'] == render_contract.WORKLOAD_SCHEMA and
            data['settings']['effective_render']['window_mode'] == 'headless'):
        # Preserve the p99 guard for far measurements without issuing a native
        # render verdict. The acceptance reader rejects this distinct schema.
        p99 = data['distribution']['frame_wall_ms']['p99']
        floor = dict(schema=HEADLESS_TIMING, frames=data['frames'],
                     floor=dict(limit_ms=render_budget.FLOOR_MS, p99_ms=p99, verdict='unqualified'))
        passed = p99 <= render_budget.FLOOR_MS
    else:
        floor = render_budget.evaluate(data)
        passed = render_budget.verdict_passes(floor)
    incomplete = any(fill['status'] != 'complete' for fill in metrics['fills'])
    return dict(metrics=metrics, verdict=floor,
                state=('fail' if not passed else
                       'incomplete' if incomplete else 'complete'),
                reasons=['incomplete or timed out fill'] if incomplete else [])


def review(index):
    lines = [f"# Far streaming measurements ({index['run_kind']})", '',
             index['scope'], '',
             'Native qualification, budget approval, merge and release remain pending.', '',
             '| Cell | State | Source SHA-256 | p99 ms | Combined peak bytes | First fill ms |',
             '| --- | --- | --- | --- | --- | --- |']
    for cell in index['cells']:
        metrics = cell.get('metrics')
        available = [] if metrics is None else [p for p in metrics['phases'].values() if p is not None]
        peak = max((p['combined_resident_peak_bytes'] for p in available), default=None)
        first = None if metrics is None else metrics['fills'][0]['elapsed_from_origin_ms']
        verdict = cell.get('verdict')
        p99 = None if verdict is None else verdict['floor']['p99_ms']
        lines.append(f"| {cell['id']} | {cell['state']} | {cell.get('capture_sha256') or 'unavailable'} | {p99 if p99 is not None else 'unavailable'} | {peak if peak is not None else 'unavailable'} | {first if first is not None else 'unavailable'} |")
    lines += ['', 'Scripted edits require committed terrain and a V1–V5 bake. Headless v4 timing cannot qualify the native render floor.', '']
    if index['state'] == 'complete':
        lines += ['## Observed maxima across both phases', '',
                  '| Tier | Resident bytes | Build attempts | Upload attempts | Attempted upload bytes |',
                  '| --- | ---: | ---: | ---: | ---: |']
        for tier, caps in enumerate(observed_maxima(index)):
            label = f'V{tier}' if tier else 'Global'
            lines.append(f"| {label} | {caps['resident_bytes']} | {caps['builds']} | "
                         f"{caps['uploads']} | {caps['upload_bytes']} |")
        lines += ['', 'Run `propose` to prepare limits for owner review. Measure any reserve separately.', '']
    else:
        lines += ['A proposal requires a complete measurement matrix.', '']
    return '\n'.join(lines).encode('utf-8')
