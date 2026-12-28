#!/usr/bin/env python3
"""Choose a single translation for a sampled fit. Run with a JSON file or - for stdin.

fit_matrix.v1 uses named maps. Points are in Y-up world metres. offsets_m are
world translations unless mount names three points (origin, x, xy) defining
a right-handed frame per pose. x lies on +X and xy in the positive Y half-plane.
poses maps required IDs to {clip, time_s}. Supply samples by pose ID, with points_m
mapping point names to xyz. Or bind vertices directly with tracks, each containing
a pose_samples.sample_pose record and a vertices map from point name to vertex ID.
Match on clip and seconds, never array order or a repeated motion phase.

Regions are planes (origin point and normal vector or outward point), axis-aligned
boxes (center point and half_m), or recorded surfaces. Each pair names a region,
a minimum signed distance min_mm and optionally a subset of poses. Map probe point
names to represented area in mm² (zero for isolated probes). Bearing pairs also
set max_mm, contact_mm and min_area_mm2. Count cells within ±contact_mm once.
For recorded regions, supply samples[id].measurements[pair] with min_mm and, for
bearings, max_mm and area_mm2. Optional min_at and max_at name the witnesses.
These measurements describe the original mount only. Other offsets need new data.

Each load names a pair, fixed anchor point, moving balance point, mass_kg and
max_torque_nm. In hang mode the balance must lie below the anchor. In press mode
gravity must push into a contacting bearing. A single outward reaction acts at
the contact centroid (recorded surfaces supply origin and normal like a plane).
Mode "either" accepts a free hang within tolerance or checks pressure at that pose.
This is a static moment screen, without friction, inertia or strap stiffness.

Feasible mounts minimize peak absolute bearing separation, then maximize minimum
clearance margin, then minimize translation length and name. Missing evidence
gives unknown. Exit 0 for feasible, 1 for blocked or unknown, 2 for invalid input.
See test_fit_matrix.py for a complete example.
"""

from __future__ import annotations

import argparse
import json
import math
from pathlib import Path
import sys

SCHEMA = "fit_matrix.v1"
COVERAGE = "Samples are not continuous clearance. Movement is between adjacent samples per clip."
BEARING = ("max_mm", "contact_mm", "min_area_mm2")
_TINY = math.ulp(0.0)


def _name(value, field):
    if not isinstance(value, str) or not value.strip() or not value.isprintable():
        raise ValueError(f"{field}: expected a nonblank name")
    return value


def _map(value, field, *, empty=False):
    if not isinstance(value, dict) or (not empty and not value):
        raise ValueError(f"{field}: expected {'an' if empty else 'a nonempty'} object")
    for key in value:
        _name(key, field)
    return value


def _fields(value, field, required, optional=()):
    _map(value, field, empty=True)
    for key in required:
        if key not in value:
            raise ValueError(f"{field}.{key}: missing field")
    for key in value:
        if key not in required and key not in optional:
            raise ValueError(f"{field}.{key}: unexpected field")


def _number(value, field, *, low=None, positive=False):
    try:
        valid = type(value) in (int, float) and math.isfinite(value)
    except OverflowError:
        valid = False
    if not valid:
        raise ValueError(f"{field}: expected a finite number")
    if positive and value <= 0:
        raise ValueError(f"{field}: expected a positive number")
    if low is not None and value < low:
        raise ValueError(f"{field}: expected at least {low}")
    return float(value)


def _sum(field, values):
    try:
        total = math.fsum(values)
    except (OverflowError, ValueError) as error:
        raise ValueError(f"{field}: sum out of numeric range") from error
    return _number(total, field)


def _vector(value, field, *, positive=False):
    if not isinstance(value, (list, tuple)) or len(value) != 3:
        raise ValueError(f"{field}: expected three coordinates")
    return tuple(_number(x, f"{field}[{i}]", positive=positive) for i, x in enumerate(value))


def _rnd(val):
    if val == 0.0:
        return 0.0
    if abs(val) < sys.float_info.min:
        return _TINY
    return 0.5 * math.ulp(val)


def _up(x):
    return math.nextafter(x, math.inf) if math.isfinite(x) else x


def _down(x):
    return math.nextafter(x, -math.inf) if math.isfinite(x) else x


class _Bound:
    """Scalar value carrying outward-rounded lower and upper error radii."""
    __slots__ = ("val", "lo_err", "hi_err")

    def __init__(self, val, lo_err=0.0, hi_err=0.0):
        self.val = float(val)
        self.lo_err = float(lo_err)
        self.hi_err = float(hi_err)

    @classmethod
    def exact(cls, val):
        return cls(float(val), 0.0, 0.0)

    @classmethod
    def from_input(cls, val):
        val = float(val)
        err = _rnd(val)
        return cls(val, err, err)

    @property
    def lo(self):
        return _down(self.val - self.lo_err) if self.lo_err else self.val

    @property
    def hi(self):
        return _up(self.val + self.hi_err) if self.hi_err else self.val


_ZERO_B = _Bound.exact(0.0)
_ZERO_BVEC = (_ZERO_B, _ZERO_B, _ZERO_B)
_G_B = _Bound.exact(9.80665)
_MM_PER_M_B = _Bound.exact(1000.0)


def _b_vec(vec):
    return tuple(_Bound.from_input(c) for c in vec)


def _b_neg(a):
    return _Bound(-a.val, a.hi_err, a.lo_err)


def _b_add(a, b, field="value"):
    val = _number(a.val + b.val, field)
    rnd = _TINY if (val == 0.0 and a.val != -b.val) else _rnd(val)
    lo_err = _up(_up(a.lo_err + b.lo_err) + rnd)
    hi_err = _up(_up(a.hi_err + b.hi_err) + rnd)
    return _Bound(val, _number(lo_err, field), _number(hi_err, field))


def _b_sub(a, b, field="value"):
    return _b_add(a, _b_neg(b), field)


def _b_sum(items, field):
    items = list(items)
    val = _sum(field, (item.val for item in items))
    rnd = _TINY if (val == 0.0 and any(item.val for item in items)) else _rnd(val)
    lo_err = _up(math.fsum([*(item.lo_err for item in items), rnd]))
    hi_err = _up(math.fsum([*(item.hi_err for item in items), rnd]))
    return _Bound(val, _number(lo_err, field), _number(hi_err, field))


def _b_mul(a, b, field="value"):
    val = _number(a.val * b.val, field)
    av, bv = a.val, b.val
    rnd = _TINY if (val == 0.0 and av != 0.0 and bv != 0.0) else _rnd(val)
    if not (a.lo_err or a.hi_err or b.lo_err or b.hi_err):
        return _Bound(val, rnd, rnd)
    lo_d = hi_d = 0.0
    for da in (-a.lo_err, a.hi_err):
        for db in (-b.lo_err, b.hi_err):
            if da == 0.0 and db == 0.0:
                continue
            t1, t2, t3 = av * db, bv * da, da * db
            s = math.fsum((t1, t2, t3))
            margin = _up(math.fsum((_rnd(t1), _rnd(t2), _rnd(t3), _rnd(s))))
            lo_d = min(lo_d, _down(s - margin))
            hi_d = max(hi_d, _up(s + margin))
    lo_err = _up(max(0.0, -lo_d) + rnd)
    hi_err = _up(max(0.0, hi_d) + rnd)
    return _Bound(val, _number(lo_err, field), _number(hi_err, field))


def _b_div(a, b, field="value"):
    b_lo, b_hi = b.lo, b.hi
    if b_lo <= 0.0 <= b_hi:
        raise ValueError(f"{field}: divisor interval contains zero")
    val = _number(a.val / b.val, field)
    rnd = _TINY if (val == 0.0 and a.val != 0.0) else _rnd(val)
    if not (a.lo_err or a.hi_err or b.lo_err or b.hi_err):
        return _Bound(val, rnd, rnd)
    lo_d = hi_d = 0.0
    for da in (-a.lo_err, a.hi_err):
        for db in (-b.lo_err, b.hi_err):
            if da == 0.0 and db == 0.0:
                continue
            denom = b.val + db
            denom_lo = max(_TINY, _down(abs(denom)))
            p = val * db
            num = da - p
            q = num / denom
            extra = rnd * abs(b.val / denom_lo)
            margin = _up(math.fsum(((_rnd(p) + _rnd(num)) / denom_lo, _rnd(q), extra * 1.0001)))
            lo_d = min(lo_d, _down(q - margin))
            hi_d = max(hi_d, _up(q + margin))
    lo_err = _up(max(0.0, -lo_d) + rnd)
    hi_err = _up(max(0.0, hi_d) + rnd)
    return _Bound(val, _number(lo_err, field), _number(hi_err, field))


def _b_abs(a):
    val = abs(a.val)
    a_lo, a_hi = a.lo, a.hi
    if a_lo >= 0.0:
        return _Bound(val, a.lo_err, a.hi_err)
    if a_hi <= 0.0:
        return _Bound(val, a.hi_err, a.lo_err)
    hi_err = _up(max(-a_lo, a_hi) - val)
    return _Bound(val, val, hi_err)


def _b_hypot(items, field):
    items = list(items)
    val = _number(math.hypot(*(item.val for item in items)), field)
    err_r = _up(math.hypot(*(max(item.lo_err, item.hi_err) for item in items)))
    err_r = _up(err_r + 2 * _rnd(err_r))
    rnd = math.ulp(val) if val else _TINY
    if not any(item.lo_err or item.hi_err for item in items):
        return _Bound(val, min(val, rnd), rnd)
    err = _up(err_r + rnd)
    return _Bound(val, min(val, _number(err, field)), _number(err, field))


def _unit_b(v, field, *, degenerate=False):
    length = _b_hypot(v, field)
    if length.lo <= 0.0:
        label = "degenerate direction" if degenerate else "expected a positive number"
        raise ValueError(f"{field}: {label}")
    val_vec = tuple(item.val / length.val for item in v)
    if not any(item.lo_err or item.hi_err for item in v):
        return tuple(_Bound(x, 2 * _rnd(x), 2 * _rnd(x)) for x in val_vec)
    los = [item.lo for item in v]
    his = [item.hi for item in v]
    m_abs = [0.0 if lo <= 0.0 <= hi else min(abs(lo), abs(hi)) for lo, hi in zip(los, his)]
    M_abs = [max(abs(lo), abs(hi)) for lo, hi in zip(los, his)]
    out = []
    for i in range(3):
        other_m = max(0.0, _down(math.hypot(*(m_abs[j] for j in range(3) if j != i))))
        other_M = _up(math.hypot(*(M_abs[j] for j in range(3) if j != i)))
        x_lo = los[i]
        if x_lo > 0.0:
            denom = _up(math.hypot(x_lo, other_M))
            u_lo = max(0.0, _down(x_lo / denom))
        elif x_lo == 0.0:
            u_lo = 0.0
        else:
            denom = _down(math.hypot(x_lo, other_m))
            u_lo = max(-1.0, _down(x_lo / denom)) if denom else -1.0
        x_hi = his[i]
        if x_hi < 0.0:
            denom = _up(math.hypot(x_hi, other_M))
            u_hi = min(0.0, _up(x_hi / denom))
        elif x_hi == 0.0:
            u_hi = 0.0
        else:
            denom = _down(math.hypot(x_hi, other_m))
            u_hi = min(1.0, _up(x_hi / denom)) if denom else 1.0
        x = max(-1.0, min(1.0, val_vec[i]))
        lo_err = _up(max(0.0, x - u_lo) + 2 * _rnd(x))
        hi_err = _up(max(0.0, u_hi - x) + 2 * _rnd(x))
        out.append(_Bound(x, lo_err, hi_err))
    return tuple(out)


def _sub_b(a, b, field="value"):
    return tuple(_b_sub(x, y, field) for x, y in zip(a, b))


def _dot_b(a, b, field="value"):
    return _b_sum((_b_mul(x, y, field) for x, y in zip(a, b)), field)


def _cross_b(a, b, field="value"):
    x, y, z = a
    u, v, w = b
    return (
        _b_sub(_b_mul(y, w, field), _b_mul(z, v, field), field),
        _b_sub(_b_mul(z, u, field), _b_mul(x, w, field), field),
        _b_sub(_b_mul(x, v, field), _b_mul(y, u, field), field),
    )


def _ref(value, collection, field):
    if _name(value, field) not in collection:
        raise ValueError(f"{field}: unknown reference {value!r}")
    return value


def _clip(value, field):
    if type(value) is int and value >= 0:
        return value
    return _name(value, field)


def _pose_clip(pose, field):
    clip = _clip(pose["clip"], f"{field}.clip")
    if "animation" in pose:
        animation = pose["animation"]
        if type(animation) is not int or animation < 0:
            raise ValueError(f"{field}.animation: expected a nonnegative index")
        if type(clip) is int and clip != animation:
            raise ValueError(f"{field}.animation: disagrees with clip {clip}")
        return animation, clip
    return (clip if type(clip) is int else None), clip


def _track(track, field, timeline, points, clip_animations, pose_bindings, coordinates):
    """Join a sampler record by identity. Missing times or vertices stay absent."""
    if __package__:
        from .pose_samples import SCHEMA as pose_schema
    else:
        from pose_samples import SCHEMA as pose_schema

    _fields(track, field, ("record", "vertices"))
    names = _map(track["vertices"], f"{field}.vertices")
    by_id = {}
    for name, index in names.items():
        if type(index) is not int or index < 0:
            raise ValueError(f"{field}.vertices.{name}: expected a nonnegative index")
        by_id.setdefault(index, []).append(name)
    field += ".record"
    record = track["record"]
    metadata = ("animation", "node", "mesh", "primitive", "position_accessor")
    _fields(record, field, ("schema", "up_axis", "clip", "samples", *metadata), ("instance",))
    if record["schema"] != pose_schema:
        raise ValueError(f"{field}.schema: expected {pose_schema}")
    if record["up_axis"] != "Y":
        raise ValueError(f"{field}.up_axis: expected Y")
    for key in (*metadata, "instance"):
        index = record.get(key, 0)
        if type(index) is not int or index < 0:
            raise ValueError(f"{field}.{key}: expected a nonnegative index")
    animation, clip = _pose_clip(record, field)
    source = (record["node"], record["mesh"], record["primitive"],
              record["position_accessor"], record.get("instance"))
    if not isinstance(record["samples"], list) or not record["samples"]:
        raise ValueError(f"{field}.samples: expected a nonempty array")
    for i, row in enumerate(record["samples"]):
        here = f"{field}.samples[{i}]"
        _fields(row, here, ("time_s", "points"))
        t = _number(row["time_s"], f"{here}.time_s", low=0)
        if ((animation, clip), t) in timeline:
            pose_id = timeline[(animation, clip), t]
        elif type(clip) is str and ((None, clip), t) in timeline:
            if clip in clip_animations and clip_animations[clip] != animation:
                raise ValueError(
                    f"{field}.animation: ambiguous clip {clip!r} mixes animations "
                    f"{clip_animations[clip]} and {animation}"
                )
            clip_animations[clip] = animation
            pose_id = timeline[(None, clip), t]
        else:
            raise ValueError(
                f"{here}.time_s: no pose for clip {clip!r} (animation {animation}) at {t}s"
            )
        frame = points[pose_id]
        if not isinstance(row["points"], list) or not row["points"]:
            raise ValueError(f"{here}.points: expected a nonempty array")
        by_vertex = set()
        for j, item in enumerate(row["points"]):
            label = f"{here}.points[{j}]"
            _fields(item, label, ("vertex", "world_m"))
            index = item["vertex"]
            if type(index) is not int or index < 0 or index in by_vertex:
                raise ValueError(f"{label}.vertex: expected a unique nonnegative index")
            point = _vector(item["world_m"], f"{label}.world_m")
            if coordinates.setdefault((pose_id, source, index), point) != point:
                raise ValueError(f"{label}.world_m: inconsistent coordinates for vertex {index}")
            by_vertex.add(index)
            if index in by_id:
                bound = pose_bindings[pose_id].setdefault((source, index), set())
                for name in by_id[index]:
                    bound.add(name)
                    if name in frame:
                        raise ValueError(f"{here}.points: duplicate point {name!r}")
                    frame[name] = point


def _inputs(data):
    _fields(data, "input", ("schema", "offsets_m", "regions", "pairs", "loads", "poses"),
            ("samples", "tracks", "mount"))
    if data["schema"] != SCHEMA:
        raise ValueError(f"schema: expected {SCHEMA}")
    if "samples" not in data and "tracks" not in data:
        raise ValueError("input: missing samples or tracks")
    if "mount" in data:
        _fields(data["mount"], "mount", ("origin", "x", "xy"))
        for axis, point in data["mount"].items():
            _name(point, f"mount.{axis}")
    offsets = {k: _vector(v, f"offsets_m.{k}")
               for k, v in _map(data["offsets_m"], "offsets_m").items()}
    poses = _map(data["poses"], "poses")
    timeline = {}
    clip_modes = {}
    for key, pose in poses.items():
        field = f"poses.{key}"
        _fields(pose, field, ("clip", "time_s"), ("animation",))
        clip_id = _pose_clip(pose, field)
        animation, clip = clip_id
        if type(clip) is str:
            has_anim = animation is not None
            if clip in clip_modes and clip_modes[clip] != has_anim:
                raise ValueError(
                    f"{field}.animation: inconsistent animation identity for clip {clip!r}"
                )
            clip_modes[clip] = has_anim
        t = _number(pose["time_s"], f"{field}.time_s", low=0)
        if (clip_id, t) in timeline:
            raise ValueError(f"{field}.time_s: duplicate time in clip {clip!r}")
        timeline[clip_id, t] = key

    regions = _map(data["regions"], "regions")
    pairs = _map(data["pairs"], "pairs")
    _check_regions(regions)
    _check_pairs(pairs, regions, poses)
    _check_loads(_map(data["loads"], "loads"), pairs, regions, poses)
    return offsets, _points(data, poses, timeline)


def _check_regions(regions):
    for name, region in regions.items():
        field = f"regions.{name}"
        kind = _map(region, field, empty=True).get("kind")
        if kind == "box":
            _fields(region, field, ("kind", "center", "half_m"))
            _name(region["center"], f"{field}.center")
            _vector(region["half_m"], f"{field}.half_m", positive=True)
        elif kind == "recorded" and len(region) == 1:
            continue
        elif kind in ("plane", "recorded"):
            axis = "outward" if "outward" in region else "normal"
            _fields(region, field, ("kind", "origin", axis))
            _name(region["origin"], f"{field}.origin")
            if axis == "normal":
                _unit_b(_b_vec(_vector(region[axis], f"{field}.normal")), f"{field}.normal")
            else:
                _name(region[axis], f"{field}.outward")
        else:
            raise ValueError(f"{field}.kind: expected plane, box or recorded")


def _check_pairs(pairs, regions, poses):
    for name, pair in pairs.items():
        field = f"pairs.{name}"
        _fields(pair, field, ("region", "min_mm"), ("poses", "probes", *BEARING))
        region = regions[_ref(pair["region"], regions, f"{field}.region")]
        low = _number(pair["min_mm"], f"{field}.min_mm")
        if any(k in pair for k in BEARING):
            high = _number(pair.get("max_mm"), f"{field}.max_mm", low=low)
            contact = _number(pair.get("contact_mm"), f"{field}.contact_mm", low=0)
            if contact > high:
                raise ValueError(f"{field}.contact_mm: exceeds max_mm")
            _number(pair.get("min_area_mm2"), f"{field}.min_area_mm2", positive=True)
        if region["kind"] == "recorded":
            if "probes" in pair:
                raise ValueError(f"{field}.probes: incompatible with recorded region")
        else:
            for probe, area in _map(pair.get("probes"), f"{field}.probes").items():
                _number(area, f"{field}.probes.{probe}", low=0)
        if "poses" in pair:
            ids = pair["poses"]
            if not isinstance(ids, list) or not ids:
                raise ValueError(f"{field}.poses: expected a nonempty array")
            for key in ids:
                _ref(key, poses, f"{field}.poses")
            if len(set(ids)) != len(ids):
                raise ValueError(f"{field}.poses: duplicate pose")


def _check_loads(loads, pairs, regions, poses):
    for name, load in loads.items():
        field = f"loads.{name}"
        _fields(load, field, ("pair", "mode", "anchor", "balance", "mass_kg", "max_torque_nm"))
        pair = pairs[_ref(load["pair"], pairs, f"{field}.pair")]
        if set(pair.get("poses", poses)) != poses.keys():
            raise ValueError(f"{field}.pair: load support required at every pose")
        _number(load["mass_kg"], f"{field}.mass_kg", positive=True)
        _number(load["max_torque_nm"], f"{field}.max_torque_nm", low=0)
        for attr in ("balance", "anchor"):
            _name(load[attr], f"{field}.{attr}")
        if load["mode"] in ("press", "either"):
            if "max_mm" not in pair or "origin" not in regions[pair["region"]]:
                raise ValueError(f"{field}.pair: press requires a bearing with origin and normal")
        elif load["mode"] != "hang":
            raise ValueError(f"{field}.mode: expected hang, press or either")


def _in_contact_band(low, high, contact):
    bound = contact.hi
    return low.lo <= bound and high.hi >= -bound


def _points(data, poses, timeline):
    points = {key: {} for key in poses}
    for key, sample in _map(data.get("samples", {}), "samples", empty=True).items():
        field = f"samples.{key}"
        _ref(key, poses, field)
        _fields(sample, field, (), ("points_m", "measurements"))
        values = _map(sample.get("points_m", {}), f"{field}.points_m", empty=True)
        points[key] = {k: _vector(v, f"{field}.points_m.{k}") for k, v in values.items()}
        rows = _map(sample.get("measurements", {}), f"{field}.measurements", empty=True)
        for name, row in rows.items():
            label = f"{field}.measurements.{name}"
            pair = data["pairs"][_ref(name, data["pairs"], label)]
            recorded = data["regions"][pair["region"]]["kind"] == "recorded"
            if not recorded or key not in pair.get("poses", poses):
                raise ValueError(f"{label}: unexpected measurement")
            bearing = "max_mm" in pair
            required = ("min_mm", "max_mm", "area_mm2") if bearing else ("min_mm",)
            _fields(row, label, required, ("min_at", "max_at") if bearing else ("min_at",))
            low = _number(row["min_mm"], f"{label}.min_mm")
            if bearing:
                high = _number(row["max_mm"], f"{label}.max_mm", low=low)
                area = _number(row["area_mm2"], f"{label}.area_mm2", low=0)
                contact = pair["contact_mm"]
                if area > 0 and not _in_contact_band(
                    _Bound.from_input(low), _Bound.from_input(high), _Bound.from_input(contact)
                ):
                    raise ValueError(
                        f"{label}.area_mm2: positive area with distance [{low}, {high}] "
                        f"outside contact band [-{contact}, {contact}]"
                    )
            for attr in ("min_at", "max_at"):
                if attr in row:
                    _name(row[attr], f"{label}.{attr}")
    tracks = data.get("tracks", [])
    if not isinstance(tracks, list):
        raise ValueError("tracks: expected an array")
    clip_animations = {}
    pose_bindings = {key: {} for key in poses}
    coordinates = {}
    for i, track in enumerate(tracks):
        _track(track, f"tracks[{i}]", timeline, points, clip_animations, pose_bindings, coordinates)
    # Aliases are fine unless two of them would claim area in the same pair.
    for name, pair in data["pairs"].items():
        positive = {probe for probe, area in pair.get("probes", {}).items() if area > 0}
        if len(positive) < 2:
            continue
        for pose in pair.get("poses", poses):
            for (_, vertex), aliases in pose_bindings[pose].items():
                shared = positive.intersection(aliases)
                if len(shared) > 1:
                    raise ValueError(
                        f"pairs.{name}.probes: duplicate positive-area binding to "
                        f"tracked vertex {vertex} ({sorted(shared)})"
                    )
    return points


def _shift(data, frame, offset, field):
    """Resolve an offset into world coordinates with per-component error bounds."""
    offset_b = _b_vec(offset)
    if "mount" in data:
        mount = data["mount"]
        origin_raw = frame[mount["origin"]]
        x_raw, xy_raw = frame[mount["x"]], frame[mount["xy"]]
        origin = _b_vec(origin_raw)
        x_pt, xy_pt = _b_vec(x_raw), _b_vec(xy_raw)
        vx = _sub_b(x_pt, origin, field + ".mount.x")
        x = _unit_b(vx, field + ".mount.x", degenerate=True)
        vxy = _sub_b(xy_pt, origin, field + ".mount.xy")
        xy_len_b = _b_hypot(vxy, field + ".mount.xy")
        if xy_len_b.lo <= 0.0:
            raise ValueError(f"{field}.mount.xy: expected a positive number")
        z = _unit_b(_cross_b(x, vxy, field + ".mount.xy"), field + ".mount.xy", degenerate=True)
        y = _cross_b(z, x, field + ".mount.xy")
        offset_b = tuple(_dot_b(row, offset_b, field + ".mount") for row in zip(x, y, z))
    return offset_b


def _place(frame, shift, moving, field):
    """Move gear probes and balance points together, leaving the supports fixed."""
    if not any(shift):
        return frame
    placed = frame.copy()
    for name in sorted(moving.intersection(frame)):
        placed[name] = tuple(_number(p + d, f"{field}.{name}") for p, d in zip(frame[name], shift))
    return placed


def _movement(poses, points):
    clips = {}
    for key, pose in poses.items():
        clips.setdefault(_pose_clip(pose, f"poses.{key}"), []).append((pose["time_s"], key))
    best = None
    for frames in clips.values():
        frames.sort()
        for (_, a), (_, b) in zip(frames, frames[1:]):
            for name in sorted(points[a].keys() & points[b].keys()):
                distance = math.dist(points[a][name], points[b][name]) * 1000
                _number(distance, f"samples.{b}.points_m.{name}.movement_mm")
                if best is None or distance > best["mm"]:
                    best = {"mm": distance, "point": name, "from": a, "to": b,
                            "clip": poses[a]["clip"], "from_s": poses[a]["time_s"],
                            "to_s": poses[b]["time_s"]}
                    if "animation" in poses[a]:
                        best["animation"] = poses[a]["animation"]
    return best


def _normal(region, points, field):
    if "outward" in region:
        o_raw, w_raw = points[region["origin"]], points[region["outward"]]
        return _unit_b(_sub_b(_b_vec(w_raw), _b_vec(o_raw), field), field, degenerate=True)
    return _unit_b(_b_vec(region["normal"]), field)


def _local_offset(point, origin, shift, field):
    """Return a displacement vector with per-axis error bounds."""
    return tuple(
        _b_add(_b_sub(p, o, field), d, field)
        for p, o, d in zip(point, origin, shift)
    )


def _box_signed(s0, s1, s2):
    nearest = max(s0, s1, s2)
    if nearest <= 0.0:
        return nearest
    return math.hypot(max(0.0, s0), max(0.0, s1), max(0.0, s2))


def _measure(pair, region, points, shift, field):
    """Signed distance to a local tangent plane or the full exterior/interior of a box."""
    if region["kind"] == "plane":
        ref = _b_vec(points[region["origin"]])
        normal = _normal(region, points, field + ".normal")

        def signed(rel, label):
            return _dot_b(rel, normal, label)
    else:
        ref = _b_vec(points[region["center"]])
        half = _b_vec(region["half_m"])

        def signed(rel, label):
            sides = [_b_sub(_b_abs(x), h, label) for x, h in zip(rel, half)]
            val = _number(_box_signed(*(s.val for s in sides)), label)
            s_lo = [s.lo for s in sides]
            s_hi = [s.hi for s in sides]
            d_lo = _down(_box_signed(*s_lo))
            if max(s_lo) > 0.0:
                d_lo = _down(d_lo)
            d_hi = _up(_box_signed(*s_hi))
            if max(s_hi) > 0.0:
                d_hi = _up(d_hi)
            rnd = math.ulp(val) if val else _TINY
            lo_err = _up(max(0.0, val - d_lo) + rnd)
            hi_err = _up(max(0.0, d_hi - val) + rnd)
            return _Bound(val, _number(lo_err, label), _number(hi_err, label))

    gaps, gap_bounds, cells = {}, {}, []
    contact_b = _Bound.from_input(pair["contact_mm"]) if "contact_mm" in pair else None
    for name, area in sorted(pair["probes"].items()):
        point = points[name]
        label = f"{field}.probes.{name}"
        relative = _local_offset(_b_vec(point), ref, shift, label)
        distance = signed(relative, label)
        gap_b = _b_mul(distance, _MM_PER_M_B, label)
        gap = gaps[name] = _number(gap_b.val, label)
        gap_bounds[name] = gap_b
        if area and contact_b is not None and _in_contact_band(gap_b, gap_b, contact_b):
            cells.append((point, _Bound.from_input(area)))
    near = min(gaps, key=gaps.get)
    row = {"min_mm": gaps[near], "min_at": near}
    min_b = _Bound.from_input(pair["min_mm"])
    min_excess = max(min_b.lo - gb.hi for gb in gap_bounds.values())
    checks = [("min_mm", min_excess > 0.0,
               min_excess if min_excess > 0.0 else min(pair["min_mm"] - gaps[near], 0.0))]
    if "max_mm" in pair:
        far = max(gaps, key=gaps.get)
        area_b = _b_sum((a for _, a in cells), f"{field}.area_mm2") if cells else _ZERO_B
        row.update(max_mm=gaps[far], max_at=far, area_mm2=area_b.val)
        max_b = _Bound.from_input(pair["max_mm"])
        max_excess = max(gb.lo - max_b.hi for gb in gap_bounds.values())
        checks.append(("max_mm", max_excess > 0.0,
                       max_excess if max_excess > 0.0 else min(gaps[far] - pair["max_mm"], 0.0)))
        area_bounds = (area_b, _Bound.from_input(pair["min_area_mm2"]))
    else:
        area_bounds = None
    return row, cells, checks, area_bounds


def _gravity(load, points, shift, region, row, cells, field):
    anchor = _b_vec(points[load["anchor"]])
    balance = _b_vec(points[load["balance"]])
    lever = _local_offset(balance, anchor, shift, field + ".balance")
    mass_b = _Bound.from_input(load["mass_kg"])
    weight = _b_mul(mass_b, _G_B, field + ".mass_kg")
    if weight.val <= 0:
        raise ValueError(f"{field}.mass_kg: expected a positive number")
    torque = _cross_b(lever, (_ZERO_B, _b_neg(weight), _ZERO_B), field + ".torque_nm")
    magnitude = _b_hypot(torque, field + ".torque_nm")
    max_torque = _Bound.from_input(load["max_torque_nm"])
    below = lever[1].hi < 0.0
    mode = load["mode"]
    if mode == "either":
        mode = "hang" if below and magnitude.lo <= max_torque.hi else "press"
    residual = torque
    reaction = 0.0
    reason = None
    if mode == "hang":
        if not below:
            reason = "not_below_anchor"
    else:
        normal = _normal(region, points, field + ".normal")
        if not row["area_mm2"]:
            reason = "no_contact"
        else:
            label = field + ".moment_arm"
            if region["kind"] == "recorded":
                support = _b_vec(points[region["origin"]])
                contact_offset = _local_offset(support, anchor, _ZERO_BVEC, label)
            else:
                # Compute the centroid relative to the anchor before weighting.
                rel_cells = [(_local_offset(_b_vec(p), anchor, shift, label), a)
                             for p, a in cells]
                area_sum = _b_sum((a for _, a in rel_cells), label)
                contact_offset = tuple(
                    _b_div(_b_sum((_b_mul(d[i], a, label) for d, a in rel_cells), label),
                           area_sum, label)
                    for i in range(3)
                )
            # Minimize |torque + force * arm| with a compressive reaction only.
            arm = _cross_b(contact_offset, normal, label)
            arm_length = _b_hypot(arm, label)
            if arm_length.lo > 0.0:
                pull = _b_neg(_dot_b(torque, arm, field + ".reaction_n"))
                length2 = _dot_b(arm, arm, label)
                if pull.lo > 0.0 and length2.lo > 0.0:
                    reaction = _number(pull.val / length2.val, field + ".reaction_n")
                    if reaction:
                        a_hat = _unit_b(arm, label)
                        proj = _dot_b(torque, a_hat, field + ".residual_nm")
                        residual = tuple(
                            _b_sub(t, _b_mul(proj, u, field + ".residual_nm"),
                                   field + ".residual_nm")
                            for t, u in zip(torque, a_hat)
                        )
            if not reaction:
                reason = "no_inward_pull"
    moment = _b_hypot(residual, field + ".residual_nm")
    if moment.lo > max_torque.hi and reason is None:
        reason = "excess_torque"
    return {"mode": mode, "weight_n": weight.val, "torque_nm": magnitude.val,
            "reaction_n": reaction, "residual_nm": moment.val,
            "max_torque_nm": load["max_torque_nm"], "reason": reason}


def _candidate(data, points, name, offset):
    rows, gravity, missing = [], [], []
    moving = {p for pair in data["pairs"].values() for p in pair.get("probes", {})}
    moving.update(load["balance"] for load in data["loads"].values())
    placed = {}
    # Rank like quantities together. Report a distance failure first, then
    # area shortage, then gravity. Retain every check, even when one fails.
    findings = []
    peak = 0.0
    for pose, frame in points.items():
        try:
            shift_b = _shift(data, frame, offset, f"samples.{pose}")
            shift_mid = tuple(b.val for b in shift_b)
            placed[pose] = _place(frame, shift_mid, moving, f"samples.{pose}")
        except KeyError as error:
            placed[pose] = {}
            for label, pair in data["pairs"].items():
                if pose in pair.get("poses", points):
                    missing.append({"pose": pose, "pair": label,
                                    "field": f"samples.{pose}.points_m.{error.args[0]}"})
            continue
        measured = data.get("samples", {}).get(pose, {}).get("measurements", {})
        for label, pair in data["pairs"].items():
            if "poses" in pair and pose not in pair["poses"]:
                continue
            region = data["regions"][pair["region"]]
            field = f"offsets_m.{name}.samples.{pose}.{label}"
            where = {"pose": pose, "pair": label}
            if region["kind"] == "recorded":
                if any(offset) or label not in measured:
                    missing.append(dict(where, field=f"samples.{pose}.measurements.{label}",
                                        reason="unmeasured offset" if any(offset) else "absent"))
                    continue
                row, cells = measured[label], []
                min_b = _Bound.from_input(pair["min_mm"])
                row_min_b = _Bound.from_input(row["min_mm"])
                min_ex = min_b.lo - row_min_b.hi
                checks = [("min_mm", min_ex > 0.0,
                           min_ex if min_ex > 0.0 else min(pair["min_mm"] - row["min_mm"], 0.0))]
                if "max_mm" in pair:
                    max_b = _Bound.from_input(pair["max_mm"])
                    row_max_b = _Bound.from_input(row["max_mm"])
                    max_ex = row_max_b.lo - max_b.hi
                    checks.append(("max_mm", max_ex > 0.0,
                                   max_ex if max_ex > 0.0 else min(row["max_mm"] - pair["max_mm"], 0.0)))
                    area_bounds = (_Bound.from_input(row["area_mm2"]),
                                   _Bound.from_input(pair["min_area_mm2"]))
                else:
                    area_bounds = None
            else:
                try:
                    row, cells, checks, area_bounds = _measure(
                        pair, region, frame, shift_b, field
                    )
                except KeyError as error:
                    missing.append(dict(where, field=f"samples.{pose}.points_m.{error.args[0]}"))
                    continue

            violations = []
            if area_bounds is not None:
                area_b, min_area_b = area_bounds
                peak = max(peak, abs(row["min_mm"]), abs(row["max_mm"]))
                shortage = min_area_b.lo - area_b.hi
                if shortage > 0.0:
                    violations.append("min_area_mm2")
                    findings.append((2, shortage, dict(where, **row, rule="min_area_mm2",
                                                       limit=pair["min_area_mm2"])))
            for rule, violated, excess in checks:
                _number(excess, field + "." + rule)
                if violated:
                    violations.append(rule)
                finding = dict(where, **row, rule=rule, limit=pair[rule])
                findings.append((3 if violated else 0, excess, finding))
            rows.append(dict(where, **row, violations=violations))
            for key, load in data["loads"].items():
                if load["pair"] != label:
                    continue
                try:
                    result = _gravity(load, frame, shift_b, region, row, cells,
                                      field + "." + key)
                except KeyError as error:
                    missing.append(dict(where, load=key,
                                        field=f"samples.{pose}.points_m.{error.args[0]}"))
                    continue
                check = dict(where, load=key, **result)
                gravity.append(check)
                if check["reason"]:
                    excess = check["residual_nm"] - load["max_torque_nm"]
                    findings.append((1, excess, dict(check, rule="gravity")))

    status = "unknown"
    if missing:
        worst = dict(missing[0], rule="missing")
        rank = (1, len(missing))
    else:
        priority, excess, worst = max(findings, key=lambda item: item[:2])
        status = "blocked" if priority else "feasible"
        rank = (2, priority, excess) if priority else (0, peak, excess)
    shift = [_number(x * 1000, f"offsets_m.{name}") for x in offset]
    return (*rank, math.hypot(*offset), name), {
        "name": name, "offset_mm": shift, "status": status,
        "worst": dict(worst, **data["poses"][worst["pose"]]),
        "largest_step": _movement(data["poses"], placed),
        "measurements": rows, "gravity": gravity, "missing": missing,
    }


def fit_matrix(data):
    """Return JSON-ready diagnostics. Missing coverage never qualifies an offset."""
    offsets, points = _inputs(data)
    ranked = [_candidate(data, points, name, shift) for name, shift in sorted(offsets.items())]
    _, chosen = min(ranked, key=lambda item: item[0])
    feasible = chosen["status"] == "feasible"
    return {
        "schema": "fit_result.v1", "coverage": COVERAGE,
        "largest_step": chosen["largest_step"],
        "status": chosen["status"], "best": chosen["name"] if feasible else None,
        "best_offset_mm": chosen["offset_mm"] if feasible else None,
        "worst": dict(chosen["worst"], candidate=chosen["name"]),
        "candidates": [row for _, row in ranked],
    }


def _unique(fields):
    result = {}
    for key, value in fields:
        if key in result:
            raise ValueError(f"duplicate JSON field {key!r}")
        result[key] = value
    return result


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", help="fit_matrix.v1 JSON file or -")
    args = parser.parse_args(argv)
    try:
        raw = sys.stdin.read() if args.input == "-" else Path(args.input).read_text("utf-8")
        result = fit_matrix(json.loads(raw, object_pairs_hook=_unique))
        print(json.dumps(result, allow_nan=False, sort_keys=True, indent=2))
    except (OSError, ValueError, RecursionError) as error:
        parser.error(str(error))
    return 0 if result["status"] == "feasible" else 1


if __name__ == "__main__":
    sys.exit(main())
