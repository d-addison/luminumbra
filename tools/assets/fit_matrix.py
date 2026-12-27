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
ROUNDOFF = 1e-12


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


def _unit(v, field, *, scale=0.0):
    length = _number(math.hypot(*v), field, positive=True)
    if scale and length <= ROUNDOFF * scale:
        raise ValueError(f"{field}: degenerate direction")
    return tuple(x / length for x in v)


def _sub(a, b):
    return tuple(x - y for x, y in zip(a, b))


def _dot(a, b):
    return sum(x * y for x, y in zip(a, b))


def _cross(a, b):
    x, y, z = a
    u, v, w = b
    return y * w - z * v, z * u - x * w, x * v - y * u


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
    for name, index in names.items():
        if type(index) is not int or index < 0:
            raise ValueError(f"{field}.vertices.{name}: expected a nonnegative index")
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
        by_vertex = {}
        for j, item in enumerate(row["points"]):
            label = f"{here}.points[{j}]"
            _fields(item, label, ("vertex", "world_m"))
            index = item["vertex"]
            if type(index) is not int or index < 0 or index in by_vertex:
                raise ValueError(f"{label}.vertex: expected a unique nonnegative index")
            point = _vector(item["world_m"], f"{label}.world_m")
            if coordinates.setdefault((pose_id, source, index), point) != point:
                raise ValueError(f"{label}.world_m: inconsistent coordinates for vertex {index}")
            by_vertex[index] = point
        for name, index in names.items():
            pose_bindings[pose_id].setdefault((source, index), set()).add(name)
            if index in by_vertex:
                if name in frame:
                    raise ValueError(f"{here}.points: duplicate point {name!r}")
                frame[name] = by_vertex[index]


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
                _unit(_vector(region[axis], f"{field}.normal"), f"{field}.normal")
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


def _in_contact_band(low, high, contact, error=0.0):
    tol = error + math.ulp(contact)
    return low <= contact + tol and high >= -contact - tol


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
                if area > 0 and not _in_contact_band(low, high, contact):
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
    """Resolve an offset into world coordinates for this pose."""
    if "mount" in data:
        mount = data["mount"]
        origin = frame[mount["origin"]]
        x_pt, xy_pt = frame[mount["x"]], frame[mount["xy"]]
        vx = _sub(x_pt, origin)
        x_scale = max(math.hypot(*origin), math.hypot(*x_pt))
        x = _unit(vx, field + ".mount.x", scale=x_scale)
        vxy = _sub(xy_pt, origin)
        xy_len = _number(math.hypot(*vxy), field + ".mount.xy", positive=True)
        x_len = math.hypot(*vx)
        xy_scale = max(math.hypot(*origin), math.hypot(*xy_pt), xy_len)
        z_scale = max(xy_scale, xy_len * (x_scale / x_len))
        z = _unit(_cross(x, vxy), field + ".mount.xy", scale=z_scale)
        offset = tuple(_dot(row, offset) for row in zip(x, _cross(z, x), z))
    return offset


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
        origin, outward = points[region["origin"]], points[region["outward"]]
        return _unit(_sub(outward, origin), field,
                     scale=max(math.hypot(*origin), math.hypot(*outward)))
    return _unit(region["normal"], field)


def _local_offset(point, origin, shift, field):
    """Return a displacement and its rounding allowance along each axis."""
    relative = tuple(_sum(field, (p, -o, d)) for p, o, d in zip(point, origin, shift))
    # Allow for rounding the two world coordinates and the translated sum.
    errors = tuple(
        (math.ulp(p) + math.ulp(o)) / 2 + math.ulp(d) + math.ulp(x)
        for p, o, d, x in zip(point, origin, shift, relative)
    )
    return relative, errors


def _measure(pair, region, points, shift, field):
    """Signed distance to a local tangent plane or the full exterior/interior of a box."""
    if region["kind"] == "plane":
        ref = points[region["origin"]]
        normal = _normal(region, points, field + ".normal")

        def signed(rel, errors, label):
            # Only uncertainty along the normal affects separation. Account
            # for rounding the unit normal, products and final sum as well.
            distance = _sum(label, (x * n for x, n in zip(rel, normal)))
            error = sum(e * abs(n) + 4 * math.ulp(x * n)
                        for x, n, e in zip(rel, normal, errors))
            return distance, error + math.ulp(distance)
    else:
        ref = points[region["center"]]

        def signed(rel, errors, label):
            sides = [abs(x) - h for x, h in zip(rel, region["half_m"])]
            bounds = [e + math.ulp(d) for e, d in zip(errors, sides)]
            nearest = max(range(3), key=sides.__getitem__)
            if sides[nearest] <= 0:
                return sides[nearest], bounds[nearest]
            distance = math.hypot(*(max(0, d) for d in sides))
            error = math.hypot(*(e for d, e in zip(sides, bounds) if d > 0))
            return distance, error + math.ulp(distance)

    gaps, tolerances, cells = {}, {}, []
    for name, area in sorted(pair["probes"].items()):
        point = points[name]
        label = f"{field}.probes.{name}"
        relative, errors = _local_offset(point, ref, shift, label)
        distance, error = signed(relative, errors, label)
        gap = gaps[name] = _number(distance * 1000, label)
        tol = tolerances[name] = _number(error * 1000 + math.ulp(gap), label)
        if area and "contact_mm" in pair and _in_contact_band(gap, gap, pair["contact_mm"], tol):
            cells.append((point, area))
    near = min(gaps, key=gaps.get)
    row = {"min_mm": gaps[near], "min_at": near}
    limits = {"min_mm": tolerances[near]}
    if "max_mm" in pair:
        far = max(gaps, key=gaps.get)
        area = _sum(f"{field}.area_mm2", (a for _, a in cells))
        row.update(max_mm=gaps[far], max_at=far, area_mm2=area)
        limits["max_mm"] = tolerances[far]
    return row, cells, limits


def _gravity(load, points, shift, region, row, cells, field):
    anchor = points[load["anchor"]]
    balance = points[load["balance"]]
    lever, errors = _local_offset(balance, anchor, shift, field + ".balance")
    weight = _number(load["mass_kg"] * 9.80665, field + ".mass_kg", positive=True)
    torque = _cross(lever, (0, -weight, 0))
    magnitude = _number(math.hypot(*torque), field + ".torque_nm")
    # Vertical displacement determines hanging. Only X and Z create torque.
    torque_tol = _number(weight * math.hypot(errors[0], errors[2]) + 4 * math.ulp(magnitude),
                         field + ".torque_nm")
    below = lever[1] < -errors[1]
    mode = load["mode"]
    if mode == "either":
        mode = "hang" if below and magnitude - load["max_torque_nm"] <= torque_tol else "press"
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
                support = points[region["origin"]]
                contact_offset, bounds = _local_offset(support, anchor, (0, 0, 0), label)
            else:
                # Compute the centroid relative to the anchor before weighting.
                rel_cells = [(*_local_offset(p, anchor, shift, label), a) for p, a in cells]
                contact_offset = tuple(
                    _sum(label, (d[i] * a for d, _, a in rel_cells)) / row["area_mm2"]
                    for i in range(3)
                )
                bounds = tuple(max(e[i] + 3 * math.ulp(d[i]) for d, e, _ in rel_cells)
                               for i in range(3))
            # Minimize |torque + force * arm| with a compressive reaction only.
            arm = _cross(contact_offset, normal)
            arm_length = _number(math.hypot(*arm), label)
            arm_tol = math.hypot(*(
                bounds[i] * abs(normal[j]) + bounds[j] * abs(normal[i])
                + 4 * (math.ulp(contact_offset[i] * normal[j])
                       + math.ulp(contact_offset[j] * normal[i]))
                for i, j in ((1, 2), (2, 0), (0, 1))
            ))
            if arm_length > arm_tol:
                pull = _number(-_dot(torque, arm), field + ".reaction_n")
                pull_tol = _number(torque_tol * arm_length + magnitude * arm_tol, label)
                length2 = _number(_dot(arm, arm), label)
                if length2 and pull > pull_tol:
                    reaction = _number(pull / length2, field + ".reaction_n")
            if not reaction:
                reason = "no_inward_pull"
            residual = tuple(t + reaction * a for t, a in zip(torque, arm))
            torque_tol = _number(torque_tol + reaction * arm_tol, field + ".residual_nm")
    moment = _number(math.hypot(*residual), field + ".residual_nm")
    if moment - load["max_torque_nm"] > torque_tol and reason is None:
        reason = "excess_torque"
    return {"mode": mode, "weight_n": weight, "torque_nm": magnitude, "reaction_n": reaction,
            "residual_nm": moment, "max_torque_nm": load["max_torque_nm"], "reason": reason}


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
            shift = _shift(data, frame, offset, f"samples.{pose}")
            placed[pose] = _place(frame, shift, moving, f"samples.{pose}")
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
                errors = {"min_mm": 0, "max_mm": 0}
            else:
                try:
                    row, cells, errors = _measure(pair, region, frame, shift, field)
                except KeyError as error:
                    missing.append(dict(where, field=f"samples.{pose}.points_m.{error.args[0]}"))
                    continue

            violations = []
            checks = [("min_mm", pair["min_mm"] - row["min_mm"])]
            if "max_mm" in pair:
                checks.append(("max_mm", row["max_mm"] - pair["max_mm"]))
                peak = max(peak, abs(row["min_mm"]), abs(row["max_mm"]))
                shortage = pair["min_area_mm2"] - row["area_mm2"]
                area_tol = ROUNDOFF * max(pair["min_area_mm2"], row["area_mm2"])
                if shortage > area_tol:
                    violations.append("min_area_mm2")
                    findings.append((2, shortage, dict(where, **row, rule="min_area_mm2",
                                                       limit=pair["min_area_mm2"])))
            for rule, excess in checks:
                _number(excess, field + "." + rule)
                tol = errors[rule] + math.ulp(pair[rule])
                violated = excess > tol
                if violated:
                    violations.append(rule)
                finding = dict(where, **row, rule=rule, limit=pair[rule])
                findings.append((3 if violated else 0, excess if violated else min(excess, 0.0),
                                 finding))
            rows.append(dict(where, **row, violations=violations))
            for key, load in data["loads"].items():
                if load["pair"] != label:
                    continue
                try:
                    result = _gravity(load, frame, shift, region, row, cells,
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
