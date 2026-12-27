#!/usr/bin/env python3
"""A compiled character as the game reads it: .lmesh (LMS2) and .lanim (LANM) files, and the
runtime's own single precision rules for posing and skinning it.

The importer (`asset_processor --skinned-morph`) decides everything that is not a plain copy:
how skin weights are rounded to bytes, how morph weights become floats, which joints exist and
in what order. This module reads that output and then does only what src/luminumbra_common/
animation/AnimationRuntime.cpp does, in float32 and in the same order of operations, so a number
measured here is the number the game shows. Nothing here converts a glTF value itself.

Sources ported, line by line:

* AnimationRuntime.cpp: SamplePose, SampleTrack, SlerpQuat, NlerpQuat, NormalizeQuat, Lerp,
  MatrixFromJointPose, MatrixMultiply, ComputeGlobalMatrices, ComputeJointPalette,
* SkinnedMorph.h: QuantizeMorphWeight, BindMorphTargets,
* DeterministicMath.h: Sin, Atan2 (the runtime never calls libm trigonometry).

Arrays are numpy float32 with one operation per statement, because the runtime is compiled with
-ffp-contract=off. Sums run in the order of the C++ loops. Matrices are column-major rows of 16
floats, exactly as the runtime holds them.
"""

from __future__ import annotations

import math
import struct
from pathlib import Path

import numpy as np

F32 = np.float32
LMS2_MAGIC = b"LMS2"
LANM_MAGIC = b"LANM"
LMS2_HEADER = 36
MAX_JOINTS = 256
MAX_MORPHS = 4
NAME_BYTES = 64
NO_ROLE = 0xFFFFFFFF
STEP, LINEAR, CUBIC = 1, 2, 3
TRANSLATION, ROTATION, SCALE, WEIGHTS = 0, 1, 2, 3
COMPONENTS = {TRANSLATION: 3, ROTATION: 4, SCALE: 3}

VERTEX = np.dtype(
    [("position", "<f4", 3), ("normal", "<f4", 3), ("uv", "<f4", 2), ("joints", "u1", 4),
     ("weights", "u1", 4)]
)  # fmt: skip
JOINT = np.dtype(
    [("hash", "<u4"), ("parent", "<i4"), ("inverse", "<f4", 16), ("translation", "<f4", 3),
     ("rotation", "<f4", 4), ("scale", "<f4", 3)]
)  # fmt: skip
TARGET = np.dtype([("name", f"S{NAME_BYTES}"), ("weight", "<f4")])
DELTA = np.dtype([("position", "<f4", 3), ("normal", "<f4", 3)])
assert (VERTEX.itemsize, JOINT.itemsize, TARGET.itemsize, DELTA.itemsize) == (40, 112, 68, 24)

# DeterministicMath.h
PI, TWO_PI, HALF_PI, INV_TWO_PI = (
    F32(math.pi),
    F32(2 * math.pi),
    F32(math.pi / 2),
    F32(0.5 / math.pi),
)
ZERO, ONE, HALF = F32(0), F32(1), F32(0.5)


class FormatError(ValueError):
    """A compiled file the game would refuse, or one the reader cannot hold."""


def fnv1a(data: bytes | str, seed: int = 2166136261) -> int:
    """The hash of joint names and of the morph signature (HashJointName, BindMorphTargets)."""
    for byte in data.encode() if isinstance(data, str) else data:
        seed = ((seed ^ byte) * 16777619) & 0xFFFFFFFF
    return seed


def read_file(path: Path, limit: int) -> np.ndarray:
    """The bytes of a file as an array, refused above `limit` before anything is read."""
    size = path.stat().st_size
    if size > limit:
        raise FormatError(f"{path.name} exceeds the size limit ({limit} bytes)")
    return np.fromfile(path, np.uint8)


def _take(data: np.ndarray, dtype: np.dtype, count: int, offset: int, what: str) -> np.ndarray:
    end = offset + count * dtype.itemsize
    if count < 0 or end > len(data):
        raise FormatError(f"{what} runs past the end of the file")
    return np.frombuffer(data, dtype, count, offset)


class Skeleton:
    """The joints of a mesh and its morph binding, copied out of the file so that the file's bytes
    can be released."""

    def __init__(self, joints: np.ndarray, names: list[str], defaults: np.ndarray, signature: int):
        self.joints = joints.copy()
        self.morph_names = names
        self.morph_defaults = defaults.copy()
        self.signature = signature

    @property
    def defaults(self) -> np.ndarray:
        """BindMorphTargets: the byte weight of every target at rest."""
        return quantize_morph(self.morph_defaults)


class Mesh:
    """LOD0 of an LMS2 file: vertices, triangles, skeleton and morph targets. Views, no copies."""

    def __init__(self, data: np.ndarray, name: str = "mesh") -> None:
        if len(data) < LMS2_HEADER or bytes(data[:4]) != LMS2_MAGIC:
            raise FormatError(f"{name} is not an LMS2 mesh")
        version, vertices, indices, joints = struct.unpack_from("<4I", data, 4)
        if version not in (2, 3):
            raise FormatError(f"{name}: LMS2 version {version} has no detail levels")
        if not 0 < joints <= MAX_JOINTS or vertices == 0 or indices == 0 or indices % 3:
            raise FormatError(f"{name} has an invalid vertex, index or joint count")
        offset = LMS2_HEADER
        self.vertices = _take(data, VERTEX, vertices, offset, "the vertices")
        offset += VERTEX.itemsize * vertices
        self.indices = _take(data, np.dtype("<u4"), indices, offset, "the indices")
        offset += 4 * indices
        self.joints = _take(data, JOINT, joints, offset, "the joints")
        offset += JOINT.itemsize * joints
        if (self.indices >= vertices).any():
            raise FormatError(f"{name} has an index outside its vertices")
        if (self.vertices["joints"] >= joints).any():
            raise FormatError(f"{name} weights a vertex to a joint outside its skeleton")
        parents = self.joints["parent"]
        if ((parents < -1) | (parents >= np.arange(joints))).any():
            raise FormatError(f"{name} has a joint that comes before its parent")
        role, levels = struct.unpack_from(
            "<2I", _take(data, np.dtype("<u4"), 2, offset, "the chain")
        )
        offset += 8
        if levels == 0 or (role == NO_ROLE and levels != 1):
            raise FormatError(f"{name} has an invalid detail chain")
        level_vertices = [vertices]
        for _ in range(1, levels):
            slots, count, tris = _take(data, np.dtype("<u4"), 3, offset, "a level header")
            offset += 12
            level_vertices.append(int(count))
            offset += 4 * int(slots) + VERTEX.itemsize * int(count) + 4 * int(tris)
            if offset > len(data):
                raise FormatError(f"{name} has a detail level that runs past the end")
        self.signature = 0
        self.morph_names: list[str] = []
        self.morph_defaults = np.zeros(0, F32)
        self.deltas = np.zeros((0, vertices), DELTA)
        if version == 3:
            (count,) = _take(data, np.dtype("<u4"), 1, offset, "the morph count")
            offset += 4
            if not 1 <= count <= MAX_MORPHS:
                raise FormatError(
                    f"{name} has {count} morph targets; 1 to {MAX_MORPHS} are allowed"
                )
            targets = _take(data, TARGET, int(count), offset, "the morph targets")
            offset += TARGET.itemsize * int(count)
            raw = targets.view(np.uint8).reshape(int(count), TARGET.itemsize)[:, :NAME_BYTES]
            self.morph_names = [bytes(r).split(b"\0")[0].decode("ascii", "replace") for r in raw]
            self.morph_defaults = targets["weight"]
            # BindMorphTargets hashes every byte of the zero-padded names, in order.
            self.signature = fnv1a(raw.tobytes())
            self.deltas = _take(data, DELTA, int(count) * vertices, offset, "the morph deltas")
            self.deltas = self.deltas.reshape(int(count), vertices)
            offset += DELTA.itemsize * int(count) * sum(level_vertices)
        if offset != len(data):
            raise FormatError(f"{name} has {len(data) - offset} unexpected bytes at its end")
        if version == 3 and not np.isfinite(self.deltas["position"]).all():
            raise FormatError(f"{name} has a non-finite morph delta")
        self.role = int(role)
        self.version = version

    def skeleton(self) -> Skeleton:
        return Skeleton(self.joints, self.morph_names, self.morph_defaults, self.signature)

    def skin_weights(self) -> np.ndarray:
        """Each vertex's four weights as the renderer reads them: bytes over 255, in float32."""
        return self.vertices["weights"].astype(np.float32) / np.float32(255)


def all_finite(values: np.ndarray, chunk: int = 1 << 18) -> bool:
    """Whether every value is finite, looking at one slice at a time so that the answer needs
    no array the size of the input."""
    flat = values.reshape(-1)
    return all(np.isfinite(flat[i : i + chunk]).all() for i in range(0, len(flat), chunk))


class Track:
    def __init__(self, joint: int, target: int, interpolation: int, times: np.ndarray,
                 values: np.ndarray) -> None:  # fmt: skip
        self.joint, self.target, self.interpolation = joint, target, interpolation
        self.times, self.values = times, values  # values: (keys, components * 3 if cubic)

    @property
    def components(self) -> int:
        return self.values.shape[1] // (3 if self.interpolation == CUBIC else 1)


class Clip:
    """A LANM v2 or v3 file. The tracks are views into the file's bytes."""

    def __init__(self, data: np.ndarray, name: str = "clip", morphs: int = 0) -> None:
        if len(data) < 16 or bytes(data[:4]) != LANM_MAGIC:
            raise FormatError(f"{name} is not a LANM clip")
        version, count, duration = struct.unpack_from("<IIf", data, 4)
        if version not in (2, 3):
            raise FormatError(f"{name}: LANM version {version} is not one the importer writes")
        if not math.isfinite(duration) or duration < 0 or count == 0:
            raise FormatError(f"{name} has no tracks or an invalid duration")
        self.duration = F32(duration)
        self.tracks: list[Track] = []
        offset = 16
        for _ in range(count):
            joint, target, keys, components, interpolation = struct.unpack_from(
                "<5I", _take(data, np.dtype("<u4"), 5, offset, "a track header").tobytes()
            )  # fmt: skip
            offset += 20
            if keys == 0 or interpolation not in (STEP, LINEAR, CUBIC):
                raise FormatError(f"{name} has an invalid track")
            if target == WEIGHTS:
                if not 1 <= components <= MAX_MORPHS or interpolation == CUBIC:
                    raise FormatError(f"{name} has an invalid weights track")
            elif components != COMPONENTS.get(target):
                raise FormatError(f"{name} has a track of the wrong width")
            times = _take(data, np.dtype("<f4"), keys, offset, "the key times")
            offset += 4 * keys
            width = components * (3 if interpolation == CUBIC else 1)
            values = _take(data, np.dtype("<f4"), keys * width, offset, "the key values")
            offset += 4 * keys * width
            if not (all_finite(times) and all_finite(values)):
                raise FormatError(f"{name} has a non-finite key")
            self.tracks.append(
                Track(joint, target, interpolation, times, values.reshape(keys, width))
            )
        if offset != len(data):
            raise FormatError(f"{name} has {len(data) - offset} unexpected bytes at its end")


def quantize_morph(weight: np.ndarray) -> np.ndarray:
    """QuantizeMorphWeight: a valid weight in 0..1 to a byte as double(w) * 255 + 0.5 truncated."""
    weight = np.asarray(weight, F32)
    with np.errstate(all="ignore"):
        valid = np.isfinite(weight) & (weight >= 0) & (weight <= 1)
        scaled = np.where(valid, weight.astype(np.float64) * 255.0 + 0.5, 0.0)
    return scaled.astype(np.uint8)


# --- single precision arithmetic of the runtime ------------------------------------------------


def lerp(a: np.ndarray, b: np.ndarray, u: np.ndarray) -> np.ndarray:
    """a * (1 - u) + b * u"""
    return a * (ONE - u) + b * u


def _sum4(x: np.ndarray, y: np.ndarray) -> np.ndarray:
    """x0*y0 + x1*y1 + x2*y2 + x3*y3 over the last axis, added in that order."""
    total = x[..., 0] * y[..., 0]
    for c in (1, 2, 3):
        total = total + x[..., c] * y[..., c]
    return total


def normalize_quat(q: np.ndarray) -> np.ndarray:
    norm = _sum4(q, q)
    ok = np.isfinite(norm) & (norm > 0)
    scale = ONE / np.sqrt(np.where(ok, norm, ONE))
    out = q * scale[..., None]
    out[~ok] = (0, 0, 0, 1)
    return out


def nlerp_quat(a: np.ndarray, b: np.ndarray, u: np.ndarray) -> np.ndarray:
    dot = _sum4(a, b)
    sign = np.where(dot < 0, F32(-1), ONE)[..., None]
    blended = lerp(a, sign * b, u[..., None])
    length_sq = _sum4(blended, blended)
    ok = length_sq > 0
    scale = ONE / np.sqrt(np.where(ok, length_sq, ONE))
    out = blended * scale[..., None]
    out[~ok] = (0, 0, 0, 1)
    return out


def sin_poly(x: np.ndarray) -> np.ndarray:
    x2 = x * x
    p = F32(-0.00018363)
    p = p * x2 + F32(0.00830629)
    p = p * x2 + F32(-0.16664824)
    p = p * x2 + F32(0.99999660)
    return x * p


def det_sin(x: np.ndarray) -> np.ndarray:
    """DeterministicMath::Sin: reduce to [-pi, pi], fold to [-pi/2, pi/2], minimax polynomial."""
    k = np.trunc(x * INV_TWO_PI + np.where(x >= 0, HALF, -HALF)).astype(np.float32)
    r = x - k * TWO_PI
    folded = np.where(r > HALF_PI, PI - r, np.where(r < -HALF_PI, -PI - r, r))
    return sin_poly(folded.astype(np.float32))


def atan_unit(x: np.ndarray) -> np.ndarray:
    x2 = x * x
    p = F32(-0.01172120)
    for coefficient in (0.05265332, -0.11643287, 0.19354346, -0.33262347, 0.99997726):
        p = p * x2 + F32(coefficient)
    return x * p


def det_atan(x: np.ndarray) -> np.ndarray:
    ax = np.where(x < 0, -x, x)
    inner = ax <= 1
    folded = HALF_PI - atan_unit(ONE / np.where(inner, ONE, ax))
    return np.where(inner, atan_unit(np.where(inner, x, ZERO)), np.where(x < 0, -folded, folded))


def det_atan2(y: np.ndarray, x: np.ndarray) -> np.ndarray:
    safe = np.where(x == 0, ONE, x)
    ratio = det_atan(y / safe)
    return np.select(
        [x > 0, (x < 0) & (y >= 0), x < 0, y > 0, y < 0],
        [ratio, ratio + PI, ratio - PI, HALF_PI, -HALF_PI],
        ZERO,
    ).astype(np.float32)


def slerp_quat(a: np.ndarray, b: np.ndarray, u: np.ndarray) -> np.ndarray:
    """SlerpQuat: shortest arc from the sequential single precision dot of the normalized keys."""
    qa, qb = normalize_quat(a), normalize_quat(b)
    dot = _sum4(qa, qb)
    flip = dot < 0
    qb = np.where(flip[:, None], -qb, qb)
    dot = np.minimum(np.where(flip, -dot, dot), ONE)
    near = dot > F32(0.9995)
    out = np.empty_like(qa)
    if near.any():
        out[near] = nlerp_quat(qa[near], qb[near], u[near])
    far = ~near
    if far.any():
        d, t = dot[far], u[far]
        theta = det_atan2(np.sqrt(ONE - d * d), d)
        denominator = det_sin(theta)
        left = (det_sin((ONE - t) * theta) / denominator)[:, None]
        right = (det_sin(t * theta) / denominator)[:, None]
        out[far] = normalize_quat(left * qa[far] + right * qb[far])
    return out


def sample_track(track: Track, time: np.ndarray) -> np.ndarray:
    """SampleTrack at every float32 time: an array (frames, components)."""
    times, values = track.times, track.values
    comps = track.components
    cubic = track.interpolation == CUBIC
    offset = comps if cubic else 0
    out = np.empty((len(time), comps), F32)
    first = (time <= times[0]) | (len(times) == 1)
    last = ~first & (time >= times[-1])
    out[first] = values[0, offset : offset + comps]
    out[last] = values[-1, offset : offset + comps]
    mid = np.flatnonzero(~first & ~last)
    if not len(mid):
        return out
    at = time[mid]
    nxt = np.searchsorted(times, at, side="right")  # std::upper_bound
    prev = nxt - 1
    t0, t1 = times[prev], times[nxt]
    span = t1 - t0
    u = np.zeros(len(mid), F32)
    np.divide(at - t0, span, out=u, where=span > 0)
    a, b = values[prev, offset : offset + comps], values[nxt, offset : offset + comps]
    if track.interpolation == STEP:
        out[mid] = a
    elif cubic:
        u2 = u * u
        u3 = u2 * u
        h00 = (F32(2) * u3 - F32(3) * u2 + ONE)[:, None]
        h10 = (u3 - F32(2) * u2 + u)[:, None]
        h01 = (F32(-2) * u3 + F32(3) * u2)[:, None]
        h11 = (u3 - u2)[:, None]
        span = span[:, None]
        mixed = (
            h00 * a
            + h10 * span * values[prev, 2 * comps :]
            + h01 * b
            + h11 * span * values[nxt, :comps]
        )
        out[mid] = normalize_quat(mixed) if track.target == ROTATION else mixed
    elif track.target == ROTATION:
        out[mid] = slerp_quat(a, b, u)
    else:
        out[mid] = lerp(a, b, u[:, None])
    return out


# --- skeleton, pose and palette ----------------------------------------------------------------


def matrix_from_pose(t: np.ndarray, q: np.ndarray, s: np.ndarray) -> np.ndarray:
    """MatrixFromJointPose for many poses: (n, 16) column-major. q is used as copied."""
    x, y, z, w = (q[:, i] for i in range(4))
    xx, yy, zz = x * x, y * y, z * z
    xy, xz, yz = x * y, x * z, y * z
    wx, wy, wz = w * x, w * y, w * z
    two = F32(2)
    out = np.zeros((len(q), 16), F32)
    out[:, 0] = (ONE - two * (yy + zz)) * s[:, 0]
    out[:, 1] = (two * (xy + wz)) * s[:, 0]
    out[:, 2] = (two * (xz - wy)) * s[:, 0]
    out[:, 4] = (two * (xy - wz)) * s[:, 1]
    out[:, 5] = (ONE - two * (xx + zz)) * s[:, 1]
    out[:, 6] = (two * (yz + wx)) * s[:, 1]
    out[:, 8] = (two * (xz + wy)) * s[:, 2]
    out[:, 9] = (two * (yz - wx)) * s[:, 2]
    out[:, 10] = (ONE - two * (xx + yy)) * s[:, 2]
    out[:, 12:15] = t
    out[:, 15] = 1
    return out


def multiply(a: np.ndarray, b: np.ndarray) -> np.ndarray:
    """MatrixMultiply: column-major a * b over leading axes, summed over k in order."""
    out = np.empty(np.broadcast_shapes(a.shape, b.shape), F32)
    for col in range(4):
        for row in range(4):
            total = a[..., row] * b[..., col * 4]
            for k in range(1, 4):
                total = total + a[..., k * 4 + row] * b[..., col * 4 + k]
            out[..., col * 4 + row] = total
    return out


def frame_times(duration: F32, frames: int) -> np.ndarray:
    """Evenly spaced times around a clip as float32, the clock SamplePose reads."""
    return (np.arange(frames) / frames * float(duration)).astype(np.float32)


def pose_palette(
    mesh: Skeleton, clip: Clip | None, time: np.ndarray
) -> tuple[np.ndarray, np.ndarray]:
    """SamplePose and ComputeJointPalette at every time: (frames, joints, 16) float32 and the
    byte morph weights (frames, targets). No clip is the bind pose."""
    frames, joints = len(time), len(mesh.joints)
    with np.errstate(all="ignore"):
        time = np.minimum(np.maximum(np.where(np.isnan(time), ZERO, time), ZERO),
                          clip.duration if clip else ZERO)  # fmt: skip
        first: dict[int, int] = {}
        for j, name in enumerate(mesh.joints["hash"].tolist()):
            first.setdefault(name, j)
        moved: dict[tuple[int, int], Track] = {}
        morph = None
        for track in clip.tracks if clip else ():
            if track.target == WEIGHTS:
                if (
                    mesh.morph_names
                    and track.joint == mesh.signature
                    and track.components == len(mesh.morph_names)
                ):
                    values = np.zeros((frames, MAX_MORPHS), F32)
                    values[:, : track.components] = sample_track(track, time)
                    morph = quantize_morph(values)[:, : track.components]
            elif track.joint in first:
                moved[first[track.joint], track.target] = track
        if morph is None:
            morph = np.broadcast_to(mesh.defaults, (frames, len(mesh.morph_names)))
        globals_ = np.empty((frames, joints, 16), F32)
        palette = np.empty((frames, joints, 16), F32)
        for j in range(joints):
            row = mesh.joints[j]
            parts = []
            for target, bind in ((TRANSLATION, row["translation"]), (ROTATION, row["rotation"]),
                                 (SCALE, row["scale"])):  # fmt: skip
                track = moved.get((j, target))
                parts.append(
                    sample_track(track, time)
                    if track
                    else np.broadcast_to(bind, (frames, len(bind)))
                )
            local = matrix_from_pose(*parts)
            parent = int(row["parent"])
            globals_[:, j] = multiply(globals_[:, parent], local) if parent >= 0 else local
            palette[:, j] = multiply(globals_[:, j], row["inverse"])
    return palette, morph


def morph_positions(base: np.ndarray, deltas: np.ndarray, weights: np.ndarray) -> np.ndarray:
    """The vertex shader's `position += weight * delta` for each target in turn: byte weights
    over 255, in float32. `deltas` is (targets, vertices, 3)."""
    base = base.astype(np.float32)
    for delta, weight in zip(deltas, weights, strict=True):
        if weight:
            base = base + (F32(weight) / F32(255)) * delta
    return base
