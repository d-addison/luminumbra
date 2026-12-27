#!/usr/bin/env python3
"""Measure a sampled hold or propose bounded finger bends. Standard library only.

Run python3 tools/assets/grip_profile.py input.json (or - for stdin). This
instantaneous sample uses the point format from pose_samples.

{
  "schema": "grip_profile.v1",
  "hold": {
    "profile": {"kind": "round", "sections": [
      {"x_m": -0.05, "radius_m": 0.02}, {"x_m": 0.05, "radius_m": 0.02}
    ]},
    "closed_s": [0, 0], "fps": 30, "limits_mm": {"pad": [0, 1]}
  },
  "hand": {
    "socket_in_wrist": {"origin_m": [0, 0.08, 0],
                        "axes": [[1,0,0], [0,1,0], [0,0,1]]},
    "pads": {"pad": [7]}
  },
  "samples": [{
    "time_s": 0,
    "socket_world": {"origin_m": [0,0,0], "axes": [[1,0,0], [0,1,0], [0,0,1]]},
    "points": [{"vertex": 7, "world_m": [0, 0.021, 0]}]
  }]
}

Frames list local +X, +Y, +Z unit directions in parent coordinates, right
handed, Y up in world. +X of the socket runs along the grip. First and last
sections bound the usable band, inclusive. For "oval" use radii_m [Y,Z] and
for "free" use outline_m [[Y,Z], ...] without a repeated closing point.
Corresponding radii or polygon vertices interpolate linearly along X. Gaps
are signed shortest distances in the section plane. Negative means inside.

Each pad measures its nearest contact (minimum signed gap over its vertices).
limits_mm gives inclusive [minimum, maximum] bounds for every named pad.
The report keeps both extrema. "worst" identifies the sample that exceeds
its bound most, or the one with least margin if all samples pass.
Supply both endpoints of closed_s and samples at least as often as fps.
Only sampled times are certified. Use "solver" in place of "samples" for
a proposal in the wrist frame. See solve_bends for the additional data.
Exit codes are 0 for pass, 1 for failed limits and 2 for invalid input.
"""

from __future__ import annotations

import argparse
from bisect import bisect_right
from dataclasses import dataclass
import json
import math
from pathlib import Path
import sys

SCHEMA = "grip_profile.v1"


def _object(value, path, fields=None):
    if not isinstance(value, dict) or not value:
        raise ValueError(f"{path}: expected a nonempty object")
    for key in value:
        if not isinstance(key, str) or not key.strip():
            raise ValueError(f"{path}: expected a nonempty field name")
        if fields is not None and key not in fields:
            raise ValueError(f"{path}.{key}: unexpected field")
    if fields is not None:
        for key in fields:
            if key not in value:
                raise ValueError(f"{path}.{key}: missing field")
    return value


def _array(value, path, size=None):
    if not isinstance(value, (list, tuple)) or not value:
        raise ValueError(f"{path}: expected a nonempty array")
    if size is not None and len(value) != size:
        raise ValueError(f"{path}: expected {size} entries")
    return value


def _number(value, path):
    if type(value) not in (int, float) or not -sys.float_info.max <= value <= sys.float_info.max:
        raise ValueError(f"{path}: expected a finite number")
    return float(value)


def _positive(value, path):
    result = _number(value, path)
    if result <= 0:
        raise ValueError(f"{path}: expected a positive number")
    return result


def _vector(value, path, size=3):
    return tuple(_number(v, f"{path}[{i}]") for i, v in enumerate(_array(value, path, size)))


def _interval(value, path):
    low, high = _vector(value, path, 2)
    if high < low:
        raise ValueError(f"{path}: reversed interval")
    return low, high


def _dot(a, b):
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]


def _sub(a, b):
    return a[0] - b[0], a[1] - b[1], a[2] - b[2]


def _cross(a, b):
    return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2],
            a[0] * b[1] - a[1] * b[0])


def _unit(value, path):
    axis = _vector(value, path)
    if abs(math.hypot(*axis) - 1) > 1e-7:
        raise ValueError(f"{path}: expected a unit direction")
    return axis


@dataclass(frozen=True)
class _Frame:
    origin: tuple
    axes: tuple

    @classmethod
    def read(cls, frame, path):
        _object(frame, path, ("origin_m", "axes"))
        origin = _vector(frame["origin_m"], path + ".origin_m")
        rows = _array(frame["axes"], path + ".axes", 3)
        x, y, z = (_unit(row, f"{path}.axes[{i}]") for i, row in enumerate(rows))
        if abs(_dot(x, y)) > 1e-7 or math.dist(_cross(x, y), z) > 1e-7:
            raise ValueError(f"{path}.axes: expected a right-handed orthonormal frame")
        return cls(origin, (x, y, z))

    def local(self, point):
        offset = _sub(point, self.origin)
        return tuple(_dot(offset, axis) for axis in self.axes)

    def rotate(self, direction):
        return tuple(_dot(row, direction) for row in zip(*self.axes))


def _target(socket, mount):
    # world_from_wrist = world_from_socket * inverse(wrist_from_socket).
    axes = tuple(socket.rotate(row) for row in zip(*mount.axes))
    shift = _Frame(socket.origin, axes).rotate(mount.origin)
    origin = _sub(socket.origin, shift)
    return {"origin_m": _vector(origin, "wrist_target.origin_m"), "axes": axes}


def wrist_target(socket_world, socket_in_wrist):
    """Return the world pose of the wrist that seats its socket on the handle."""
    return _target(_Frame.read(socket_world, "socket_world"),
                   _Frame.read(socket_in_wrist, "socket_in_wrist"))


def _oval_gap(y, z, radii):
    # In the first quadrant the nearest boundary point has coordinates
    # a²*u/(t+a²), b²*v/(t+b²). Solve the monotone ellipse constraint for
    # t+b², handling the singular major-axis case separately.
    a, b = radii
    u, v = abs(y), abs(z)
    if a < b:
        a, b, u, v = b, a, v, u
    if a == b:
        return math.hypot(u, v) - a
    delta = (a - b) * (a + b)
    if b * v == 0:
        if a * u >= delta:
            return u - a
        c = a * u / delta
        return -math.hypot(a * c - u, b * math.sqrt(1 - c * c))
    lo, hi = b * v, math.hypot(a * u, b * v)
    for _ in range(64):
        # Geometric bisection retains relative accuracy for a point just
        # off the major axis, where the root can be arbitrarily close to 0.
        mid = math.sqrt(lo) * math.sqrt(hi)
        if not lo < mid < hi:
            break
        if math.hypot(a * u / (mid + delta), b * v / mid) > 1:
            lo = mid
        else:
            hi = mid
    distance = math.hypot(a * (a * u / (hi + delta)) - u, b * (b * v / hi) - v)
    return -distance if math.hypot(u / a, v / b) < 1 else distance


def _turn(a, b, c):
    return (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0])


def _check_loop(loop, path):
    if len(loop) < 3:
        raise ValueError(f"{path}: expected at least three vertices")
    edges = []
    for i, b in enumerate(loop):
        a, c = loop[i - 1], loop[(i + 1) % len(loop)]
        if a == b or (_turn(a, b, c) == 0 and
                      (b[0] - a[0]) * (c[0] - b[0]) + (b[1] - a[1]) * (c[1] - b[1]) < 0):
            raise ValueError(f"{path}[{i}]: collapsed or reversing edge")
        edges.append((min(a[0], b[0]), max(a[0], b[0]), i, a, b))
    # Only compare non-adjacent edges whose bounding boxes overlap.
    edges.sort()
    for j, (_, end, i, a, b) in enumerate(edges):
        for k in range(j + 1, len(edges)):
            start, _, other, c, d = edges[k]
            if start > end:
                break
            if abs(i - other) in (1, len(loop) - 1):
                continue
            if max(a[1], b[1]) < min(c[1], d[1]) or max(c[1], d[1]) < min(a[1], b[1]):
                continue
            if (_turn(a, b, c) * _turn(a, b, d) <= 0 and
                    _turn(c, d, a) * _turn(c, d, b) <= 0):
                raise ValueError(f"{path}: edges {i} and {other} intersect")
    return sum(_turn((0, 0), loop[i - 1], b) for i, b in enumerate(loop)) > 0


def _free_gap(y, z, loop):
    inside = False
    best = math.inf
    a, b = loop[-1]
    for c, d in loop:
        dy, dz = c - a, d - b
        if (b > z) != (d > z) and y < a + (z - b) * dy / dz:
            inside = not inside
        u, v = y - a, z - b
        t = max(0, min(1, (u * dy + v * dz) / (dy * dy + dz * dz)))
        best = min(best, math.hypot(u - t * dy, v - t * dz))
        a, b = c, d
    return -best if inside else best


def _radial_span(first, second, ccw):
    # If both endpoints of every moving ray precede both endpoints of
    # the next ray by less than pi, consecutive cross products keep their
    # sign throughout interpolation. The simple loop stays star-shaped.
    sign = 1 if ccw else -1
    return all(sign * (p[0] * q[1] - p[1] * q[0]) > 0
               for i in range(len(first))
               for p in (first[i - 1], second[i - 1])
               for q in (first[i], second[i]))


def _blend(a, b, t):
    return tuple((1 - t) * x + t * y for x, y in zip(a, b))


class HandleProfile:
    """Finite band of cross-sections in socket coordinates, lengths in metres."""

    def __init__(self, profile):
        _object(profile, "profile", ("kind", "sections"))
        self.kind = profile["kind"]
        if self.kind not in ("round", "oval", "free"):
            raise ValueError("profile.kind: expected round, oval or free")
        field = {"round": "radius_m", "oval": "radii_m", "free": "outline_m"}[self.kind]
        self.stations = []
        self.shapes = []
        self.radial = []
        winding = None
        for i, section in enumerate(_array(profile["sections"], "profile.sections")):
            path = f"profile.sections[{i}]"
            _object(section, path, ("x_m", field))
            x = _number(section["x_m"], path + ".x_m")
            if i and x <= self.stations[-1]:
                raise ValueError(f"{path}.x_m: expected strictly increasing stations")
            self.stations.append(x)
            path += "." + field
            data = section[field]
            if self.kind == "round":
                shape = (_positive(data, path),)
            elif self.kind == "oval":
                shape = tuple(_positive(r, f"{path}[{j}]")
                              for j, r in enumerate(_array(data, path, 2)))
            else:
                shape = tuple(_vector(p, f"{path}[{j}]", 2)
                              for j, p in enumerate(_array(data, path)))
                if i and len(shape) != len(self.shapes[-1]):
                    raise ValueError(f"{path}: inconsistent vertex count")
                direction = _check_loop(shape, path)
                if i and direction != winding:
                    raise ValueError(f"{path}: inconsistent winding")
                if i:
                    self.radial.append(_radial_span(self.shapes[-1], shape, direction))
                winding = direction
            self.shapes.append(shape)
        if len(self.stations) < 2:
            raise ValueError("profile.sections: need start and end stations")

    def gap_mm(self, local_m):
        """Signed gap for one socket-local point. No projection onto end caps."""
        return self._gap(_vector(local_m, "local_m"), "local_m")

    def _gap(self, local, path):
        x, y, z = local
        if not all(map(math.isfinite, local)):
            raise ValueError(f"{path}: nonfinite socket coordinates")
        start, end = self.stations[0], self.stations[-1]
        # Permit only roundoff at a transformed endpoint.
        if x < start - 1e-12 or x > end + 1e-12:
            raise ValueError(f"{path}: x_m {x} outside profile band [{start}, {end}]")
        x = min(end, max(x, start))
        i = min(len(self.stations) - 2, bisect_right(self.stations, x) - 1)
        left, right = self.stations[i:i + 2]
        t = (x - left) / (right - left)
        a, b = self.shapes[i:i + 2]
        try:
            if self.kind == "round":
                gap = math.hypot(y, z) - _blend(a, b, t)[0]
            elif self.kind == "oval":
                gap = _oval_gap(y, z, _blend(a, b, t))
            else:
                loop = a
                if a != b:
                    s = 1 - t
                    loop = tuple((s * y0 + t * y1, s * z0 + t * z1)
                                 for (y0, z0), (y1, z1) in zip(a, b))
                    if not self.radial[i]:
                        _check_loop(loop, f"profile.outline_m at x_m={x}")
                gap = _free_gap(y, z, loop)
        except ArithmeticError as error:
            raise ValueError(f"{path}: profile distance out of numeric range") from error
        return round(_number(1000 * gap, path + ".gap_mm"), 9) or 0.0


def _vertex(value, path):
    if type(value) is not int or value < 0:
        raise ValueError(f"{path}: expected a nonnegative vertex index")
    return value


def _points(rows, path, field):
    points = {}
    for i, row in enumerate(_array(rows, path)):
        here = f"{path}[{i}]"
        _object(row, here, ("vertex", field))
        key = _vertex(row["vertex"], here + ".vertex")
        if key in points:
            raise ValueError(f"{here}.vertex: duplicate vertex {key}")
        points[key] = _vector(row[field], here + "." + field)
    return points


def _contract(hold, hand):
    _object(hold, "hold", ("profile", "closed_s", "fps", "limits_mm"))
    _object(hand, "hand", ("socket_in_wrist", "pads"))
    mount = _Frame.read(hand["socket_in_wrist"], "hand.socket_in_wrist")
    window = _interval(hold["closed_s"], "hold.closed_s")
    if window[0] < 0:
        raise ValueError("hold.closed_s: expected nonnegative seconds")
    fps = _positive(hold["fps"], "hold.fps")
    limits = _object(hold["limits_mm"], "hold.limits_mm")
    _object(hand["pads"], "hand.pads", limits)
    pads = {}
    bounds = {}
    for name in sorted(limits):
        path = f"hand.pads.{name}"
        vertices = _array(hand["pads"][name], path)
        ids = tuple(_vertex(v, f"{path}[{i}]") for i, v in enumerate(vertices))
        if len(set(ids)) != len(ids):
            raise ValueError(f"{path}: duplicate vertex")
        pads[name] = ids
        bounds[name] = _interval(limits[name], "hold.limits_mm." + name)
    return HandleProfile(hold["profile"]), mount, pads, bounds, window, fps


def _contact(profile, frame, ids, points, path):
    def gap(vertex):
        if vertex not in points:
            raise ValueError(f"{path}: missing vertex {vertex}")
        return profile._gap(frame.local(points[vertex]), f"{path} vertex {vertex}")

    return min((gap(v), v) for v in ids)


def measure_hold(hold, hand, samples):
    """Measure observed world points independently of the requested wrist pose."""
    profile, mount, pads, limits, (start, end), fps = _contract(hold, hand)
    frames = []
    previous = None
    for i, sample in enumerate(_array(samples, "samples")):
        path = f"samples[{i}]"
        _object(sample, path, ("time_s", "socket_world", "points"))
        time = _number(sample["time_s"], path + ".time_s")
        if time < 0 or (previous is not None and time <= previous):
            raise ValueError(f"{path}.time_s: expected strictly increasing nonnegative seconds")
        previous = time
        socket = _Frame.read(sample["socket_world"], path + ".socket_world")
        points = _points(sample["points"], path + ".points", "world_m")
        if not start <= time <= end:
            continue
        if frames and (time - frames[-1]["time_s"]) * fps > 1 + 1e-9:
            raise ValueError(f"{path}.time_s: missing closed sample at hold.fps={fps}")
        contacts = {}
        for name, ids in pads.items():
            gap, vertex = _contact(profile, socket, ids, points, path + ".points." + name)
            contacts[name] = {"gap_mm": gap, "vertex": vertex}
        frames.append({"time_s": time, "wrist_target": _target(socket, mount), "pads": contacts})
    if not frames or frames[0]["time_s"] != start or frames[-1]["time_s"] != end:
        raise ValueError("samples.time_s: missing endpoint of hold.closed_s")

    results = {}
    for name, (low, high) in limits.items():
        observations = [dict(row["pads"][name], time_s=row["time_s"]) for row in frames]
        nearest = min(observations, key=lambda p: p["gap_mm"])
        farthest = max(observations, key=lambda p: p["gap_mm"])
        # Report the most violated bound. Keep both extrema even for asymmetric limits.
        below = low - nearest["gap_mm"]
        above = farthest["gap_mm"] - high
        results[name] = {
            "status": "fail" if max(below, above) > 0 else "pass",
            "limits_mm": [low, high], "min": nearest, "max": farthest,
            "worst": nearest if below >= above else farthest,
        }
    passed = all(row["status"] == "pass" for row in results.values())
    return {"schema": SCHEMA, "status": "pass" if passed else "fail",
            "pads": results, "samples": frames}


@dataclass(frozen=True)
class _Hinge:
    pivot: tuple
    axis: tuple
    bend: float
    guards: tuple

    def turn(self, point, fraction):
        angle = math.radians(self.bend * fraction)
        c, s = math.cos(angle), math.sin(angle)
        r = _sub(point, self.pivot)
        along = (1 - c) * _dot(self.axis, r)
        normal = _cross(self.axis, r)
        return tuple(p + c * v + s * n + along * a
                     for p, v, n, a in zip(self.pivot, r, normal, self.axis))


def _chain(rows, ids, points, path):
    chain = []
    used = set(ids)
    for i, row in enumerate(_array(rows, path)):
        here = f"{path}[{i}]"
        _object(row, here, ("pivot_m", "axis", "bend_deg", "guards"))
        if not isinstance(row["guards"], (list, tuple)):
            raise ValueError(f"{here}.guards: expected a vertex array")
        guards = tuple(_vertex(v, f"{here}.guards[{j}]") for j, v in enumerate(row["guards"]))
        if len(set(guards)) != len(guards) or used.intersection(guards):
            raise ValueError(f"{here}.guards: duplicate probe")
        used.update(guards)
        bend = _number(row["bend_deg"], here + ".bend_deg")
        if abs(bend) > 180:
            raise ValueError(f"{here}.bend_deg: expected a half turn or less")
        chain.append(_Hinge(_vector(row["pivot_m"], here + ".pivot_m"),
                            _unit(row["axis"], here + ".axis"), bend, guards))
    if used.difference(points):
        raise ValueError(f"{path}: missing solver.points vertex {min(used.difference(points))}")
    return chain


def _pose(points, ids, chain, fraction):
    # All pivots and axes are given in the same initial wrist frame. Applying
    # distal rotations first transports their axes with each proximal link.
    moved = {v: points[v] for v in ids}
    for hinge in reversed(chain):
        moved.update((v, points[v]) for v in hinge.guards)
        moved = {v: hinge.turn(p, fraction) for v, p in moved.items()}
    return moved


def _close(name, candidate, steps):
    """Find a stop for one digit. Only the combined path can be accepted."""
    def trial(fraction):
        poses, _, blocked = candidate({name: fraction})
        return poses[name], blocked

    best, blocked = trial(0.0)
    sampled = [0.0]
    if not blocked:
        for step in range(1, steps + 1):
            fraction = step / steps
            current, blocked = trial(fraction)
            if blocked:
                # Refine the first blocked step from the clear side only.
                left, right = (step - 1) / steps, fraction
                for _ in range(24):
                    mid = (left + right) / 2
                    current, blocked = trial(mid)
                    if blocked:
                        right = mid
                    else:
                        left = mid
                        sampled.append(mid)
                        if current["gap_mm"] < best["gap_mm"]:
                            best = current
                break
            sampled.append(fraction)
            if current["gap_mm"] < best["gap_mm"]:
                best = current
    return best, (f for f in sampled if f <= best["fraction"])


def solve_bends(hold, hand, solver):
    """Propose a single closed pose on prescribed flexion paths, one per pad.

    solver.points lists {vertex, wrist_m} in the starting pose. solver.fingers
    maps pad names to root-to-tip arrays of {pivot_m, axis, bend_deg, guards}.
    Each axis is a unit vector in the starting wrist frame. The signed bend
    is the allowed excursion, scaled together along each chain. The pad rides
    the last link. Each hinge's guards list holds extra vertex IDs attached
    to its own link. Use [] if there are no extra probes.

    solver.steps sets path sampling. solver.spacing_mm is the minimum distance
    between probes on distinct digits. Never step through a sampled crossing
    to reach a later contact. A failed search says nothing about other paths.
    Recheck the resulting skinned animation with measure_hold.
    """
    profile, mount, pads, limits, _, _ = _contract(hold, hand)
    _object(solver, "solver", ("fingers", "points", "steps", "spacing_mm"))
    fingers = _object(solver["fingers"], "solver.fingers", pads)
    steps = solver["steps"]
    if type(steps) is not int or steps < 1:
        raise ValueError("solver.steps: expected a positive integer")
    spacing = _positive(solver["spacing_mm"], "solver.spacing_mm")
    points = _points(solver["points"], "solver.points", "wrist_m")
    chains = {name: _chain(fingers[name], ids, points, "solver.fingers." + name)
              for name, ids in pads.items()}
    guards = {name: [v for joint in chain for v in joint.guards]
              for name, chain in chains.items()}

    def candidate(fractions):
        """Pose the requested digits and evaluate all constraints on those positions."""
        poses, previous = {}, {}
        closest = math.inf
        blocked = None
        for name, fraction in fractions.items():
            path = "solver.fingers." + name
            # Each signed joint excursion is bounded by its prescribed bend.
            if not 0 <= fraction <= 1:
                raise ValueError(f"{path}: bend fraction outside [0, 1]")
            chain = chains[name]
            moved = _pose(points, pads[name], chain, fraction)
            gap, vertex = _contact(profile, mount, pads[name], moved, path)
            low, high = limits[name]
            clear = gap >= max(0, low)
            pose = {"gap_mm": gap, "vertex": vertex, "fraction": fraction,
                    "bends_deg": [joint.bend * fraction for joint in chain]}
            clearance = gap
            if guards[name]:
                guard, _ = _contact(profile, mount, guards[name], moved, path)
                pose["guard_gap_mm"] = guard
                clearance = min(gap, guard)
                clear = clear and guard >= 0
            # The upper contact limit is required at the stop only.
            pose["status"] = "pass" if clear and gap <= high else "fail"
            poses[name] = pose
            if not clear and not blocked:
                blocked = dict(reason="handle clearance violated", finger=name, gap_mm=clearance)
            for other, probes in previous.items():
                distance = min(math.dist(p, q) for p in moved.values() for q in probes)
                mm = _number(distance * 1000, "solver.spacing_mm")
                closest = min(closest, mm)
                if mm < spacing and not blocked:
                    blocked = dict(reason="solver.spacing_mm violated", pair=[other, name],
                                   distance_mm=mm)
            previous[name] = moved.values()
        return poses, closest, blocked

    proposals, fractions = {}, set()
    for name in pads:
        proposals[name], sampled = _close(name, candidate, steps)
        fractions.update(sampled)

    result = {"schema": SCHEMA, "status": "fail", "pads": proposals}
    if any(p["status"] == "fail" for p in proposals.values()):
        result["reason"] = "no clear contact within limits along sampled bends"
        return result
    # Replay the union of coarse and refined samples. A digit stays at its
    # stop while the rest close, including at another digit's refinement.
    closest = math.inf
    for i, fraction in enumerate(sorted(fractions)):
        stops = {name: min(fraction, pose["fraction"]) for name, pose in proposals.items()}
        _, distance, blocked = candidate(stops)
        if blocked:
            result.update(blocked, step=i, fraction=fraction)
            return result
        closest = min(closest, distance)
    if math.isfinite(closest):
        result["min_spacing_mm"] = closest
    result["status"] = "pass"
    return result


def _unique(pairs):
    result = {}
    for name, value in pairs:
        if name in result:
            raise ValueError(f"duplicate JSON field {name!r}")
        result[name] = value
    return result


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("input", help="JSON input file, or - for stdin")
    args = parser.parse_args(argv)
    try:
        data = sys.stdin.read() if args.input == "-" else Path(args.input).read_text("utf-8")
        doc = _object(json.loads(data, object_pairs_hook=_unique), "input")
        key = "solver" if "solver" in doc else "samples"
        _object(doc, "input", ("schema", "hold", "hand", key))
        if doc["schema"] != SCHEMA:
            raise ValueError(f"schema: expected {SCHEMA}")
        action = solve_bends if key == "solver" else measure_hold
        result = action(doc["hold"], doc["hand"], doc[key])
        print(json.dumps(result, allow_nan=False, sort_keys=True, separators=(",", ":")))
        return 0 if result["status"] == "pass" else 1
    except (OSError, ValueError, RecursionError) as error:
        print(f"grip_profile: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
