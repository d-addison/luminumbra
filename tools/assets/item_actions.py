"""Use the publisher's action reader and validate the extra item bindings."""

import io
import json
import math
import struct
from copy import copy
from pathlib import Path
from types import SimpleNamespace

import numpy as np

import action_set
from item_geometry import (MAX_EXPANDED_BYTES, MAX_KEYS, MAX_TRANSFORM, Invalid, Pose,
                           clip_windows, decode, displacement, identity, match_triangles, norm,
                           require, rotation, skin_points, track)
from item_limits import relative, sha
from item_profiles import clips, markers, versioned

RIG_SCHEMA = "luminumbra.body_rig.v1"
RIG_VERSION = 1
MANIFEST_SCHEMA = "luminumbra.body_rig.manifest.v2"
MANIFEST_VERSION = 2
ROOT_PATH_SCHEMA = "luminumbra.body_root_path.v1"
RIG_UNIT = 1_000_000
MAX_RIG_FRAMES = 48
MAX_RIG_CHAINS = 16
MAX_RIG_STANCES = 6
MAX_RIG_STRUCTURAL_SHAPES = 8
MAX_RIG_HELD_SHAPES = 4
MAX_RIG_HURT_SHAPES = 32
MAX_RIG_FILTER_PAIRS = 32
MAX_RIG_GAIT_GROUPS = 4
MAX_RIG_ACTION_PATHS = 16
MAX_MASKS = 8
MAX_LODS = 3
MAX_ROOT_PATHS = 16
MAX_ROOT_PATH_TICKS = 900
MAX_ROOT_PATH_MM = 100_000
MAX_ROOT_PATH_YAW = 4 * 360 * 256
PLANS = {
    "biped": {"view", "item_use", "gait.biped"},
    "quadruped": {"view", "gait.quadruped"},
    "fish": {"view", "swim"},
    "bird": {"view", "lift", "gait.biped"},
}
SIDES = ("none", "left", "right")
CHAIN_KINDS = ("limb", "wing", "fin", "tail", "spine")
SOCKET_KINDS = ("grip", "support_hand", "sight", "item_origin", "shield",
                "carry", "seat", "stirrup", "attachment")
SHAPE_KINDS = ("capsule", "sphere", "box")
CAPABILITIES = ("view", "item_use", "gait.biped", "gait.quadruped", "lift", "swim")
SKIN_ROLES = ("player", "npc", "large_creature", "hero_creature", "creature", "mob")
SKIN_BONE_CAPS = (128, 96, 64, 32, 24)
SKIN_INFLUENCES = (4, 4, 2, 1, 1)
MORPH_MAX_VERTICES = 1_000_000
MORPH_MAX_INDICES = 3_000_000
MAX_SKIN_MORPHS = 4
LMS2_VERTEX_DTYPE = np.dtype([
    ("pos", "<3f4"),
    ("norm", "<3f4"),
    ("uv", "<2f4"),
    ("joints", "4u1"),
    ("weights", "4u1"),
])


class Snapshot:
    """Path interface for the publisher's readers, confined to measured bytes."""

    def __init__(self, files, path):
        self.files = files
        self.path = Path(path)

    @property
    def parent(self):
        return Snapshot(self.files, self.path.parent)

    def __truediv__(self, name):
        require(relative(name) and Path(name).name == name, "bad manifest basename")
        return Snapshot(self.files, self.path / name)

    def read_bytes(self):
        return self.files.read(self.path.as_posix())

    def stat(self):
        return SimpleNamespace(st_size=len(self.read_bytes()))

    def open(self, mode):
        require(mode == "rb", "expected read only")
        return io.BytesIO(self.read_bytes())


def _clip_header(data):
    require(len(data) >= 16, "truncated LANM header")
    magic, version, count, duration = struct.unpack_from("<4sIIf", data)
    require(magic == b"LANM" and version in (2, 3) and 0 < count <= 2048 and
            np.isfinite(duration) and duration >= 0,
            "bad LANM header")
    return version, count, float(duration)


def decode_lanim(skeleton, data):
    """Decode and validate an LANM v2/v3 clip matching AnimationRuntime.cpp."""
    version, count, duration = _clip_header(data)
    names = {identity(node): node for node in skeleton.nodes}
    require(len(names) == len(skeleton.nodes), "ambiguous joint identity")
    offset = 16
    result = {}
    raw_tracks = []
    total = morph_count = 0
    max_key = 0.0
    for _ in range(count):
        require(offset+20 <= len(data), "truncated LANM track")
        joint, target, n, size, mode = struct.unpack_from("<5I", data, offset)
        offset += 20
        total += n
        require(mode in (1, 2, 3) and 0 < n <= MAX_KEYS and total <= 500000 and
                (mode != 3 or n >= 2), "LANM key or mode limit")
        if target == 3:
            morph_count += 1
            require(version == 3 and mode != 3, "bad weights track")
            require(joint in skeleton.morphs, "LANM weights missing from published morph binding")
            node, width = skeleton.morphs[joint]
            require(size == width, "wrong morph component count")
            key = node, "weights"
        else:
            require(target in (0, 1, 2) and size == (4 if target == 1 else 3),
                    "unsupported LANM track")
            require(joint in names, "LANM track missing from published skeleton")
            key = names[joint], ("translation", "rotation", "scale")[target]
        require(key not in result, "duplicate LANM track")
        length = n*size*(3 if mode == 3 else 1)
        require(offset + 4*(length+n) <= len(data), "truncated LANM")
        times = np.frombuffer(data, "<f4", n, offset).astype(float)
        offset += 4*n
        values = np.frombuffer(data, "<f4", length, offset).astype(float).reshape(-1, size)
        offset += 4*length
        require(np.isfinite(times).all() and np.isfinite(values).all() and
                times[-1] <= duration, "invalid LANM keys")
        if target == 3:
            require(values.min() >= 0 and values.max() <= 1, "invalid morph weights")
        max_key = max(max_key, float(times[-1]))
        result[key] = track(times, values, ("", "STEP", "LINEAR", "CUBICSPLINE")[mode],
                            target == 1)
        raw_tracks.append(SimpleNamespace(
            joint_hash=joint, target=target, mode=mode, times=times, values=values,
        ))
    require(morph_count == int(version == 3), "wrong weights track count")
    require(offset == len(data), "trailing LANM bytes")
    require(abs(duration - max_key) <= 1e-6 * max(1.0, duration),
            "LANM header duration disagrees with track keys")
    return SimpleNamespace(
        version=version, track_count=count, duration=duration, max_key=max_key,
        tracks=result, raw_tracks=raw_tracks,
    )


def decoded_tracks(skeleton, data):
    return decode_lanim(skeleton, data).tracks


def body_palette(check, scene, bound):
    # Source-only socket and probe motion must also agree with the runtime pose.
    # Only the LMS2 joint list can authorize a packed transform track.
    palette = set()
    roots = scene.body_joints(check.c["body_meshes"], effective=False) | set(bound)
    roots.update(p["node"] for p in check.c["probes"].values())
    for a in check.c["actions"].values():
        roots.update((a["grip"], a["contact"]))
    if "storage_frame" in check.c["carry"]:
        roots.add(check.c["carry"]["storage_frame"])
    for node in roots:
        while node is not None and node not in palette:
            palette.add(node)
            node = scene.parents[node]
    return palette


def _compare_components(check, scene, pose, packed, mesh, palette, *, collect_combined=False):
    combined = {} if collect_combined else None
    changed = mesh.defaults_changed
    times = pose.frames / pose.rate
    for key in sorted(packed.keys() | pose.tracks.keys()):
        node, path = key
        if key not in packed and node not in palette and not (
                path == "weights" and node == mesh.morph_node):
            if collect_combined:
                combined[key] = pose.tracks[key]
            continue
        default = scene.trs[node][path]
        other = packed.get(key)
        t = times
        if other is not None:
            if collect_combined:
                combined[key] = other
            keys = other[0]
            extra = keys[(keys >= t[0]) & (keys <= t[-1])]
            if len(extra):
                merged = np.union1d(t, extra)
                if len(merged) != len(t):
                    t = np.union1d(merged, (merged[1:] + merged[:-1]) / 2)
        original = pose.tracks.get(key)
        a = original[1](t) if original else default
        b = other[1](t) if other else mesh.runtime.trs[node][path]
        diff = np.abs(a-b).max(axis=-1)
        if path == "rotation":
            diff = np.minimum(diff, np.abs(a+b).max(axis=-1))
        error = float(np.max(diff))
        changed |= error > 0 or (other is not None and
                                 (not original or not np.array_equal(other[0], original[0])))
        if error > .0002:
            check.fail("component error <= 0.0002", float(np.max(diff)), field=f"{node}.{path}",
                       part=node, cause="packed "+path, scope=check.c["inputs"]["manifest"])
    return combined, changed


def compare_tracks(check, scene, pose, packed, mesh, palette):
    """Rebuild the runtime pose with source item, helper and prop tracks intact."""
    combined, changed = _compare_components(check, scene, pose, packed, mesh, palette,
                                            collect_combined=True)
    if changed:
        return Pose(mesh.runtime, check.clip, pose.rate, pose.frames[0], pose.frames[-1],
                    tracks=combined)
    return None


def _canonical_bytes(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"),
                      ensure_ascii=False, allow_nan=False).encode("utf-8")


def _hex_digest(value):
    return (isinstance(value, str) and len(value) == 64 and
            all(c in "0123456789abcdef" for c in value))


def _rig_token(value):
    return (isinstance(value, str) and 0 < len(value) <= 32 and
            "a" <= value[0] <= "z" and
            all(("a" <= c <= "z") or ("0" <= c <= "9") or c in "_." for c in value))


def _safe_file_name(name):
    return (isinstance(name, str) and 0 < len(name) <= 128 and name[0] != "." and
            all(c.isascii() and (c.isalnum() or c in "_-. ") for c in name))


def _int_in(value, lo, hi):
    return type(value) is int and lo <= value <= hi


def _qvec3(value):
    require(isinstance(value, list) and len(value) == 3 and
            all(_int_in(v, -(1 << 31), (1 << 31) - 1) for v in value),
            "invalid quantized vector")
    return value


def _qframe(value):
    require(isinstance(value, list) and len(value) == 7 and
            all(_int_in(v, -(1 << 31), (1 << 31) - 1) for v in value),
            "invalid quantized frame")
    qx, qy, qz, qw = value[3:]
    qnorm = math.sqrt((qx*qx + qy*qy + qz*qz + qw*qw)) / RIG_UNIT
    require(abs(qnorm - 1.0) <= 1e-5 and qw >= 0, "non-unit quantized frame")
    return value


def _qshape(shape, role_count, hurt):
    require(isinstance(shape, dict) and
            set(shape) == {"dims", "kind", "local", "region", "role", "sensor"},
            "invalid companion shape")
    kind = shape["kind"]
    require(kind in SHAPE_KINDS and _int_in(shape["role"], 0, role_count - 1) and
            type(shape["sensor"]) is bool, "invalid companion shape field")
    _qframe(shape["local"])
    dx, dy, dz = _qvec3(shape["dims"])
    if kind == "capsule":
        require(dx > 0 and dy > 0 and dz == 0, "invalid capsule dimensions")
    elif kind == "sphere":
        require(dx > 0 and dy == 0 and dz == 0, "invalid sphere dimensions")
    else:
        require(dx > 0 and dy > 0 and dz > 0, "invalid box dimensions")
    region = shape["region"]
    require(_int_in(region, 1 if hurt else 0, 65535 if hurt else 0), "invalid shape region")


def _strictly_ascending(values, limit):
    return (isinstance(values, list) and
            all(_int_in(v, 0, limit - 1) for v in values) and
            all(values[i] < values[i + 1] for i in range(len(values) - 1)))


def _quat_mul(a, b):
    ax, ay, az, aw = a
    bx, by, bz, bw = b
    return np.array([
        aw*bx + ax*bw + ay*bz - az*by,
        aw*by - ax*bz + ay*bw + az*bx,
        aw*bz + ax*by - ay*bx + az*bw,
        aw*bw - ax*bx - ay*by - az*bz,
    ], dtype=float)


def _compose_frame(a, b):
    ap, aq = a
    bp, bq = b
    q = _quat_mul(aq, bq)
    q /= norm(q)
    return ap + rotation(aq) @ bp, q


def _invert_frame(frame):
    p, q = frame
    conj = np.array([-q[0], -q[1], -q[2], q[3]], dtype=float)
    return rotation(conj) @ (-p), conj


def _from_qframe(qf):
    p = np.array(qf[:3], dtype=float) / RIG_UNIT
    q = np.array(qf[3:], dtype=float) / RIG_UNIT
    return p, q / norm(q)


def _quantize_length(value):
    require(abs(value) <= 2000, "rig length outside quantization range")
    magnitude = math.floor(abs(float(value)) * RIG_UNIT + .5)
    return -magnitude if value < 0 else magnitude


def _quantize_frame(frame):
    p, q = frame
    q = q / norm(q)
    if (q[3] < 0 or (q[3] == 0 and (q[0] < 0 or (q[0] == 0 and (q[1] < 0 or (q[1] == 0 and q[2] < 0)))))):
        q = -q

    return [_quantize_length(v) for v in (*p, *q)]


def _decompose_rigid_mat(m):
    c0, c1, c2 = m[:3, 0], m[:3, 1], m[:3, 2]
    l0, l1, l2 = float(norm(c0)), float(norm(c1)), float(norm(c2))
    det = float(np.dot(c0, np.cross(c1, c2)))
    require(math.isfinite(det) and l0 > 1e-9 and l1 > 1e-9 and l2 > 1e-9 and det > 1e-9,
            "singular or mirrored skeleton rest transform")
    require(abs(l0 - 1) <= 1e-4 and abs(l1 - 1) <= 1e-4 and abs(l2 - 1) <= 1e-4 and
            abs(float(np.dot(c0, c1))) <= 1e-4 and abs(float(np.dot(c0, c2))) <= 1e-4 and
            abs(float(np.dot(c1, c2))) <= 1e-4,
            "scaled or sheared skeleton rest transform")
    r = m[:3, :3]
    trace = float(r[0, 0] + r[1, 1] + r[2, 2])
    if trace > 0:
        s = math.sqrt(trace + 1.0) * 2.0
        q = np.array([(r[2, 1] - r[1, 2]) / s, (r[0, 2] - r[2, 0]) / s,
                      (r[1, 0] - r[0, 1]) / s, 0.25 * s], dtype=float)
    elif r[0, 0] > r[1, 1] and r[0, 0] > r[2, 2]:
        s = math.sqrt(1.0 + r[0, 0] - r[1, 1] - r[2, 2]) * 2.0
        q = np.array([0.25 * s, (r[0, 1] + r[1, 0]) / s,
                      (r[0, 2] + r[2, 0]) / s, (r[2, 1] - r[1, 2]) / s], dtype=float)
    elif r[1, 1] > r[2, 2]:
        s = math.sqrt(1.0 + r[1, 1] - r[0, 0] - r[2, 2]) * 2.0
        q = np.array([(r[0, 1] + r[1, 0]) / s, 0.25 * s,
                      (r[1, 2] + r[2, 1]) / s, (r[0, 2] - r[2, 0]) / s], dtype=float)
    else:
        s = math.sqrt(1.0 + r[2, 2] - r[0, 0] - r[1, 1]) * 2.0
        q = np.array([(r[0, 2] + r[2, 0]) / s, (r[1, 2] + r[2, 1]) / s,
                      0.25 * s, (r[1, 0] - r[0, 1]) / s], dtype=float)
    return m[:3, 3].copy(), q / norm(q)


def _valid_skin_chain(role, triangles):
    if role >= len(SKIN_ROLES) or not 4 <= len(triangles) <= 5:
        return False
    cap = 50000 if role < 4 else 35000
    target = 8000 if role < 4 else 5600
    percent = (100, 60, 35, 20)
    for level, pct in enumerate(percent):
        if (not triangles[level] or triangles[level] > cap * pct // 100 or
                (level and triangles[level] > triangles[level - 1])):
            return False
    return (triangles[3] > target) == (len(triangles) == 5) and 0 < triangles[-1] <= target


def _valid_skin_geometry(verts, indices, joint_count, influences):
    require(np.isfinite(verts["pos"]).all() and np.isfinite(verts["norm"]).all() and
            np.isfinite(verts["uv"]).all(), "non-finite LMS2 vertex")
    require((verts["joints"] < joint_count).all(), "LMS2 vertex joint out of range")
    weights = verts["weights"]
    require((weights.astype(np.int32).sum(axis=1) == 255).all(),
            "LMS2 vertex weights do not sum to 255")
    require(((weights > 0).sum(axis=1) <= influences).all(),
            "LMS2 vertex influence limit exceeded")
    require(len(indices) > 0 and int(indices.max()) < len(verts), "LMS2 index out of range")


def decode_lmesh(data):
    """Decode and validate an LMS2 v1/v2/v3 skinned mesh matching SkinnedMeshFormat.h."""
    require(len(data) >= 36, "truncated published mesh")
    magic, version, v_count, i_count, j_count, bx, by, bz, br = struct.unpack_from(
        "<4sIIII4f", data, 0)
    require(magic == b"LMS2" and version in (1, 2, 3), "unsupported published mesh format")
    require(0 < j_count <= 256 and 0 < v_count <= 1_500_000 and
            0 < i_count <= MORPH_MAX_INDICES and i_count % 3 == 0 and
            all(math.isfinite(v) for v in (bx, by, bz, br)) and br >= 0,
            "invalid LMS2 header")
    if version == 2:
        require(j_count <= SKIN_BONE_CAPS[0] and i_count <= 150000 and v_count <= i_count,
                "invalid LMS2 LOD base limits")
    if version == 3:
        require(v_count <= MORPH_MAX_VERTICES and i_count <= MORPH_MAX_INDICES,
                "invalid LMS2 morph limits")
    offset = 36
    base_bytes = 40 * v_count + 4 * i_count + 112 * j_count
    require(offset + base_bytes <= len(data), "truncated LMS2 payload")
    if version == 1:
        require(offset + base_bytes == len(data), "trailing LMS2 bytes")
    verts = np.frombuffer(data, LMS2_VERTEX_DTYPE, v_count, offset)
    offset += 40 * v_count
    indices = np.frombuffer(data, "<u4", i_count, offset)
    offset += 4 * i_count
    _valid_skin_geometry(verts, indices, j_count, 4)
    joints_bytes = data[offset:offset + 112 * j_count]
    offset += 112 * j_count
    joints = []
    seen_hashes = set()
    for j in range(j_count):
        rec = struct.unpack_from("<Ii16f3f4f3f", joints_bytes, 112 * j)
        name_hash, parent = rec[0], rec[1]
        require((parent == -1 if j == 0 else 0 <= parent < j) and name_hash not in seen_hashes,
                "invalid LMS2 joint hierarchy or duplicate hash")
        seen_hashes.add(name_hash)
        inv_raw = rec[2:18]
        require(all(math.isfinite(x) for x in inv_raw) and
                inv_raw[3] == 0 and inv_raw[7] == 0 and inv_raw[11] == 0 and inv_raw[15] == 1,
                "invalid LMS2 inverse bind")
        inv_bind = np.array(inv_raw, dtype=float).reshape(4, 4).T
        scale = float(norm(inv_bind[:3, 0]) * norm(inv_bind[:3, 1]) * norm(inv_bind[:3, 2]))
        det = float(np.linalg.det(inv_bind[:3, :3]))
        require(math.isfinite(det) and abs(det) > 1e-12 * scale, "singular LMS2 inverse bind")
        t = np.array(rec[18:21], dtype=float)
        q = np.array(rec[21:25], dtype=float)
        s = np.array(rec[25:28], dtype=float)
        q_norm_sq = float(np.dot(q, q))
        require(np.isfinite(t).all() and np.isfinite(s).all() and
                np.isfinite(q).all() and abs(q_norm_sq - 1.0) <= 1e-4,
                "invalid LMS2 joint pose")
        joints.append(SimpleNamespace(
            name_hash=name_hash, parent=parent, inv_bind=inv_bind,
            t=t, q=q, s=s,
        ))
    lods = []
    if version in (2, 3):
        require(offset + 8 <= len(data), "truncated LMS2 LOD header")
        role, levels = struct.unpack_from("<II", data, offset)
        offset += 8
        if not (version == 3 and role == 0xFFFFFFFF and levels == 1):
            require(role < len(SKIN_ROLES) and 4 <= levels <= 5 and
                    j_count <= SKIN_BONE_CAPS[0] and i_count <= 150000 and v_count <= i_count,
                    "invalid LMS2 LOD chain")
            tri_counts = [i_count // 3]
            retained = [True] * j_count
            for level in range(1, levels):
                require(offset + 12 <= len(data), "truncated LMS2 LOD level")
                bones, lv_count, li_count = struct.unpack_from("<III", data, offset)
                offset += 12
                require(0 < bones <= SKIN_BONE_CAPS[level] and 0 < lv_count <= li_count <= i_count
                        and li_count % 3 == 0, "invalid LMS2 LOD counts")
                need = 4 * bones + 40 * lv_count + 4 * li_count
                require(offset + need <= len(data), "truncated LMS2 LOD geometry")
                slots = struct.unpack_from(f"<{bones}I", data, offset)
                offset += 4 * bones
                lverts = np.frombuffer(data, LMS2_VERTEX_DTYPE, lv_count, offset)
                offset += 40 * lv_count
                lindices = np.frombuffer(data, "<u4", li_count, offset)
                offset += 4 * li_count
                _valid_skin_geometry(lverts, lindices, bones, SKIN_INFLUENCES[level])
                next_retained = [False] * j_count
                for idx, j in enumerate(slots):
                    require(j < j_count and retained[j] and (idx == 0 or j > slots[idx - 1]),
                            "invalid LMS2 LOD slot order")
                    parent = joints[j].parent
                    require(parent < 0 or next_retained[parent], "unclosed LMS2 LOD palette")
                    next_retained[j] = True
                retained = next_retained
                tri_counts.append(li_count // 3)
                lods.append(SimpleNamespace(slots=slots, verts=lverts, indices=lindices,
                                            deltas=np.empty((0, lv_count, 6), dtype="<f4")))
            require(_valid_skin_chain(role, tri_counts), "invalid LMS2 triangle progression")
    morph_signature = None
    morph_targets = []
    deltas = np.empty((0, v_count, 6), dtype="<f4")
    if version == 3:
        require(offset + 4 <= len(data), "truncated LMS2 morph header")
        target_count, = struct.unpack_from("<I", data, offset)
        offset += 4
        require(1 <= target_count <= MAX_SKIN_MORPHS, "invalid LMS2 morph target count")
        total_verts = v_count + sum(len(lod.verts) for lod in lods)
        expected_tail = target_count * (68 + total_verts * 24)
        require(len(data) - offset == expected_tail, "truncated or trailing LMS2 morph data")
        raw_names = []
        seen_names = set()
        for _ in range(target_count):
            raw_name, weight = struct.unpack_from("<64sf", data, offset)
            offset += 68
            nul = raw_name.find(b"\0")
            require(nul > 0 and raw_name[nul:] == b"\0" * (64 - nul), "invalid LMS2 morph name")
            text = raw_name[:nul].decode("ascii")
            require(text == text.strip() and all(32 <= ord(c) <= 126 for c in text) and
                    text not in seen_names and math.isfinite(weight) and 0.0 <= weight <= 1.0,
                    "invalid LMS2 morph target")
            seen_names.add(text)
            raw_names.append(raw_name)
            morph_targets.append((text, weight))
        morph_signature = identity(b"".join(raw_names).decode("ascii"))
        # The publisher writes levels first, then target-major streams within each level.
        def read_deltas(count):
            nonlocal offset
            values = np.frombuffer(data, "<f4", target_count * count * 6, offset)
            require(np.isfinite(values).all(), "non-finite LMS2 morph delta")
            offset += values.nbytes
            return values.reshape(target_count, count, 6)

        deltas = read_deltas(v_count)
        for lod in lods:
            lod.deltas = read_deltas(len(lod.verts))
    require(offset == len(data), "trailing LMS2 bytes")
    return SimpleNamespace(
        version=version, verts=verts, indices=indices, joints=joints, deltas=deltas,
        joints_bytes=joints_bytes, lods=lods,
        bounding_sphere=(np.array([bx, by, bz], dtype=float), float(br)),
        morph_signature=morph_signature, morph_targets=morph_targets,
    )


def _mesh_world_matrices(joints):
    world = []
    for joint in joints:
        local = np.eye(4, dtype=float)
        local[:3, :3] = rotation(joint.q) * joint.s
        local[:3, 3] = joint.t
        mat = local if joint.parent < 0 else world[joint.parent] @ local
        require(np.max(abs(local)) <= MAX_TRANSFORM and np.max(abs(mat)) <= MAX_TRANSFORM,
                "transform outside physical precision range")
        world.append(mat)
    return world


def _is_ancestor_joint(joints, ancestor, joint):
    at = joints[joint].parent
    while at >= 0:
        if at == ancestor:
            return True
        at = joints[at].parent
    return False


def _compute_remap(joints, bindings, retain):
    retained = [False] * len(joints)
    retain_set = set(retain)
    root_joint = 0
    for b in bindings:
        if b["role"] == 0:
            root_joint = b["joint"]
        if b["role"] in retain_set:
            retained[b["joint"]] = True
    remap = []
    for i in range(len(joints)):
        at = i
        while at >= 0 and not retained[at]:
            at = joints[at].parent
        remap.append(at if at >= 0 else root_joint)
    return remap


def _surface(points, joints, weights, deltas, *, merge=False):
    """Keep deformation inputs attached to oriented triangle corners through matching."""
    slots = joints.reshape(-1, 4).astype(np.intp)
    weights = weights.reshape(-1, 4).astype(np.int32)
    if merge:
        # Reduced palettes collapse multiple source joints onto one retained ancestor.
        for i in range(1, 4):
            for j in range(i):
                same = slots[:, i] == slots[:, j]
                weights[same, j] += weights[same, i]
                weights[same, i] = 0
    slots[weights == 0] = 256
    order = slots.argsort(axis=1)
    slots = np.take_along_axis(slots, order, axis=1)
    weights = np.take_along_axis(weights, order, axis=1)
    require(not ((slots[:, 1:] == slots[:, :-1]) & (slots[:, 1:] != 256)).any(),
            "repeated published skin influence")
    slots[weights == 0] = 0
    return np.column_stack((points.reshape(-1, 3), slots, weights,
                            deltas.reshape(len(slots), -1)))


def _actor_surface(scene, name, joint_ids, remap, targets):
    node = scene.nodes[name]
    mesh = scene.doc["meshes"][node["mesh"]]
    points = scene.triangles(name, skinned=True)
    deltas = np.zeros((len(points), 3, len(targets), 6))
    if "weights" in scene.trs[name]:
        require(mesh.get("extras", {}).get("targetNames") == [t for t, _ in targets],
                "published mesh morph targets disagree with actor")
        for owner in (mesh, node):
            if "weights" in owner:
                values = owner["weights"]
                require(isinstance(values, list) and len(values) == len(targets) and
                        all(type(x) in (int, float) and 0 <= x <= 1 for x in values),
                        "invalid actor morph defaults")
        require(np.array_equal(scene.trs[name]["weights"].astype("<f4"),
                               [w for _, w in targets]), "published morph defaults disagree")
        require(all(t and set(t) <= {"POSITION", "NORMAL"} for p in mesh["primitives"]
                    for t in p.get("targets", [])), "unsupported body morph attribute")
        positions = (scene.bends[name][:, None] if name in scene.bends
                     else scene.morph_deltas[name])
        deltas[..., :3] = positions.swapaxes(1, 2)
        deltas[..., 3:] = scene.morph_normals[name].swapaxes(1, 2)
    if name in scene.skin_data:
        names, _, indices, _ = scene.skin_data[name]
        slots = np.array([joint_ids[n] for n in names])[indices]
        weights = scene.skin_bytes[name]
    else:
        # A rigid actor piece is one full-weight joint in the published rest basis.
        world = scene.bind_world[name]
        points = points @ world[:3, :3].T + world[:3, 3]
        if len(targets):
            deltas[..., :3] = deltas[..., :3] @ world[:3, :3].T
            deltas[..., 3:] = deltas[..., 3:] @ np.linalg.inv(world[:3, :3])
        slots = np.full((*points.shape[:2], 4), joint_ids[name])
        weights = np.broadcast_to([255, 0, 0, 0], slots.shape)
    return _surface(points, remap[slots], weights, deltas.astype("<f4"), merge=True)


def _match_level(scene, names, mesh, level, joint_ids):
    slots = getattr(level, "slots", tuple(range(len(mesh.joints))))
    remap = np.empty(len(mesh.joints), dtype=np.intp)
    for i, joint in enumerate(mesh.joints):
        remap[i] = i if i in slots else remap[joint.parent]
    count = len(level.indices)
    width = 11 + 6*len(mesh.morph_targets)
    require(sum(3*len(scene.geometry[n]) for n in names) == count,
            "published mesh geometry disagrees with actor body")
    require(count*width*8*4 <= MAX_EXPANDED_BYTES, "published corner matching byte limit")
    actor = np.concatenate([_actor_surface(scene, n, joint_ids, remap, mesh.morph_targets)
                            for n in names])
    indices = level.indices
    v = level.verts[indices]
    published = _surface(v["pos"], np.asarray(slots)[v["joints"]], v["weights"],
                         level.deltas[:, indices].swapaxes(0, 1))
    # Skin bytes and float32 target deltas are exact. Only base geometry has a tolerance.
    tolerance = np.zeros(width)
    tolerance[:3] = 1e-4

    def match(columns):
        return match_triangles(actor.reshape(-1, 3, width)[..., :columns],
                               published.reshape(-1, 3, width)[..., :columns],
                               tolerance[:columns])

    order = match(width)
    if order is None:
        require(match(3) is not None, "published mesh geometry disagrees with actor body")
        require(width > 11 and match(11) is not None, "published skin influences disagree")
        raise Invalid("published morph deltas disagree")
    return actor, published[order]


def _skin_surface(corners, palette, morph):
    """Morph in model space first, then skin all frames in this batch."""
    points = np.broadcast_to(corners[:, :3], (len(palette), len(corners), 3))
    if morph.shape[1]:
        deltas = corners[:, 11:].reshape(len(corners), -1, 6)
        points = points + np.einsum("ft,vtc->fvc", morph, deltas[..., :3])
    return skin_points(points, palette, corners[:, 3:7].astype(np.intp), corners[:, 7:11]/255)


def _morph_weights(values):
    # AnimationRuntime quantizes both defaults and animated values to UNORM8.
    values = np.asarray(values, dtype="<f4").astype(float)
    require(((values >= 0) & (values <= 1)).all(), "invalid body morph weights")
    return np.floor(values*255 + .5)/255


def _check_clip_parity(check, mesh, scene, clip, clip_obj, palette):
    """Compare components and deformed surfaces across the full clip on bounded intervals."""
    packed = clip_obj.tracks
    original = scene.tracks(clip)
    require(not any((n, "weights") in original for n in mesh.lower_morphs),
            "independent body LOD morph track")
    source_max_key = max(float(t[-1]) for t, _ in original.values())
    if abs(clip_obj.duration - source_max_key) > 1e-5 * max(1.0, source_max_key):
        check.fail("duration matches reviewed animation", clip_obj.duration,
                   field=clip+".duration", part=clip, cause="packed duration",
                   scope=check.c["inputs"]["manifest"])
    extra_packed = list(k for k, _ in packed.values())
    extra_orig = list(k for k, _ in original.values())
    keys = np.unique(np.concatenate([*extra_orig, *extra_packed]))
    surface_failed = False
    for lo, hi in clip_windows(keys, 240):
        source = Pose(scene, clip, 240, lo, hi, tracks=original, extra_keys=extra_packed,
                      whole_clip=True)
        runtime = Pose(mesh.runtime, clip, 240, lo, hi, tracks=packed, extra_keys=extra_orig,
                       whole_clip=True)
        require(np.array_equal(source.frames, runtime.frames), "inconsistent clip sampling")
        _compare_components(check, scene, source, packed, mesh, palette)
        if surface_failed:
            continue
        if mesh.morph_node is None:
            a = b = np.empty((len(source.frames), 0))
        else:
            a = _morph_weights(source.get(mesh.morph_node, "weights"))
            b = _morph_weights(runtime.get(mesh.morph_node, "weights"))
        # Limit temporary gathers independent of vertex and sample counts.
        for actor, published, corner_chunks in mesh.surfaces:
            if surface_failed:
                break
            step = max(1, 65536 // max(len(actor), len(mesh.nodes)))
            for start in range(0, len(source.frames), step):
                if surface_failed:
                    break
                frames = slice(start, start+step)
                left = np.stack([source.world(n)[frames] for n in mesh.nodes], axis=1)
                right = np.stack([runtime.world(n)[frames] for n in mesh.nodes], axis=1)
                left = left @ mesh.actor_inverse
                right = right @ mesh.inverse
                same_weights = np.array_equal(a[frames], b[frames])
                d_lin = float(np.sum(np.abs(right[..., :3, :3] - left[..., :3, :3]), axis=-1).max())
                d_tr = float(np.abs(right[..., :3, 3] - left[..., :3, 3]).max())
                for chunk_idx, first in enumerate(range(0, len(actor), 65536)):
                    identical, max_coord = corner_chunks[chunk_idx]
                    if identical and same_weights and d_lin * max_coord + d_tr <= 1e-6:
                        continue
                    corners = slice(first, first+65536)
                    expected = _skin_surface(actor[corners], left, a[frames])
                    actual = _skin_surface(published[corners], right, b[frames])
                    error = float(abs(actual-expected).max())
                    if error > .0002:
                        check.fail("posed body component error <= 0.0002", error,
                                   field=clip+".geometry", cause="published skin motion")
                        surface_failed = True
                        break


def _check_bounds(mesh, level, palette, posed):
    """The publisher bounds every bind vertex and all simultaneous target displacements."""
    v = level.verts
    slots = np.asarray(getattr(level, "slots", tuple(range(len(mesh.joints)))))
    joints = slots[v["joints"]]
    weights = v["weights"].astype(float)/255
    base = skin_points(v["pos"].astype(float), palette, joints, weights)
    for points in (base[level.indices], posed):
        a, b, c = points.reshape(-1, 3, 3).transpose(1, 0, 2)
        require((norm(np.cross(b-a, c-a)) > 1e-13).any(),
                "published mesh has no non-degenerate triangles")
    if level is not mesh:
        a, b, c = v["pos"][level.indices].astype(float).reshape(-1, 3, 3).transpose(1, 0, 2)
        require((norm(np.cross(b-a, c-a)) > 1e-13).any(),
                "published mesh LOD has no non-degenerate triangles")
    low, high = base.copy(), base.copy()
    linear = palette.copy()
    linear[:, :3, 3] = 0
    for delta in level.deltas:
        offset = skin_points(delta[:, :3].astype(float), linear, joints, weights)
        low += np.minimum(offset, 0)
        high += np.maximum(offset, 0)
    center, radius = mesh.bounding_sphere
    farthest = np.maximum(abs(low-center), abs(high-center))
    require(float(norm(farthest).max()) <= radius + 1e-3,
            "LMS2 bounding sphere does not enclose geometry")


def _match_body(check, scene, mesh, joint_nodes, mesh_world):
    body = check.c["body_meshes"]
    joint_ids = {n: i for i, n in enumerate(joint_nodes)}
    levels = [[] for _ in range(1 + len(mesh.lods))]
    actor_inverse = np.tile(np.eye(4), (len(joint_nodes), 1, 1))
    inverse = np.stack([j.inv_bind for j in mesh.joints])
    for name in body:
        node = scene.nodes[name]
        extras = scene.doc["meshes"][node["mesh"]].get("extras", {})
        level = extras.get("body_lod", 0)
        require(_int_in(level, 0, len(mesh.lods)), "actor body LOD missing from publication")
        levels[level].append(name)
        if name in scene.skin_data:
            names, bind, _, _ = scene.skin_data[name]
            slots = [joint_ids[n] for n in names]
            require(len(set(names)) == len(names) and np.array_equal(bind, inverse[slots]),
                    "published inverse bind disagrees with actor")
            actor_inverse[slots] = bind
        else:
            slot = joint_ids[name]
            world = scene.bind_world[name]
            require(np.allclose(world @ inverse[slot], np.eye(4), atol=1e-6, rtol=0),
                    "published inverse bind disagrees with actor")
            actor_inverse[slot] = np.linalg.inv(world)
    require(all(levels), "missing actor geometry for published body LOD")
    mesh.morph_node = None
    mesh.morphs = {}
    mesh.lower_morphs = set()
    mesh.surfaces = []
    mesh.actor_inverse = actor_inverse
    mesh.inverse = inverse
    mesh.nodes = joint_nodes
    defaults = np.asarray([w for _, w in mesh.morph_targets])
    rest = np.stack([scene.bind_world[n] for n in joint_nodes])
    actor_palette = (rest @ actor_inverse)[None]
    palette = (np.stack(mesh_world) @ inverse)[None]
    for index, (names, level) in enumerate(zip(levels, [mesh, *mesh.lods])):
        morphs = [n for n in names if "weights" in scene.trs[n]]
        require(len(morphs) == int(bool(mesh.morph_targets)),
                "published mesh morph targets disagree with actor")
        source, published = _match_level(scene, names, mesh, level, joint_ids)
        if index:
            mesh.lower_morphs.update(morphs)
        elif morphs:
            mesh.morph_node = morphs[0]
            mesh_obj = scene.doc["meshes"][scene.nodes[mesh.morph_node]["mesh"]]
            target_names = mesh_obj.get("extras", {}).get("targetNames")
            require(isinstance(target_names, list) and len(target_names) == len(defaults) and
                    len(set(target_names)) == len(target_names) and
                    all(isinstance(t, str) and t.isascii() and t.isprintable() and
                        t == t.strip() and 0 < len(t) < 64 for t in target_names),
                    "invalid morph names")
            actor_sig = identity("".join(t.ljust(64, "\0") for t in target_names))
            require(actor_sig == mesh.morph_signature,
                    "published mesh morph targets disagree with actor")
            mesh.morphs[mesh.morph_signature] = mesh.morph_node, len(defaults)
        corner_chunks = []
        for first in range(0, len(source), 65536):
            s_chunk = source[first:first+65536]
            p_chunk = published[first:first+65536]
            identical = np.array_equal(s_chunk, p_chunk)
            max_coord = float(np.abs(s_chunk[:, :3]).max())
            if s_chunk.shape[1] > 11:
                deltas = s_chunk[:, 11:].reshape(len(s_chunk), -1, 6)
                max_coord += float(np.abs(deltas[..., :3]).sum(axis=1).max())
            corner_chunks.append((identical, max_coord))
        mesh.surfaces.append((source, published, corner_chunks))
        weights = _morph_weights(defaults[None])
        posed = _skin_surface(published, palette, weights)
        expected = _skin_surface(source, actor_palette, weights)
        require(np.allclose(posed, expected, rtol=0, atol=1e-4),
                "published mesh geometry disagrees with actor body")
        _check_bounds(mesh, level, palette[0], posed)
    # Use published defaults for untracked components without changing the review scene.
    runtime = copy(scene)
    runtime.trs = scene.trs.copy()
    for node, joint in zip(joint_nodes, mesh.joints):
        runtime.trs[node] = dict(scene.trs[node], translation=joint.t, rotation=joint.q,
                                 scale=joint.s)
    if mesh.morph_node is not None:
        runtime.trs[mesh.morph_node] = dict(runtime.trs[mesh.morph_node], weights=defaults)
    mesh.runtime = runtime
    mesh.defaults_changed = any(
        not np.array_equal(scene.trs[n][k].astype("<f4"), runtime.trs[n][k].astype("<f4"))
        for n in joint_nodes for k in ("translation", "rotation", "scale"))


def _verify_published_mesh(check, lmesh, doc, scene):
    """Validate LMS2 mesh against companion pins/bindings and actor skeleton/geometry."""
    pins = doc["pins"]
    joints = lmesh.joints
    require(len(joints) == pins["joint_count"], "published mesh joint count mismatch")
    require(sha(lmesh.joints_bytes) == pins["projection_sha256"],
            "published mesh projection digest mismatch")
    names_by_hash = {identity(node): node for node in scene.nodes}
    require(len(names_by_hash) == len(scene.nodes), "ambiguous actor joint identity")
    joint_nodes = []
    joint_paths = []
    for i, joint in enumerate(joints):
        require(joint.name_hash in names_by_hash, "published mesh joint missing from actor")
        node = names_by_hash[joint.name_hash]
        require(not scene.ancestor(node, check.item) and "/" not in node,
                "published mesh joint mounted on item or invalid name")
        if joint.parent >= 0:
            require(scene.parents[node] == joint_nodes[joint.parent],
                    "published mesh joint hierarchy disagrees with actor")
            joint_paths.append(joint_paths[joint.parent] + "/" + node)
        else:
            require(scene.parents[node] is None, "published skeleton omits actor ancestor")
            joint_paths.append(node)
        joint_nodes.append(node)
        trs = scene.trs[node]
        q_expected = trs["rotation"]
        q_actual = joint.q
        if float(q_expected @ q_actual) < 0:
            q_actual = -q_actual
        require(np.allclose(joint.t, trs["translation"], atol=1e-4, rtol=0) and
                np.allclose(q_actual, q_expected, atol=1e-4, rtol=0) and
                np.allclose(joint.s, trs["scale"], atol=1e-4, rtol=0),
                "published mesh joint pose disagrees with actor")
    names_text = "".join(f"{i}\t{joints[i].parent}\t{joint_paths[i]}\n"
                         for i in range(len(joints)))
    require(sha(names_text.encode("utf-8")) == pins["names_sha256"],
            "published mesh names digest mismatch")
    roles = doc["authority"]["roles"]
    bindings = doc["visual"]["bindings"]
    joint_of = {}
    for b in bindings:
        j = b["joint"]
        require(joints[j].name_hash == b["hash"] and b["path"] == joint_paths[j],
                "companion binding disagrees with published mesh")
        for lod in lmesh.lods:
            require(j in lod.slots, "published mesh LOD lost a bound role joint")
        joint_of[b["role"]] = j
        if b["role"] != 0:
            parent_joint = joint_of[roles[b["role"]]["parent"]]
            require(_is_ancestor_joint(joints, parent_joint, j),
                    "bound role is not below its parent role in published mesh")
    mesh_world = _mesh_world_matrices(joints)
    role_frames = {}
    for b in bindings:
        r_idx = b["role"]
        role_frames[r_idx] = _decompose_rigid_mat(mesh_world[b["joint"]])
        local = (role_frames[r_idx] if r_idx == 0 else
                 _compose_frame(_invert_frame(role_frames[roles[r_idx]["parent"]]),
                                role_frames[r_idx]))
        actual_q = _quantize_frame(local)
        expected_q = roles[r_idx]["local"]
        require(all(abs(a - e) <= 2 for a, e in zip(actual_q, expected_q)),
                "companion role rest frame disagrees with published mesh")
    for lod in doc["visual"]["lods"]:
        require(_compute_remap(joints, bindings, lod["retain"]) == lod["remap"],
                "companion LOD remap disagrees with published mesh")
    joint_set = set(joint_nodes)
    required_joints = scene.body_joints(check.c["body_meshes"], effective=False)
    for body_name in check.c["body_meshes"]:
        if "skin" not in scene.nodes[body_name]:
            required_joints.add(body_name)
    require(required_joints <= joint_set, "published mesh missing actor body joints")
    _match_body(check, scene, lmesh, joint_nodes, mesh_world)
    indexed = lmesh.verts[lmesh.indices]
    active_slots = set(np.unique(indexed["joints"][indexed["weights"] > 0]).tolist())
    active_nodes = {joint_nodes[s] for s in active_slots}
    for p in check.c["probes"].values():
        node = p["node"]
        if not (node in check.c["body_meshes"] and "skin" not in scene.nodes[node]):
            require(node in active_nodes, "published mesh probe lost all skin influence")
    return joint_nodes


def _round_div(a, b):
    return (a + b // 2) // b if a >= 0 else -((-a + b // 2) // b)


def _root_path_steps(action_path, loop, knots):
    require(_int_in(action_path, 1, 65535) and type(loop) is bool and
            isinstance(knots, list) and 2 <= len(knots) <= MAX_ROOT_PATH_TICKS + 1,
            "invalid root path definition")
    parsed = []
    for k in knots:
        require(isinstance(k, list) and len(k) == 5 and
                _int_in(k[0], 0, MAX_ROOT_PATH_TICKS) and
                all(_int_in(v, -MAX_ROOT_PATH_MM, MAX_ROOT_PATH_MM) for v in k[1:4]) and
                _int_in(k[4], -MAX_ROOT_PATH_YAW, MAX_ROOT_PATH_YAW),
                "invalid root path knot")
        parsed.append(tuple(k))
    require(parsed[0] == (0, 0, 0, 0, 0), "root knots must start at tick 0 origin")
    for i in range(1, len(parsed)):
        require(parsed[i][0] > parsed[i - 1][0], "root knot ticks must strictly increase")
    ticks = parsed[-1][0]
    require(0 < ticks <= MAX_ROOT_PATH_TICKS, "invalid root path duration")
    require(not loop or parsed[-1][4] == 0, "looping root path must end at start heading")
    steps = []
    prev = (0, 0, 0, 0)
    seg = 1
    for tick in range(1, ticks + 1):
        while parsed[seg][0] < tick:
            seg += 1
        a, b = parsed[seg - 1], parsed[seg]
        span, done = b[0] - a[0], tick - a[0]
        at = tuple(a[c + 1] + _round_div((b[c + 1] - a[c + 1]) * done, span) for c in range(4))
        steps.append([at[c] - prev[c] for c in range(4)])
        prev = at
    return steps


def _llround(x):
    return int(math.floor(x + 0.5)) if x >= 0 else -int(math.floor(-x + 0.5))


def _wrap_angle(a):
    two_pi = 2.0 * math.pi
    a = math.fmod(a, two_pi)
    if a > math.pi:
        a -= two_pi
    if a <= -math.pi:
        a += two_pi
    return a


def _norm_quat(q):
    n = math.sqrt(q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3])
    if not (n > 1e-12):
        return (0.0, 0.0, 0.0, 1.0)
    return (q[0]/n, q[1]/n, q[2]/n, q[3]/n)


def _slerp_root(a, b, u):
    d = a[0]*b[0] + a[1]*b[1] + a[2]*b[2] + a[3]*b[3]
    if d < 0.0:
        b = (-b[0], -b[1], -b[2], -b[3])
        d = -d
    if d > 0.9995:
        return _norm_quat((
            a[0] + (b[0] - a[0])*u,
            a[1] + (b[1] - a[1])*u,
            a[2] + (b[2] - a[2])*u,
            a[3] + (b[3] - a[3])*u,
        ))
    theta = math.acos(min(d, 1.0))
    s = math.sin(theta)
    wa = math.sin((1.0 - u) * theta) / s
    wb = math.sin(u * theta) / s
    return (wa*a[0] + wb*b[0], wa*a[1] + wb*b[1], wa*a[2] + wb*b[2], wa*a[3] + wb*b[3])


def _sample_root_track(raw_track, t):
    times = raw_track.times
    values = raw_track.values
    if t <= float(times[0]):
        return values[0]
    if t >= float(times[-1]):
        return values[-1]
    i = int(np.searchsorted(times, t, side="right")) - 1
    a = values[i]
    if raw_track.mode == 1:  # STEP
        return a
    b = values[i + 1]
    u = (t - float(times[i])) / (float(times[i + 1]) - float(times[i]))
    if len(a) == 3:
        return np.array([a[c] + (b[c] - a[c]) * u for c in range(3)], dtype=float)
    q = _slerp_root(tuple(float(x) for x in a), tuple(float(x) for x in b), u)
    return np.array(q, dtype=float)


def _check_residual_root_motion(clip_obj, joints, root_joint, loop):
    """Enforce BodyRootPath::ExtractRootPath stripping invariants on a bound clip."""
    require(0 <= root_joint < len(joints), "invalid root joint")
    ancestors = []
    at = joints[root_joint].parent
    while at >= 0:
        require(at < len(joints) and len(ancestors) <= len(joints), "malformed root ancestry")
        ancestors.append(at)
        at = joints[at].parent
    ancestor_hashes = {joints[a].name_hash for a in ancestors}
    linear = np.eye(3, dtype=float)
    parent_q = np.array([0.0, 0.0, 0.0, 1.0], dtype=float)
    for a in reversed(ancestors):
        j = joints[a]
        q = np.array(_norm_quat(tuple(float(x) for x in j.q)), dtype=float)
        local = rotation(q) * j.s
        linear = linear @ local
        parent_q = np.array(_norm_quat(tuple(_quat_mul(parent_q, q))), dtype=float)
    scaled = clip_obj.duration * 30.0
    ticks = _llround(scaled)
    require(math.isfinite(scaled) and 1 <= ticks <= MAX_ROOT_PATH_TICKS and
            abs(scaled - ticks) <= 1e-3,
            "root-led clip duration must be 1..900 whole 30 Hz ticks")
    trans_track = None
    rot_track = None
    root_hash = joints[root_joint].name_hash
    for tr in clip_obj.raw_tracks:
        if tr.target == 3:
            continue
        require(tr.joint_hash not in ancestor_hashes,
                "root-led clip animates an ancestor of the root joint")
        if tr.joint_hash != root_hash or tr.target == 2:
            continue
        require(tr.mode in (1, 2),
                "root-led clip root translation and rotation must use LINEAR or STEP")
        if tr.target == 0:
            trans_track = tr
        else:
            rot_track = tr
    t0 = _sample_root_track(trans_track, 0.0) if trans_track is not None else np.zeros(3)
    if rot_track is not None:
        r0 = np.array(_norm_quat(tuple(float(x) for x in _sample_root_track(rot_track, 0.0))))
        q0 = _quat_mul(parent_q, r0)
    else:
        q0 = parent_q
    q0_conj = np.array([-q0[0], -q0[1], -q0[2], q0[3]], dtype=float)
    prev = (0, 0, 0, 0)
    prev_angle = 0.0
    yaw = 0.0
    for k in range(1, ticks + 1):
        t = k / 30.0
        at_xyz = [0, 0, 0]
        at_yaw = 0
        if trans_track is not None:
            v = _sample_root_track(trans_track, t)
            m = linear @ (v - t0)
            at_xyz = [_llround(float(m[c]) * 1000.0) for c in range(3)]
        if rot_track is not None:
            rk = np.array(_norm_quat(tuple(float(x) for x in _sample_root_track(rot_track, t))))
            delta = _quat_mul(_quat_mul(parent_q, rk), q0_conj)
            angle = _wrap_angle(2.0 * math.atan2(float(delta[1]), float(delta[3])))
            yaw += _wrap_angle(angle - prev_angle)
            prev_angle = angle
            at_yaw = _llround(yaw * 180.0 / math.pi * 256.0)
        require(all(abs(v) <= MAX_ROOT_PATH_MM for v in at_xyz) and
                abs(at_yaw) <= MAX_ROOT_PATH_YAW,
                "root-led clip exceeds root motion range")
        step = (at_xyz[0] - prev[0], at_xyz[1] - prev[1],
                at_xyz[2] - prev[2], at_yaw - prev[3])
        require(step == (0, 0, 0, 0), "root-led clip retains residual root motion")
        prev = (at_xyz[0], at_xyz[1], at_xyz[2], at_yaw)
    if loop:
        require(prev[3] == 0, "looping root-led clip has residual yaw")


def _verify_root_paths(directory, stem, entries, doc, clip_hashes, lmesh, decoded_clips):
    require(isinstance(entries, list) and len(entries) <= MAX_ROOT_PATHS,
            "invalid root_paths list")
    action_paths = set(doc["authority"]["action_paths"])
    root_joint = next((b["joint"] for b in doc["visual"]["bindings"] if b["role"] == 0), None)
    seen_actions, seen_clips = set(), set()
    for entry in entries:
        require(isinstance(entry, dict) and
                set(entry) == {"bytes", "definition", "file", "sha256"} and
                _safe_file_name(entry["file"]) and _int_in(entry["bytes"], 1, 256 << 20) and
                _hex_digest(entry["sha256"]), "invalid root path manifest entry")
        defn = entry["definition"]
        require(isinstance(defn, dict) and
                {"action_path", "knots", "loop"} <= set(defn) <= {"action_path", "clip", "knots", "loop"},
                "invalid root path definition fields")
        action_path = defn["action_path"]
        require(action_path in action_paths and action_path not in seen_actions,
                "undeclared or duplicate root path action")
        seen_actions.add(action_path)
        clip = defn.get("clip", "")
        if "clip" in defn:
            require(isinstance(clip, str) and 0 < len(clip) <= 64 and clip[-1] not in ". " and
                    all(c.isascii() and (c.isalnum() or c in "_-. ") for c in clip) and
                    clip not in seen_clips, "invalid or duplicate root path clip")
            seen_clips.add(clip)
        require(entry["file"] == f"{stem}root_path_{action_path}.json",
                "root path file name disagrees with action_path")
        expected_steps = _root_path_steps(action_path, defn["loop"], defn["knots"])
        child = directory / entry["file"]
        action_set.listed(directory, entry)
        digest = ""
        if clip:
            clip_file = stem + clip + ".lanim"
            require(clip_file in clip_hashes, "root path clip missing from manifest")
            digest = clip_hashes[clip_file]
            clip_obj = decoded_clips.get(clip_file)
            if clip_obj is not None:
                require(abs(clip_obj.duration*30 - len(expected_steps)) <= .001,
                        "root path duration disagrees with bound clip")
                require(root_joint is not None, "missing root role binding")
                _check_residual_root_motion(clip_obj, lmesh.joints, root_joint, defn["loop"])
        expected = dict(action_path=action_path, authority_sha256=doc["authority_sha256"],
                        clip=clip, clip_sha256=digest, loop=defn["loop"], schema=ROOT_PATH_SCHEMA,
                        steps=expected_steps, ticks=len(expected_steps))
        require(child.read_bytes() == _canonical_bytes(expected),
                "baked root path disagrees with manifest or companion")


def _check_authority(rig):
    """Reconstruct the fields derived by RigCompanion from quantized rest frames."""
    roles, chains = rig["roles"], rig["chains"]
    world = []
    for role in roles:
        local = _from_qframe(role["local"])
        world.append(_compose_frame(world[role["parent"]], local) if world else local)
        x = world[-1][0][0]
        require(role["side"] == "none" or
                (x >= -.01 if role["side"] == "left" else x <= .01), "wrong role side")

    by_id = {r["id"]: i for i, r in enumerate(roles)}
    eyes = []
    if "eye" in by_id:
        eyes = [by_id["eye"]]
    elif "eye.l" in by_id and "eye.r" in by_id:
        eyes = [by_id["eye.l"], by_id["eye.r"]]
    origin = np.mean([world[i][0] for i in eyes], axis=0) if eyes else np.zeros(3)
    require(eyes == rig["eye_roles"], "derived eye roles disagree")
    require([_quantize_length(v) for v in origin] == rig["view_origin"],
            "derived view origin disagrees")

    protected = {0, *eyes}
    supports, wings = [], []
    for chain in chains:
        indices = chain["roles"]
        protected.update(indices)
        side = roles[indices[0]]["side"]
        if chain["kind"] == "limb":
            require(len(indices) >= 2 and all(
                abs(math.hypot(*v)/RIG_UNIT - 1) <= 1e-5
                for v in (chain["pole"], chain["plane"][:3])), "invalid limb pole or plane")
            if chain["support"]:
                supports.append(side)
        else:
            require(not chain["support"] and not any(chain["pole"] + chain["plane"]),
                    "non-limb support, pole or plane")
            if chain["kind"] == "wing" and len(indices) >= 2:
                wings.append(side)
        length = sum(norm(world[a][0] - world[b][0]) for a, b in zip(indices, indices[1:]))
        reach = _quantize_length(length) + chain["extent"]
        require(chain["reach"] == reach and (reach > 0 or len(indices) == 1),
                "invalid derived chain reach")
    for socket in rig["sockets"]:
        protected.add(socket["role"])
        reach = 0
        if socket["chain"] >= 0:
            chain = chains[socket["chain"]]
            at, _ = _compose_frame(world[socket["role"]], _from_qframe(socket["local"]))
            reach = _quantize_length(norm(at - world[chain["roles"][0]][0]))
            require(reach <= chain["reach"], "socket beyond chain reach")
        require(socket["reach"] == reach, "derived socket reach disagrees")
    for i in range(len(roles)-1, 0, -1):
        if i in protected:
            protected.add(roles[i]["parent"])
    require(sorted(protected) == rig["protected"], "derived protected roles disagree")

    pairs = rig["filter"]
    require(all(a < b for a, b in zip(pairs, pairs[1:])) and
            all(roles[b]["parent"] in (a, roles[a]["parent"]) for a, b in pairs),
            "non-adjacent or unordered self filter")
    require(len({g["id"] for g in rig["gait"]}) == len(rig["gait"]), "duplicate gait")
    for group in rig["gait"]:
        indices = [s[0] for s in group["supports"]]
        require(len(set(indices)) == len(indices) and all(chains[i]["support"] for i in indices),
                "invalid gait supports")

    caps = rig["capabilities"]
    require(set(caps) <= PLANS[rig["plan"]], "capability unavailable to rig plan")
    if "view" in caps:
        require(len(eyes) == 1 or [roles[i]["side"] for i in eyes] == ["left", "right"],
                "view needs an eye frame or sided eye pair")
    if "item_use" in caps:
        require(any(s["kind"] == "grip" for s in rig["sockets"]), "item use needs grip socket")
    for capability, count in (("gait.biped", 1), ("gait.quadruped", 2)):
        if capability in caps:
            require(sorted(supports) == ["left"]*count + ["right"]*count and
                    any(len(g["supports"]) >= 2*count for g in rig["gait"]),
                    "missing gait supports")
    if "lift" in caps:
        require(wings.count("left") == wings.count("right") == 1, "missing functional wings")
    if "swim" in caps:
        require(any(c["kind"] == "spine" and len(c["roles"]) >= 3 for c in chains),
                "missing swim spine")


def rig_roles(doc, raw_bytes=None):
    require(isinstance(doc, dict) and
            set(doc) == {"authority", "authority_sha256", "pins", "schema", "version",
                         "visual", "visual_sha256"} and
            doc["schema"] == RIG_SCHEMA and _int_in(doc["version"], RIG_VERSION, RIG_VERSION),
            "invalid companion schema or fields")
    require(_hex_digest(doc["authority_sha256"]) and _hex_digest(doc["visual_sha256"]),
            "invalid companion digest")
    pins = doc["pins"]
    require(isinstance(pins, dict) and
            set(pins) == {"basis_scale_ppm", "joint_count", "names_sha256", "projection_sha256"} and
            _int_in(pins["basis_scale_ppm"], 1, 1_000_000_000) and
            _int_in(pins["joint_count"], 1, 256) and
            _hex_digest(pins["names_sha256"]) and _hex_digest(pins["projection_sha256"]),
            "invalid companion pins")
    rig = doc["authority"]
    require(isinstance(rig, dict) and set(rig) == {
        "action_paths", "capabilities", "chains", "envelope", "eye_roles", "filter", "gait",
        "held", "hurt", "plan", "protected", "roles", "sockets", "stances", "view_origin",
    }, "unexpected authority fields")
    require(rig["plan"] in PLANS, "invalid rig plan")
    caps = rig["capabilities"]
    require(isinstance(caps, list) and len(caps) == len(set(caps)) and
            all(c in CAPABILITIES for c in caps) and
            caps == [c for c in CAPABILITIES if c in caps],
            "invalid rig capabilities")
    roles = rig["roles"]
    require(isinstance(roles, list) and 0 < len(roles) <= MAX_RIG_FRAMES, "role count limit")
    parents = []
    mass_sum = 0
    for i, role in enumerate(roles):
        require(isinstance(role, dict) and set(role) == {
            "id", "importance", "local", "mass", "motor", "ordinal", "parent",
            "side", "swing", "twist", "virtual",
        } and _rig_token(role["id"]), "invalid semantic role")
        parent = role["parent"]
        is_virtual = role["virtual"]
        require(type(is_virtual) is bool and
                (_int_in(parent, -1, -1) and not is_virtual if not i else
                 _int_in(parent, 0, i - 1) and not roles[parent]["virtual"]),
                "invalid role hierarchy")
        _qframe(role["local"])
        require(role["side"] in SIDES and _int_in(role["ordinal"], 0, 255) and
                (role["side"] != "none" or role["ordinal"] == 0) and
                _int_in(role["importance"], 0, 255) and
                _int_in(role["swing"], 0, 180000) and _int_in(role["twist"], 0, 180000) and
                _int_in(role["mass"], 0, RIG_UNIT) and _int_in(role["motor"], 0, (1 << 31) - 1),
                "invalid role parameters")
        mass_sum += role["mass"]
        parents.append(parent)
    require(len({r["id"] for r in roles}) == len(roles), "duplicate role")
    require(mass_sum == RIG_UNIT, "role mass fractions must sum to one")
    chains = rig["chains"]
    require(isinstance(chains, list) and len(chains) <= MAX_RIG_CHAINS, "chain count limit")
    excluded = {0}
    feet = set()
    chain_ids = set()
    for chain in chains:
        require(isinstance(chain, dict) and
                set(chain) == {"extent", "id", "kind", "plane", "pole", "reach", "roles", "support"} and
                _rig_token(chain["id"]) and chain["id"] not in chain_ids and
                chain["kind"] in CHAIN_KINDS and type(chain["support"]) is bool and
                isinstance(chain["roles"], list) and 0 < len(chain["roles"]) <= MAX_RIG_FRAMES and
                all(_int_in(i, 0, len(roles) - 1) for i in chain["roles"]) and
                all(roles[chain["roles"][k]]["parent"] == chain["roles"][k - 1]
                    for k in range(1, len(chain["roles"]))) and
                _int_in(chain["extent"], 0, (1 << 31) - 1) and
                _int_in(chain["reach"], 0, (1 << 31) - 1) and
                isinstance(chain["plane"], list) and len(chain["plane"]) == 4 and
                all(_int_in(v, -(1 << 31), (1 << 31) - 1) for v in chain["plane"]),
                "invalid support chain")
        _qvec3(chain["pole"])
        chain_ids.add(chain["id"])
        if chain["support"]:
            for i in chain["roles"]:
                feet.add(i)
                while i >= 0:
                    excluded.add(i)
                    i = parents[i]
    for i, parent in enumerate(parents):
        if parent in feet:
            feet.add(i)
    sockets_list = rig["sockets"]
    require(isinstance(sockets_list, list) and len(roles) + len(sockets_list) <= MAX_RIG_FRAMES,
            "socket count limit")
    sockets = {}
    socket_ids = set()
    for socket in sockets_list:
        require(isinstance(socket, dict) and
                set(socket) == {"chain", "id", "kind", "local", "occupants", "reach", "role"} and
                _rig_token(socket["id"]) and socket["id"] not in socket_ids and
                socket["kind"] in SOCKET_KINDS and
                _int_in(socket["role"], 0, len(roles) - 1) and
                _int_in(socket["occupants"], 1, 15) and
                _int_in(socket["chain"], -1, len(chains) - 1) and
                _int_in(socket["reach"], 0, (1 << 31) - 1),
                "invalid socket record")
        _qframe(socket["local"])
        socket_ids.add(socket["id"])
    stances = rig["stances"]
    require(isinstance(stances, list) and 0 < len(stances) <= MAX_RIG_STANCES, "invalid stances")
    stance_ids = set()
    for st in stances:
        require(isinstance(st, dict) and set(st) == {"id", "shapes"} and
                _rig_token(st["id"]) and st["id"] not in stance_ids and
                isinstance(st["shapes"], list) and 0 < len(st["shapes"]) <= MAX_RIG_STRUCTURAL_SHAPES,
                "invalid stance")
        stance_ids.add(st["id"])
        for shape in st["shapes"]:
            _qshape(shape, len(roles), False)
        require(any(not shape["sensor"] for shape in st["shapes"]), "stance needs structural shape")
    held = rig["held"]
    require(isinstance(held, list) and len(held) <= MAX_RIG_HELD_SHAPES, "invalid held shapes")
    for item in held:
        require(isinstance(item, dict) and set(item) == {"shape", "socket"} and
                _int_in(item["socket"], 0, len(sockets_list) - 1), "invalid held shape")
        _qshape(item["shape"], len(roles), False)
    hurt = rig["hurt"]
    require(isinstance(hurt, list) and 0 < len(hurt) <= MAX_RIG_HURT_SHAPES, "invalid hurt shapes")
    for shape in hurt:
        _qshape(shape, len(roles), True)
    filt = rig["filter"]
    require(isinstance(filt, list) and len(filt) <= MAX_RIG_FILTER_PAIRS, "invalid self filter")
    for pair in filt:
        require(isinstance(pair, list) and len(pair) == 2 and
                _int_in(pair[0], 0, len(roles) - 1) and _int_in(pair[1], 0, len(roles) - 1) and
                pair[0] < pair[1], "invalid self filter pair")
    gait = rig["gait"]
    require(isinstance(gait, list) and len(gait) <= MAX_RIG_GAIT_GROUPS, "invalid gait groups")
    for group in gait:
        require(isinstance(group, dict) and set(group) == {"id", "stride", "supports"} and
                _rig_token(group["id"]) and _int_in(group["stride"], 1, (1 << 31) - 1) and
                isinstance(group["supports"], list) and 0 < len(group["supports"]) <= MAX_RIG_CHAINS,
                "invalid gait group")
        for sup in group["supports"]:
            require(isinstance(sup, list) and len(sup) == 3 and
                    _int_in(sup[0], 0, len(chains) - 1) and
                    _int_in(sup[1], 0, RIG_UNIT - 1) and _int_in(sup[2], 1, RIG_UNIT - 1),
                    "invalid gait support")
    action_paths = rig["action_paths"]
    require(isinstance(action_paths, list) and len(action_paths) <= MAX_RIG_ACTION_PATHS and
            all(_int_in(p, 1, 65535) for p in action_paths) and
            all(action_paths[i] < action_paths[i + 1] for i in range(len(action_paths) - 1)),
            "invalid action_paths")
    env = _qvec3(rig["envelope"])
    require(env[0] > 0 and env[1] > 0 and 0 <= env[2] < env[0], "invalid envelope")
    _qvec3(rig["view_origin"])
    require(isinstance(rig["eye_roles"], list) and len(rig["eye_roles"]) <= 2 and
            all(_int_in(r, 0, len(roles) - 1) for r in rig["eye_roles"]), "invalid eye_roles")
    require(_strictly_ascending(rig["protected"], len(roles)), "invalid protected roles")
    _check_authority(rig)
    visual = doc["visual"]
    require(isinstance(visual, dict) and
            set(visual) == {"bindings", "lods", "mask_version", "masks", "path_version"} and
            _int_in(visual["mask_version"], 1, 1) and _int_in(visual["path_version"], 1, 1),
            "invalid companion visual")
    bound_roles = [i for i, r in enumerate(roles) if not r["virtual"]]
    bindings = visual["bindings"]
    require(isinstance(bindings, list) and len(bindings) == len(bound_roles),
            "binding count mismatch")
    seen_joints = set()
    last_role = -1
    bound = set()
    for b in bindings:
        require(isinstance(b, dict) and set(b) == {"hash", "joint", "path", "role"} and
                _int_in(b["role"], 0, len(roles) - 1) and not roles[b["role"]]["virtual"] and
                b["role"] > last_role and
                _int_in(b["joint"], 0, pins["joint_count"] - 1) and b["joint"] not in seen_joints and
                _int_in(b["hash"], 0, 0xFFFFFFFF) and
                isinstance(b["path"], str) and 0 < len(b["path"].encode("utf-8")) <= 512,
                "invalid visual binding")
        last_role = b["role"]
        seen_joints.add(b["joint"])
        bound.add(b["role"])
    masks = visual["masks"]
    require(isinstance(masks, list) and len(masks) <= MAX_MASKS, "too many visual masks")
    mask_ids = set()
    for m in masks:
        require(isinstance(m, dict) and set(m) == {"id", "roles"} and
                _rig_token(m["id"]) and m["id"] not in mask_ids and
                _strictly_ascending(m["roles"], len(roles)), "invalid visual mask")
        mask_ids.add(m["id"])
    lods = visual["lods"]
    require(isinstance(lods, list) and len(lods) <= MAX_LODS, "too many visual lods")
    last_level = 0
    protected_set = set(rig["protected"])
    for lod in lods:
        require(isinstance(lod, dict) and set(lod) == {"level", "remap", "retain"} and
                _int_in(lod["level"], last_level + 1, MAX_LODS) and
                _strictly_ascending(lod["retain"], len(roles)) and
                isinstance(lod["remap"], list) and len(lod["remap"]) == pins["joint_count"] and
                all(_int_in(j, 0, pins["joint_count"] - 1) for j in lod["remap"]),
                "invalid visual lod")
        retain_set = set(lod["retain"])
        require(protected_set <= retain_set and
                all(roles[r]["parent"] < 0 or roles[r]["parent"] in retain_set for r in retain_set),
                "unclosed visual lod")
        last_level = lod["level"]
    require(doc["authority_sha256"] == sha(_canonical_bytes(rig)),
            "companion authority_sha256 mismatch")
    require(doc["visual_sha256"] == sha(_canonical_bytes({"pins": pins, "visual": visual})),
            "companion visual_sha256 mismatch")
    if raw_bytes is not None:
        require(raw_bytes == _canonical_bytes(doc), "companion is not in canonical form")
    for socket in sockets_list:
        sockets[socket["id"]] = socket
    return roles, sockets, {roles[i]["id"] for i in bound - excluded - feet}


def socket_rest(scene, key, anchor):
    """Compose the named socket's bind pose relative to its bound role joint."""
    if key == anchor:
        return np.zeros(3, dtype=float), np.array([0.0, 0.0, 0.0, 1.0], dtype=float)
    local = scene.trs[key]
    offset, orientation = local["translation"], local["rotation"]
    parent = scene.parents[key]
    while parent != anchor:
        require(parent is not None, "action socket outside its anchor")
        local = scene.trs[parent]
        q = local["rotation"]
        offset = rotation(q) @ (local["scale"] * offset) + local["translation"]
        orientation = _quat_mul(q, orientation)
        parent = scene.parents[parent]
    return offset, orientation


def companion_nodes(check, doc, scene, sockets, joint_nodes, used):
    """Resolve visual targets and check socket-local rest transforms against the actor."""
    roles = doc["authority"]["roles"]
    targets = set()
    role_nodes = {}
    for binding in doc["visual"]["bindings"]:
        node = joint_nodes[binding["joint"]]
        require(node in scene.nodes and not scene.ancestor(node, check.item),
                "unresolved companion target")
        targets.add(node)
        role_nodes.setdefault(binding["role"], set()).add(node)
    for key, socket in sockets.items():
        check.field = "authority.sockets." + key
        frame = _from_qframe(socket["local"])
        r_idx = socket["role"]
        while roles[r_idx]["virtual"]:
            frame = _compose_frame(_from_qframe(roles[r_idx]["local"]), frame)
            r_idx = roles[r_idx]["parent"]
        anchor = next(iter(role_nodes[r_idx]))
        expected_offset, expected_rot = frame
        if key in used:
            require(key in scene.nodes and not scene.ancestor(key, check.item),
                    "unresolved body socket")
        if key not in scene.nodes or scene.ancestor(key, check.item):
            continue
        require(scene.ancestor(key, anchor), "socket outside bound role")
        targets.add(key)
        actual_offset, actual_rot = socket_rest(scene, key, anchor)
        if not np.allclose(expected_offset, actual_offset, atol=1e-6, rtol=0):
            check.fail(expected_offset.tolist(), actual_offset.tolist(),
                       field=check.field + ".offset_m")
        if float(expected_rot @ actual_rot) < 0:
            actual_rot = -actual_rot
        if not np.allclose(expected_rot, actual_rot, atol=1e-6, rtol=0):
            check.fail(expected_rot.tolist(), actual_rot.tolist(),
                       field=check.field + ".rotation")
    return targets, role_nodes


def required_mask(c, action, row, roles, role_nodes, scene):
    """An unlisted child inherits the nearest masked role, including a zero default."""
    if row["variant"] != "upper":
        return
    weights = []
    for role in roles:
        parent = role["parent"]
        default = weights[parent] if parent >= 0 else 0
        weights.append(row["mask"].get(role["id"], default))
    bound = {n: i for i, nodes in role_nodes.items() for n in nodes}
    probes = {h["probe"] for h in action["holds"]}
    for step in action["steps"]:
        if "control" in step:
            probes.add(c["controls"][step["control"]]["probe"])
        if "touch" in step:
            probes.add(step["touch"]["probe"])
    for name in sorted(probes):
        node = c["probes"][name]["node"]
        while node is not None and node not in bound:
            node = scene.parents[node]
        require(node is not None and weights[bound[node]] == 1,
                "upper mask must fully drive "+name)


def validate_manifest(check, document):
    c = check.c
    filename = c["inputs"]["manifest"]
    check.focus(filename, "$")
    path = Snapshot(check.files, filename)
    manifest_raw = path.read_bytes()
    require(len(manifest_raw) <= 1 << 20, "oversized kit manifest")
    manifest = decode(manifest_raw)
    require(isinstance(manifest, dict) and
            set(manifest) == {"clips", "companion", "mesh", "rig_source_sha256",
                              "root_paths", "schema", "source_sha256", "version"} and
            manifest["schema"] == MANIFEST_SCHEMA and
            _int_in(manifest["version"], MANIFEST_VERSION, MANIFEST_VERSION) and
            _hex_digest(manifest["source_sha256"]) and
            _hex_digest(manifest["rig_source_sha256"]),
            "invalid kit manifest")
    require(document["manifest_sha256"] == sha(manifest_raw), "stale action generation")
    directory = path.parent
    seen = set()
    require(isinstance(manifest["clips"], list) and 0 < len(manifest["clips"]) <= 256,
            "manifest clip count limit")
    mesh_entry = manifest["mesh"]
    companion_entry = manifest["companion"]
    require(isinstance(mesh_entry, dict) and set(mesh_entry) == {"bytes", "file", "sha256"} and
            _safe_file_name(mesh_entry["file"]) and _int_in(mesh_entry["bytes"], 1, 256 << 20) and
            _hex_digest(mesh_entry["sha256"]), "invalid kit mesh entry")
    require(isinstance(companion_entry, dict) and
            set(companion_entry) == {"authority_sha256", "bytes", "file", "sha256", "visual_sha256"} and
            _safe_file_name(companion_entry["file"]) and
            _int_in(companion_entry["bytes"], 1, 256 << 20) and
            _hex_digest(companion_entry["sha256"]) and
            _hex_digest(companion_entry["authority_sha256"]) and
            _hex_digest(companion_entry["visual_sha256"]),
            "invalid kit companion entry")
    for entry in [mesh_entry, companion_entry, *manifest["clips"]]:
        if entry is not companion_entry:
            require(isinstance(entry, dict) and set(entry) == {"bytes", "file", "sha256"} and
                    _safe_file_name(entry["file"]) and _int_in(entry["bytes"], 1, 256 << 20) and
                    _hex_digest(entry["sha256"]), "invalid kit file entry")
        require(entry["file"] not in seen, "duplicate kit file entry")
        child = directory / entry["file"]
        check.focus(child.path.as_posix(), "sha256", "publication")
        seen.add(entry["file"])
        action_set.listed(directory, entry)
        check.focus(filename, "$")
    companion = directory / companion_entry["file"]
    check.focus(companion.path.as_posix(), "authority")
    companion_raw = companion.read_bytes()
    require(len(companion_raw) <= 1 << 20, "oversized companion")
    doc = decode(companion_raw)
    rig = rig_roles(doc, companion_raw)
    require(companion_entry["authority_sha256"] == doc["authority_sha256"] and
            companion_entry["visual_sha256"] == doc["visual_sha256"],
            "manifest companion digests disagree with companion")
    mesh_file = directory / mesh_entry["file"]
    check.focus(mesh_file.path.as_posix(), "mesh", "publication")
    require(Path(mesh_entry["file"]).suffix.lower() == ".lmesh",
            "unsupported published mesh format")
    lmesh = decode_lmesh(mesh_file.read_bytes())
    scene = check.scene("actor")
    check.focus(mesh_file.path.as_posix(), "mesh", "publication")
    joint_nodes = _verify_published_mesh(check, lmesh, doc, scene)
    stem = Path(mesh_entry["file"]).stem + "."
    clip_hashes = {entry["file"]: entry["sha256"] for entry in manifest["clips"]}
    check.focus(companion.path.as_posix(), "visual.bindings")
    used = {row[k] for row in document["entries"] for k in ("grip", "contact")}
    bound, role_nodes = companion_nodes(check, doc, scene, rig[1], joint_nodes, used)
    names = [entry["file"] for entry in manifest["clips"]]
    expected = set(c["body_clips"]) | {clip for _, _, _, clip in clips(c)}
    check.equal(sorted(stem+n+".lanim" for n in expected), sorted(names),
                field="clips", file=filename)
    palette = body_palette(check, scene, bound) | set(joint_nodes)
    decoded_clips = {}
    for name in names:
        child = directory / name
        check.focus(child.path.as_posix(), "tracks", "publication")
        try:
            decoded_clips[name] = decode_lanim(lmesh, child.read_bytes())
        except check.errors as exc:
            check.error(exc)
    check.focus(filename, "root_paths", "publication")
    require(isinstance(manifest["root_paths"], list), "invalid root_paths list")
    for entry in manifest["root_paths"]:
        require(isinstance(entry, dict) and entry.get("file") not in seen,
                "duplicate kit file entry")
        seen.add(entry.get("file"))
    _verify_root_paths(directory, stem, manifest["root_paths"], doc, clip_hashes,
                       lmesh, decoded_clips)
    for name in names:
        clip_obj = decoded_clips.get(name)
        if clip_obj is None:
            continue
        child = directory / name
        check.focus(child.path.as_posix(), "tracks", "publication")
        clip = name[len(stem):-len(".lanim")]
        try:
            _check_clip_parity(check, lmesh, scene, clip, clip_obj, palette)
        except check.errors as exc:
            check.error(exc)
    return directory, stem, rig, role_nodes, decoded_clips, lmesh, palette


def pivot_frame(check, pose, part, active, frame):
    """Lift to the nearest parent pivot, or to item space for a root pivot."""
    point = np.array(part["pivot_m"], dtype=float)
    axis = np.array(part["axis"], dtype=float)
    axis /= np.linalg.norm(axis)
    prefix = check.item+"."
    pivots = {prefix+check.c["parts"][name]["node"]: name for name in active}
    parent = None
    ancestor = pose.scene.parents[prefix+part["node"]]
    at = np.searchsorted(pose.frames, frame)
    while ancestor != check.item:
        require(ancestor is not None, "detached pivot")
        if ancestor in pivots:
            parent = pivots[ancestor]
            break
        r = rotation(pose.get(ancestor, "rotation")[at])
        point = r @ point + pose.get(ancestor, "translation")[at]
        axis = r @ axis
        ancestor = pose.scene.parents[ancestor]
    return parent, point, axis


def pivots(check, pose, row, a):
    parts = check.c["parts"]
    active = {key for s in a["steps"] for key in s.get("moves", {})
              if parts[key]["motion"] == "turn"}
    for key in sorted(active):
        visited = {key}
        parent = parts[key]["parent"]
        while parent:
            require(parent not in visited, "pivot cycle")
            if parts[parent]["motion"] != "turn":
                break
            visited.add(parent)
            active.add(parent)
            parent = parts[parent]["parent"]
    base = check.field
    check.names(active, [p["id"] for p in row["pivots"]], field=base+".pivots")
    for p in row["pivots"]:
        name = p["id"]
        if name not in parts:
            continue
        part = parts[name]
        field = base+".pivots."+name
        check.focus(check.c["inputs"]["actions"], field, check.action)
        try:
            frame = next((s["window"][0] for s in a["steps"] if name in s.get("moves", {})),
                         a["steps"][0]["window"][0])
            parent, point, axis = pivot_frame(check, pose, part, active, frame)
            check.equal(parent, p["parent"], field=field+".parent")
            require(np.allclose(p["axis"], axis, atol=.00001) and
                    np.allclose(p["point_m"], point, atol=.00005), "wrong pivot geometry")
            require(p["keys"], "missing pivot keys")
            frames, angles = np.transpose(p["keys"])
            lo, hi = part["range"]
            require(angles.min() >= lo-.05 and angles.max() <= hi+.05, "pivot outside limits")
            expected = np.interp(pose.frames, frames, angles)
            initial = a.get("pose", {}).get(name, part["rest"])
            actual = displacement(pose, check.item+"."+part["node"], part, initial)
            diff = float(np.max(abs(actual-expected)))
            if diff > .05:
                check.fail("angle error <= 0.05 deg", diff, field=field+".keys")
        except check.errors as exc:
            check.error(exc)


def legacy(check):
    c = check.c
    if "legacy" not in c["inputs"]:
        return
    d = check.document("legacy")
    check.equal(c["legacy_sha256"], check.files.hashes[c["inputs"]["legacy"]],
                field="legacy_sha256", file=check.name)
    require(set(d) <= {"fps", "frames", "basis", "transition", "camera", "service", "clips"}
            and isinstance(d["clips"], list) and len(d["clips"]) <= 512, "invalid legacy log")
    fields = {"loop", "loose", "lower_body", "lit", "view_lag", "events", "links_to",
              "clip", "profiles", "hands", "frames", "layer", "sound", "link_windows",
              "interrupt_windows", "parts", "unlit", "length_s", "hits", "style"}
    by_clip = {clip: (name, c["actions"][name]) for name, _, _, clip in clips(c)}
    expected_clips = set(c.get("legacy_clips", by_clip))
    require(expected_clips and expected_clips <= by_clip.keys(), "invalid legacy coverage")
    listed = [row["clip"] for row in d["clips"]]
    require(len(set(listed)) == len(listed) and expected_clips <= set(listed),
            "missing or duplicate legacy clips")
    for row in d["clips"]:
        require(set(row) <= fields and all(set(e) <= {"kind", "frame", "cue"}
                for e in row["events"]), "unknown legacy field")
        clip = row["clip"]
        if clip not in by_clip:
            continue
        name, a = by_clip[clip]
        field = "clips."+clip
        check.focus(c["inputs"]["legacy"], field, name)
        check.action, check.clip = name, clip
        hands = a["required_hands"]
        all_hands = {probe["hand"] for probe in c["probes"].values()}
        expected = hands[0] if len(hands) == 1 else hands
        if row["hands"] == "both" and len(hands) == 2 and set(hands) == all_hands:
            expected = "both"  # old two-hand log convention
        check.equal(expected, row["hands"], field=field+".hands")
        if a["cell"] == "powered" and row["parts"].get("cell") in ("removed", "empty"):
            stroke = next((s for s in a["steps"] if "ignite" in s and
                           "control" in c["ignition"][s["ignite"]]), None)
            label = ".ignition.cell" if stroke else ".parts.cell"
            step = name+"."+stroke["id"] if stroke else name
            check.fail("powered", row["parts"]["cell"], field=field+label, step=step)
        expected_events = []
        allowed_events = []
        for s in a["steps"]:
            frame = s["window"][0]
            starts_flame = any(c["effects"][e].get("flame") for e in s.get("start", []))
            stops_flame = any(c["effects"][e].get("flame") for e in s.get("stop", []))
            for kind in s.get("markers", []):
                if kind == "sound":
                    for e in s.get("start", []):
                        if c["effects"][e]["kind"] == "sound":
                            ev = dict(frame=frame, kind=kind, cue=e)
                            expected_events.append(ev)
                            allowed_events.append((ev,))
                elif kind == "flame":
                    if starts_flame and not stops_flame:
                        expected_events.append(dict(frame=frame, kind="lit"))
                        allowed_events.append((dict(frame=frame, kind="lit"),
                                               dict(frame=frame, kind="flame")))
                    elif stops_flame and not starts_flame:
                        expected_events.append(dict(frame=frame, kind="unlit"))
                        allowed_events.append((dict(frame=frame, kind="unlit"),
                                               dict(frame=frame, kind="flame")))
                    else:
                        expected_events.append(dict(frame=frame, kind="flame"))
                        allowed_events.append((dict(frame=frame, kind="flame"),
                                               dict(frame=frame, kind="lit")))
                else:
                    ev = dict(frame=frame, kind=kind)
                    expected_events.append(ev)
                    allowed_events.append((ev,))
        initial = any(c["effects"][e].get("flame") for e in c["states"][a["initial"]])
        actual = list(row["events"])
        lit_zero = _canonical_bytes({"frame": 0, "kind": "lit"})
        if (initial and actual and _canonical_bytes(actual[0]) == lit_zero and
                not (allowed_events and any(_canonical_bytes(opt) == lit_zero
                                            for opt in allowed_events[0]))):
            actual = actual[1:]
        matched = (len(actual) == len(allowed_events) and
                   all(any(_canonical_bytes(ev) == _canonical_bytes(opt) for opt in opts)
                       for ev, opts in zip(actual, allowed_events)))
        if not matched:
            check.fail(expected_events, actual, field=field+".events")


def action_set_rule(check):
    from item_rules import contacts, holds, motion, props

    c = check.c
    try:
        legacy(check)
    except check.errors as exc:
        check.error(exc)
    check.clip = check.action = ""
    document = check.document("actions")
    require("manifest" in c["inputs"], "compiled manifest required for action admission")
    require(set(document) == {"schema", "entries", "manifest_sha256"} and
            versioned(document["schema"], "actions.v1") and isinstance(document["entries"], list)
            and 0 < len(document["entries"]) <= 256, "invalid action document")
    from check_item import canonical
    source = check.document("actions_source")
    if canonical(source) != canonical({k: v for k, v in document.items() if k != "manifest_sha256"}):
        check.fail("source matches published actions", "action metadata changed", field="entries")
    publication = validate_manifest(check, document)
    directory, stem, (roles, sockets, allowed), role_nodes, decoded_clips, lmesh, palette = publication
    scene = check.scene("actor")
    families = {}
    rows = {}
    for index, row in enumerate(document["entries"]):
        check.focus(c["inputs"]["actions"], f"entries[{index}]")
        require(set(row) == action_set.FIELDS and action_set.identifier(row["item"])
                and action_set.identifier(row["action"]) and row["style"] in action_set.STYLES
                and row["variant"] in action_set.VARIANTS, "unexpected action fields or family")
        clip_file = stem + row["clip"] + ".lanim"
        action_set.timeline(row, directory / clip_file, clip=decoded_clips.get(clip_file))
        action_set.curves(row)
        grip = sockets[row["grip"]]
        require(grip["kind"] == "grip" and row["contact"] in sockets, "invalid action socket")
        if row["variant"] == "upper":
            mask = row["mask"]
            require(isinstance(mask, dict) and set(mask) <= allowed and
                    mask.get(roles[grip["role"]]["id"]) == 1 and
                    all(action_set.scalar(w) and 0 < w <= 1 for w in mask.values()),
                    "invalid role mask")
        else:
            require(row["mask"] == "full", "invalid full mask")
        family = families.setdefault((row["item"], row["action"]), {})
        variant = row["style"], row["variant"]
        require(variant not in family, "duplicate action variant")
        if family:
            first = next(iter(family.values()))
            require(all(canonical(row[k]) == canonical(first[k]) for k in (
                "rate", "first", "last", "markers", "grip", "contact", "pivots")),
                "variant disagreement")
        family[variant] = row
        if row["item"] != check.item:
            require(row["clip"] in c["body_clips"] and row["clip"] in scene.animations,
                    "undeclared foreign action clip")
            continue
        key = row["action"], row["style"], row["variant"]
        require(key not in rows, "duplicate variant")
        rows[key] = row
    for family in families.values():
        require(len(family) == 4 and
                canonical(family["realistic", "upper"]["mask"]) ==
                canonical(family["animated", "upper"]["mask"]),
                "incomplete or inconsistent action family")
    expected = {(name, style, variant): clip for name, style, variant, clip in clips(c)}
    check.names(expected, rows, field="entries")
    masks, pivot_rows, hits = {}, {}, {}
    for key, clip in expected.items():
        if key not in rows:
            continue
        name, style, variant = key
        check.action, check.clip = name, clip
        a = c["actions"][name]
        field = "entries."+".".join(key)
        check.focus(c["inputs"]["actions"], field, name)
        try:
            row = rows[key]
            first, last = a["steps"][0]["window"][0], a["steps"][-1]["window"][1]
            for k, value in (("clip", clip), ("first", first), ("last", last), ("rate", a["rate"]),
                             ("grip", a["grip"]), ("contact", a["contact"]),
                             ("markers", markers(a))):
                check.equal(value, row[k], field=field+"."+k)
            require(len(row["markers"]) <= 32, "too many markers")
            for socket in (a["grip"], a["contact"]):
                require(socket in scene.nodes, "unbound actor socket")
                require(not scene.ancestor(socket, check.item), "item node used as a body socket")
            mask = row["mask"]
            required_mask(c, a, row, roles, role_nodes, scene)
            check.equal(masks.setdefault((name, variant), mask), mask, field=field+".mask")
            check.equal(pivot_rows.setdefault(name, row["pivots"]), row["pivots"],
                        field=field+".pivots")
            pose = Pose(scene, clip, a["rate"], first, last)
            pivots(check, pose, row, a)
            for m in row["markers"]:
                if m["kind"] == "hit":
                    for socket in (a["grip"], a["contact"]):
                        at_hit = pose.world(socket)[pose.frames == m["frame"]]
                        hit_key = name, variant, m["frame"], socket
                        require(len(at_hit) and np.allclose(
                            hits.setdefault(hit_key, at_hit), at_hit, atol=.0002),
                            "style hit frames disagree")
            clip_obj = decoded_clips.get(stem + clip + ".lanim")
            if clip_obj is not None:
                path = directory / (stem+clip+".lanim")
                check.focus(path.path.as_posix(), "tracks", name)
                runtime = compare_tracks(check, scene, pose, clip_obj.tracks, lmesh, palette)
                if runtime is not None:
                    for measure in (contacts, holds, motion, props):
                        check.focus(path.path.as_posix(), "tracks", name)
                        measure(check, runtime, a, clip, check.item+".")
        except check.errors as exc:
            check.error(exc)
