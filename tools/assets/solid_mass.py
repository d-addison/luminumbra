#!/usr/bin/env python3
"""Measure closed solids in a right-handed Y-up frame.

Run python3 tools/assets/solid_mass.py input.json (or - for stdin). For one
shell supply solid_mass arguments including vertices, triangles (outward,
zero-based) and density_kg_m3. Split positions must coincide exactly at seams.

For an assembly supply one document such as
{
  "glb": "tool.glb",
  "densities_kg_m3": {"wood": 600, "steel": 7850},
  "parts": [{"node": "Haft", "material": "wood"}, {"node": 4, "material": "steel"}],
  "allowances": [{"name": "pin", "mass_kg": 0.01, "position_m": [0.3, 0, 0]}],
  "grip_m": [0.08, 0, 0], "swing_axis": [0, 0, 1],
  "overlap_threshold_m3": 1e-9
}

The GLB path is relative to the JSON file (cwd for stdin). Select a mesh by
unique name or index in the default scene's initial pose. A part's optional
column-major transform acts after the GLB hierarchy. Use grip_node instead of
grip_m for a scene socket. Allowances model omitted fittings or hollow parts as
point masses in the output frame. Warnings never subtract overlapping material.
Tensors are row-major about each center of mass. Principal axes are unit vectors
in order of increasing moment, with arbitrary directions in repeated eigenspaces.
Balance distance is the straight-line distance from the grip to the center.
Swing inertia uses the normalized axis through the grip. The overlap check
samples 32 by 32 rays per shared bounding box and may miss small intersections.
"""

from __future__ import annotations

import argparse
from collections.abc import Iterable, Sequence
from dataclasses import asdict, dataclass, field
from fractions import Fraction
from itertools import combinations
import json
import math
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "blender"))
from kit_geometry import IDENTITY, matrix, scene  # noqa: E402
from validate_glb import Validator, parse_glb_bytes  # noqa: E402

Vec3 = tuple[float, float, float]
Face = tuple[int, int, int]
Matrix3 = tuple[Vec3, Vec3, Vec3]
Triangle = tuple[Vec3, Vec3, Vec3]
ZERO = (0.0, 0.0, 0.0)
GRID = 32


@dataclass(frozen=True)
class MassProperties:
    """First moments integrate position against volume and mass in the named frame."""

    frame: str
    volume_m3: float
    mass_kg: float
    center_m: Vec3
    first_moment_m4: Vec3
    first_moment_kg_m: Vec3
    inertia_kg_m2: Matrix3
    principal_moments_kg_m2: Vec3
    principal_axes: Matrix3
    warnings: tuple[str, ...]
    schema: str = field(default="luminumbra.solid_mass.v1", init=False)


@dataclass(frozen=True)
class Part:
    node: int
    name: str
    material: str
    density_kg_m3: float
    properties: MassProperties


@dataclass(frozen=True)
class Allowance:
    mass_kg: float
    position_m: Vec3
    name: str = ""


@dataclass(frozen=True)
class ItemProperties:
    frame: str
    mass_kg: float
    center_m: Vec3
    inertia_kg_m2: Matrix3
    principal_moments_kg_m2: Vec3
    principal_axes: Matrix3
    grip_m: Vec3
    swing_axis: Vec3
    balance_distance_m: float
    swing_inertia_kg_m2: float
    parts: tuple[Part, ...]
    allowances: tuple[Allowance, ...]
    overlap_threshold_m3: float
    overlap_method: str
    warnings: tuple[str, ...]
    schema: str = field(default="luminumbra.item_mass.v1", init=False)


def _number(value, path: str) -> float:
    if isinstance(value, (int, float)) and not isinstance(value, bool):
        try:
            if math.isfinite(value):
                return float(value)
        except OverflowError:
            pass
    raise ValueError(f"{path} must be a finite number")


def _positive(value, path: str) -> float:
    value = _number(value, path)
    if value <= 0:
        raise ValueError(f"{path} must be positive")
    return value


def _row(values, size: int, path: str) -> Sequence:
    if not isinstance(values, Sequence) or isinstance(values, (str, bytes, bytearray)):
        raise ValueError(f"{path} must be an array of length {size}")
    if len(values) != size:
        raise ValueError(f"{path} needs {size} entries, got {len(values)}")
    return values


def _vector(values, size: int, path: str) -> tuple[float, ...]:
    return tuple(_number(x, f"{path}[{i}]") for i, x in enumerate(_row(values, size, path)))


def _cross(a, b) -> Vec3:
    return (
        a[1] * b[2] - a[2] * b[1],
        a[2] * b[0] - a[0] * b[2],
        a[0] * b[1] - a[1] * b[0],
    )


def _dot(a, b) -> float:
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]


def _sub(a, b) -> Vec3:
    return a[0] - b[0], a[1] - b[1], a[2] - b[2]


def _unit(v: Vec3, path: str) -> Vec3:
    length = _positive(math.hypot(*v), f"{path} length")
    return tuple(x / length for x in v)


def _symmetric(entry) -> Matrix3:
    indices = ((0, 0), (1, 1), (2, 2), (0, 1), (0, 2), (1, 2))
    xx, yy, zz, xy, xz, yz = (
        _number(entry(i, j), "tensor entry") for i, j in indices
    )
    return ((xx, xy, xz), (xy, yy, yz), (xz, yz, zz))


def _principal(tensor: Matrix3) -> tuple[Vec3, Matrix3]:
    """Jacobi rotations diagonalize a real symmetric tensor, including repeated roots."""
    a = [list(row) for row in tensor]
    vectors = [[1.0, 0.0, 0.0], [0.0, 1.0, 0.0], [0.0, 0.0, 1.0]]
    tolerance = 1e-15 * max(abs(x) for row in a for x in row)
    for _ in range(32):
        p, q = max(((0, 1), (0, 2), (1, 2)), key=lambda ij: abs(a[ij[0]][ij[1]]))
        if abs(a[p][q]) <= tolerance:
            break
        theta = 0.5 * math.atan2(2 * a[p][q], a[q][q] - a[p][p])
        c, s = math.cos(theta), math.sin(theta)
        # Right multiply both matrices by the rotation, then left multiply
        # the tensor by its transpose. Columns of vectors track the new axes.
        for row in (*a, *vectors):
            x, y = row[p], row[q]
            row[p], row[q] = c * x - s * y, s * x + c * y
        for i in range(3):
            x, y = a[p][i], a[q][i]
            a[p][i], a[q][i] = c * x - s * y, s * x + c * y
        a[p][q] = a[q][p] = 0.0
    order = sorted(range(3), key=lambda i: a[i][i])
    moments = tuple(_number(a[i][i], "principal moment") for i in order)
    x, y = (tuple(row[i] for row in vectors) for i in order[:2])
    return moments, (x, y, _cross(x, y))


def _check_shell(faces: list[Face]) -> None:
    # Each oriented face (a,b,c) contributes b -> c to the ring around a.
    # One cycle per vertex pairs every edge in opposite directions and rules
    # out two shells touching only at a vertex.
    rings: dict[int, dict[int, tuple[int, int]]] = {}
    for i, (a, b, c) in enumerate(faces):
        for vertex, start, end in ((a, b, c), (b, c, a), (c, a, b)):
            ring = rings.setdefault(vertex, {})
            if start in ring:
                previous = ring[start][1]
                raise ValueError(
                    f"triangles[{i}] and triangles[{previous}] share directed edge "
                    f"{vertex}->{start} (inconsistent winding or non-manifold edge)"
                )
            ring[start] = (end, i)

    pending = [faces[0][0]]
    while pending:
        vertex = pending.pop()
        ring = rings.pop(vertex, None)
        if ring is None:
            continue
        pending.extend(ring)
        start = neighbor = next(iter(ring))
        while neighbor in ring:
            neighbor, face = ring.pop(neighbor)
        if neighbor != start:
            raise ValueError(f"triangles[{face}] has open edge {neighbor}->{vertex}")
        if ring:
            raise ValueError(f"vertices[{vertex}] has multiple face rings (non-manifold)")
    if rings:
        raise ValueError(f"vertices[{next(iter(rings))}] belongs to a disconnected shell")


def _faces(points: list[Vec3], triangles: Iterable[Sequence[int]]) -> list[Face]:
    # Keep the first vertex index for diagnostics even when an export splits a seam.
    first: dict[Vec3, int] = {}
    ids = [first.setdefault(p, i) for i, p in enumerate(points)]
    faces = []
    for i, face in enumerate(triangles):
        path = f"triangles[{i}]"
        for j, index in enumerate(_row(face, 3, path)):
            if type(index) is not int or not 0 <= index < len(points):
                raise ValueError(f"{path}[{j}] must be a vertex index in [0, {len(points)})")
        a, b, c = (ids[index] for index in face)
        if len({a, b, c}) != 3:
            raise ValueError(f"{path} repeats a vertex position")
        faces.append((a, b, c))
    if not faces:
        raise ValueError("triangles must contain a closed shell")
    _check_shell(faces)
    return faces


def _integrate(local: list[Vec3], faces: list[Face]) -> tuple[float, Vec3]:
    weights = []
    for i, face in enumerate(faces):
        a, b, c = (local[index] for index in face)
        ab = _sub(b, a)
        ac = _sub(c, a)
        if not any(_cross(ab, ac)):
            raise ValueError(f"triangles[{i}] has zero area")
        # The scalar triple product is six times the signed tetrahedron volume.
        weights.append(_number(_dot(a, _cross(b, c)), f"triangles[{i}] volume determinant"))

    total = math.fsum(weights)
    if total < 0:
        raise ValueError("triangles have reversed winding (negative signed volume)")
    if total == 0:
        raise ValueError("triangles enclose zero signed volume")

    # Weight each tetrahedron centroid by its signed fraction of the volume.
    def coordinate(axis: int) -> float:
        return math.fsum(
            (weight / total) * (local[a][axis] + local[b][axis] + local[c][axis]) / 4
            for weight, (a, b, c) in zip(weights, faces)
        )

    return total / 6, (coordinate(0), coordinate(1), coordinate(2))


def _inertia(
    local: list[Vec3], faces: list[Face], linear: Matrix3, density: float, det: float
) -> tuple[Matrix3, list[Triangle]]:
    # Use the center as the new tetrahedron apex to avoid subtracting two
    # large raw moments. For vertices 0,a,b,c the integral of r r^T is
    # V/20 times (a a^T + b b^T + c c^T + (a+b+c)(a+b+c)^T).
    # Evaluate signed volumes before rotation to retain precision on thin
    # parts. Transform the central coordinates for all six second moments.
    placed = [tuple(_dot(row, v) for row in linear) for v in local]
    surface, terms = [], []
    for i, j, k in faces:
        weight = _dot(local[i], _cross(local[j], local[k])) * det * density / 120
        a, b, c = placed[i], placed[j], placed[k]
        surface.append((a, b, c))
        total = tuple(x + y + z for x, y, z in zip(a, b, c))
        terms.append((weight, a, b, c, total))

    def second(i, j):
        return math.fsum(
            w * (a[i] * a[j] + b[i] * b[j] + c[i] * c[j] + t[i] * t[j])
            for w, a, b, c, t in terms
        )

    # I = trace(S) Id - S. Sum the two transverse entries directly for thin rods.
    (xx, xy, xz), (_, yy, yz), (_, _, zz) = _symmetric(second)
    tensor = ((yy + zz, -xy, -xz), (-xy, xx + zz, -yz), (-xz, -yz, xx + yy))
    return tensor, surface


def _affine(transform):
    m = _vector(transform, 16, "transform")
    if m[3::4] != (0, 0, 0, 1):
        raise ValueError("transform must be affine with last row [0, 0, 0, 1]")
    det = _positive(_dot(m[:3], _cross(m[4:7], m[8:11])), "transform determinant")
    return m, det


def _linear(m: Sequence[float]) -> Matrix3:
    return tuple(m[i:12:4] for i in range(3))


def _from_linear(m: Matrix3) -> tuple[float, ...]:
    return (
        m[0][0], m[1][0], m[2][0], 0.0,
        m[0][1], m[1][1], m[2][1], 0.0,
        m[0][2], m[1][2], m[2][2], 0.0,
        0.0, 0.0, 0.0, 1.0,
    )


def _mat3_mul(a: Matrix3, b: Matrix3) -> Matrix3:
    return tuple(
        tuple(_dot(row, (b[0][j], b[1][j], b[2][j])) for j in range(3))
        for row in a
    )


def _mat3_vec(m: Matrix3, v: Vec3) -> Vec3:
    return tuple(_dot(row, v) for row in m)


def _hierarchy(nodes, parent, active):
    """Preserve per-level hierarchy translation terms without rounding them together."""
    linear: dict[int, Matrix3] = {}
    terms: dict[int, tuple[Vec3, ...]] = {}
    for i in active:
        local = matrix(nodes[i])
        l_local = _linear(local)
        t_local = local[12:15]
        if i in parent:
            p = parent[i]
            linear[i] = _mat3_mul(linear[p], l_local)
            step = _mat3_vec(linear[p], t_local)
            terms[i] = (*terms[p], step) if any(step) else terms[p]
        else:
            linear[i] = l_local
            terms[i] = (t_local,) if any(t_local) else ()
    return linear, terms


def solid_mass(
    vertices: Iterable[Sequence[float]],
    triangles: Iterable[Sequence[int]],
    density_kg_m3: float,
    *,
    metres_per_unit: float = 1.0,
    transform: Sequence[float] = IDENTITY,
    frame: str = "local",
) -> MassProperties:
    """Convert vertices to metres, then apply a local-to-frame affine transform.

    Use metres_per_unit=0.001 for millimetres. The flat column-major 4x4 matrix
    follows kit_geometry.matrix, including translation in metres. Scale and shear
    are allowed. Reflections would reverse the winding and are refused.
    """
    properties, _, _, _ = _measure(
        vertices, triangles, density_kg_m3, metres_per_unit, transform, frame
    )
    return properties


def _measure(vertices, triangles, density_kg_m3, metres_per_unit, transform, frame, warnings=(),
             *, translations=(ZERO,), assembly_origin=None):
    density = _positive(density_kg_m3, "density_kg_m3")
    scale = _positive(metres_per_unit, "metres_per_unit")
    if not isinstance(frame, str) or not frame.strip():
        raise ValueError("frame must name the output coordinate frame")
    m, det = _affine(transform)
    for name, rows in (("vertices", vertices), ("triangles", triangles)):
        if not isinstance(rows, Iterable) or isinstance(rows, (str, bytes, dict, set)):
            raise ValueError(f"{name} must be an array of triples")
    points = [_vector(v, 3, f"vertices[{i}]") for i, v in enumerate(vertices)]
    if not points:
        raise ValueError("vertices must contain positions")
    faces = _faces(points, triangles)

    # Subtract a common apex before scaling. Keep the offset separate until
    # the final transform in case its translation cancels a large baked origin.
    apex = points[faces[0][0]]
    origin = tuple(x * scale for x in apex)
    local = [tuple((x - y) * scale for x, y in zip(p, apex)) for p in points]
    try:
        volume, offset = _integrate(local, faces)
    except OverflowError as error:
        raise ValueError("triangles overflowed the volume or first moment sum") from error
    volume = _positive(volume * det, "volume_m3")
    mass = _positive(density * volume, "mass_kg")
    linear = _linear(m)
    try:
        terms = tuple(
            (*(t[i] for t in translations), m[i + 12], _dot(row, origin), _dot(row, offset))
            for i, row in enumerate(linear)
        )
        center = tuple(map(math.fsum, terms))
        # Retain exact additive translation terms for the shared origin so large
        # parent or placement offsets cancel before rounding.
        if assembly_origin is None:
            assembly_origin = terms
        relative = tuple(
            math.fsum((*values, *(-x for x in base)))
            for values, base in zip(terms, assembly_origin)
        )
    except (ValueError, OverflowError) as error:
        raise ValueError("transform overflowed center_m") from error
    center = _vector(center, 3, "center_m")
    first_volume = _vector(tuple(x * volume for x in center), 3, "first_moment_m4")
    first_mass = _vector(tuple(x * mass for x in center), 3, "first_moment_kg_m")
    centered = [_sub(v, offset) for v in local]
    inertia, surface = _inertia(centered, faces, linear, density, det)
    _check_intersections(local, faces)
    properties = MassProperties(
        frame, volume, mass, center, first_volume, first_mass,
        inertia, *_principal(inertia), warnings,
    )
    return properties, surface, relative, terms


def _bounds(points):
    axes = tuple(zip(*points))
    return tuple(map(min, axes)), tuple(map(max, axes))


def _edges(triangle):
    a, b, c = triangle
    return (a, b), (b, c), (c, a)


def _qvec(v: Vec3) -> tuple[Fraction, Fraction, Fraction]:
    return Fraction(v[0]), Fraction(v[1]), Fraction(v[2])


def _segment_hit_exact(p: Vec3, q: Vec3, a: Vec3, b: Vec3, c: Vec3) -> bool:
    """Exact rational segment-triangle intersection predicate."""
    qp, qq, qa, qb, qc = map(_qvec, (p, q, a, b, c))
    normal = _cross(_sub(qb, qa), _sub(qc, qa))
    dp = _dot(normal, _sub(qp, qa))
    dq = _dot(normal, _sub(qq, qa))
    if (dp > 0 and dq > 0) or (dp < 0 and dq < 0):
        return False
    if dp != dq:
        t = dp / (dp - dq)
        hit = tuple(u + t * (v - u) for u, v in zip(qp, qq))
        for u, v in ((qa, qb), (qb, qc), (qc, qa)):
            if _dot(_cross(normal, _sub(v, u)), _sub(hit, u)) < 0:
                return False
        return True
    lo, hi = Fraction(0), Fraction(1)
    for u, v in ((qa, qb), (qb, qc), (qc, qa)):
        inward = _cross(normal, _sub(v, u))
        x = _dot(inward, _sub(qp, u))
        y = _dot(inward, _sub(qq, u))
        if x < 0 and y < 0:
            return False
        if x < 0:
            lo = max(lo, x / (x - y))
        elif y < 0:
            hi = min(hi, x / (x - y))
    return lo <= hi


def _segment_hit(p: Vec3, q: Vec3, triangle: Triangle, raw_normal: Vec3, area_scale: float) -> bool:
    """Reject clearly separated segments in float, then decide borderline cases exactly."""
    a, b, c = triangle
    pa, qa = _sub(p, a), _sub(q, a)
    dp, dq = _dot(raw_normal, pa), _dot(raw_normal, qa)
    err_p = area_scale * math.hypot(*pa) * 1e-12
    err_q = area_scale * math.hypot(*qa) * 1e-12
    if err_p > 0 and err_q > 0 and ((dp > err_p and dq > err_q) or (dp < -err_p and dq < -err_q)):
        return False
    return _segment_hit_exact(p, q, a, b, c)


def _intersects(
    points: list[Vec3], fa: Face, fb: Face,
    na: Vec3, nb: Vec3, scale_a: float, scale_b: float,
) -> bool:
    shared = [v for v in fa if v in fb]
    if len(shared) == 2:
        # Oriented neighbours can intersect off their common edge only if
        # folded back onto the same side of the edge in the same plane.
        bound = scale_a * scale_b * 1e-12
        if bound > 0 and _dot(na, nb) > bound:
            return False
        qa, qb, qc = (_qvec(points[v]) for v in fa)
        qd, qe, qf = (_qvec(points[v]) for v in fb)
        ena = _cross(_sub(qb, qa), _sub(qc, qa))
        enb = _cross(_sub(qe, qd), _sub(qf, qd))
        if _dot(ena, enb) >= 0:
            return False
        other = _qvec(points[next(v for v in fb if v not in shared)])
        return _dot(ena, _sub(other, _qvec(points[shared[0]]))) == 0
    ta = (points[fa[0]], points[fa[1]], points[fa[2]])
    tb = (points[fb[0]], points[fb[1]], points[fb[2]])
    # With a shared vertex a crossing must reach an opposite edge.
    return any(
        _segment_hit(points[u], points[v], target, normal, area_scale)
        for source, target, normal, area_scale in ((fa, tb, nb, scale_b), (fb, ta, na, scale_a))
        for u, v in _edges(source) if u not in shared and v not in shared
    )


def _check_intersections(points: list[Vec3], faces: list[Face]) -> None:
    """Sweep untransformed local triangle bounds and refuse the first crossing."""
    tris = [(points[a], points[b], points[c]) for a, b, c in faces]
    boxes = [_bounds(t) for t in tris]
    normals = [_cross(_sub(b, a), _sub(c, a)) for a, b, c in tris]
    scales = [math.hypot(*_sub(b, a)) * math.hypot(*_sub(c, a)) for a, b, c in tris]
    lo, hi = _bounds(p for box in boxes for p in box)
    span = _sub(hi, lo)
    axis = max(range(3), key=span.__getitem__)
    active = []
    for i in sorted(range(len(faces)), key=lambda i: boxes[i][0][axis]):
        low, high = boxes[i]
        active = [j for j in active if boxes[j][1][axis] >= low[axis]]
        for j in active:
            start, end = boxes[j]
            if any(end[k] < low[k] or high[k] < start[k] for k in range(3)):
                continue
            if _intersects(points, faces[i], faces[j],
                           normals[i], normals[j], scales[i], scales[j]):
                raise ValueError(f"surface self-intersection at triangles[{j}] and triangles[{i}]")
        active.append(i)


@dataclass
class _Placed:
    label: str
    triangles: list[Triangle]
    low: Vec3
    high: Vec3


def _place(label, surface, center):
    triangles = [
        tuple(tuple(x + shift for x, shift in zip(p, center)) for p in face)
        for face in surface
    ]
    return _Placed(label, triangles, *_bounds(p for face in triangles for p in face))


def _ray_spans(triangles, ys, zs):
    """Inside intervals along X at each sampled (y,z), by crossing parity."""
    hits = [[] for _ in range(len(ys) * len(zs))]
    for face in triangles:
        a, b, c = sorted(face, key=lambda v: v[2])
        for row, z in enumerate(zs):
            # Half-open intervals count a shared vertex or diagonal only once.
            if not a[2] <= z < c[2]:
                continue
            ends = []
            for p, q in ((a, c), (a, b) if z < b[2] else (b, c)):
                t = (z - p[2]) / (q[2] - p[2])
                ends.append((p[1] + t * (q[1] - p[1]), p[0] + t * (q[0] - p[0])))
            (y0, x0), (y1, x1) = sorted(ends)
            for col, y in enumerate(ys):
                if y0 <= y < y1:
                    x = x0 + (x1 - x0) * ((y - y0) / (y1 - y0))
                    hits[row * len(ys) + col].append(x)
    for xs in hits:
        xs.sort()
        yield list(zip(xs[::2], xs[1::2]))


def _overlap_warning(a: _Placed, b: _Placed, threshold: float) -> str | None:
    low = tuple(map(max, a.low, b.low))
    high = tuple(map(min, a.high, b.high))
    span = _sub(high, low)
    if min(span) <= 0 or math.prod(span) <= threshold:
        return None
    ys, zs = (
        [low[k] + (i + 0.5) * span[k] / GRID for i in range(GRID)] for k in (1, 2)
    )
    rays = zip(_ray_spans(a.triangles, ys, zs), _ray_spans(b.triangles, ys, zs))
    length = math.fsum(
        max(0.0, min(x1, y1) - max(x0, y0))
        for first, second in rays for x0, x1 in first for y0, y1 in second
    )
    volume = length * span[1] * span[2] / (GRID * GRID)
    if volume > threshold:
        return (
            f"{a.label} and {b.label} overlap (sampled {volume:.9g} m³, "
            f"threshold {threshold:.9g} m³)"
        )
    return None


def _node_index(nodes, world, selector):
    if type(selector) is int and selector in world:
        return selector
    if isinstance(selector, str) and selector.strip():
        matches = [i for i in world if nodes[i].get("name") == selector]
        if len(matches) == 1:
            return matches[0]
        if matches:
            raise ValueError(f"ambiguous node {selector!r}, use a node index")
    raise ValueError(f"unknown node {selector!r} in the active scene")


def _geometry(reader: Validator, node: dict):
    """Concatenate draws before seam welding so a shell can cross primitive boundaries."""
    doc = reader.document
    mesh = node.get("mesh")
    if type(mesh) is not int or not 0 <= mesh < len(doc["meshes"]):
        raise ValueError("node needs a mesh")
    if "skin" in node or "EXT_mesh_gpu_instancing" in node.get("extensions", {}):
        raise ValueError("expected a rigid mesh node")
    vertices, faces = [], []
    collapsed = 0
    mesh_data = doc["meshes"][mesh]
    if any(node.get("weights", mesh_data.get("weights", []))):
        raise ValueError("nonzero morph weights change the base mesh")
    for draw in mesh_data["primitives"]:
        if draw.get("mode", 4) != 4:
            raise ValueError("expected TRIANGLES")
        pos = draw["attributes"]["POSITION"]
        points = reader.read_accessor(pos)
        accessor = doc["accessors"][pos]
        if accessor["type"] != "VEC3" or accessor["componentType"] != 5126:
            raise ValueError("POSITION must contain float triples")
        if "indices" in draw:
            index = draw["indices"]
            values = reader.read_accessor(index)
            accessor = doc["accessors"][index]
            if (
                accessor["type"] != "SCALAR"
                or accessor["componentType"] not in (5121, 5123, 5125)
                or accessor.get("normalized")
            ):
                raise ValueError("indices must be unsigned integer scalars")
            ids = [v for (v,) in values]
            if any(v >= len(points) for v in ids):
                raise ValueError("index outside primitive POSITION array")
        else:
            ids = range(len(points))
        if len(ids) % 3:
            raise ValueError("incomplete triangle")
        base = len(vertices)
        vertices.extend(points)
        for j in range(0, len(ids), 3):
            face = ids[j:j + 3]
            # Exporters may collapse a bevel to a point. Only omit exactly
            # repeated positions. The remaining shell still has to close.
            if len({points[i] for i in face}) != 3:
                collapsed += 1
            else:
                faces.append(tuple(base + i for i in face))
    warnings = (f"skipped {collapsed} collapsed GLB triangles",) if collapsed else ()
    return vertices, faces, warnings


def _combine(
    local: list[tuple[float, Vec3, Matrix3]],
    origin_terms: tuple[tuple[float, ...], ...],
    grip_terms: tuple[tuple[float, ...], ...],
):
    mass = _positive(math.fsum(m for m, _, _ in local), "mass_kg")
    offset = tuple(
        math.fsum((m / mass) * p[i] for m, p, _ in local)
        for i in range(3)
    )
    center = _vector(tuple(math.fsum((*xs, d)) for xs, d in zip(origin_terms, offset)), 3, "center_m")
    arm = tuple(
        math.fsum((*xs, d, *(-g for g in gs)))
        for xs, d, gs in zip(origin_terms, offset, grip_terms)
    )
    offsets = [(m, _sub(p, offset), tensor) for m, p, tensor in local]

    def entry(i, j):
        # Parallel-axis shift m (|r|² Id - r r^T), also for point masses.
        return math.fsum(
            tensor[i][j] + m * (
                sum(r[k] * r[k] for k in range(3) if k != i) if i == j else -r[i] * r[j]
            )
            for m, r, tensor in offsets
        )

    return mass, center, _symmetric(entry), arm


def _allowance(record, index):
    path = f"allowances[{index}]"
    if not isinstance(record, dict) or record.keys() - {"name", "mass_kg", "position_m"}:
        raise ValueError(f"{path} needs mass_kg, position_m and optional name")
    name = record.get("name", "")
    if not isinstance(name, str):
        raise ValueError(f"{path}.name must be a string")
    return Allowance(
        _positive(record.get("mass_kg"), f"{path}.mass_kg"),
        _vector(record.get("position_m"), 3, f"{path}.position_m"),
        name,
    )


def item_mass(
    glb: str | Path,
    parts: Sequence[dict],
    densities_kg_m3: dict[str, float],
    *,
    swing_axis: Sequence[float],
    grip_m: Sequence[float] | None = None,
    grip_node: str | int | None = None,
    allowances: Sequence[dict] = (),
    overlap_threshold_m3: float = 1e-9,
    frame: str = "item",
) -> ItemProperties:
    """Measure selected GLB solids and point masses about their common center and grip."""
    if not isinstance(parts, (tuple, list)) or not parts:
        raise ValueError("parts must be a nonempty array")
    if not isinstance(densities_kg_m3, dict) or not densities_kg_m3:
        raise ValueError("densities_kg_m3 must map material names to densities")
    densities = {}
    for key, value in densities_kg_m3.items():
        if not isinstance(key, str) or not key.strip():
            raise ValueError("expected a nonempty material name")
        densities[key] = _positive(value, f"densities_kg_m3[{key!r}]")
    if not isinstance(allowances, (tuple, list)):
        raise ValueError("allowances must be an array")
    points = tuple(_allowance(record, i) for i, record in enumerate(allowances))
    threshold = _number(overlap_threshold_m3, "overlap_threshold_m3")
    if threshold < 0:
        raise ValueError("overlap_threshold_m3 must be nonnegative")
    axis = _unit(_vector(swing_axis, 3, "swing_axis"), "swing_axis")
    if (grip_m is None) == (grip_node is None):
        raise ValueError("supply exactly one of grip_m and grip_node")

    path = Path(glb)
    doc, binary = parse_glb_bytes(
        path.read_bytes(), json_loader=lambda s: json.loads(s, object_pairs_hook=_unique_fields)
    )
    reader = Validator(path, doc, binary)
    try:
        nodes = doc["nodes"]
        parent, world = scene(doc)
        node_linear, node_terms = _hierarchy(nodes, parent, world)
    except (KeyError, IndexError, TypeError, AttributeError) as error:
        raise ValueError(f"invalid GLB scene ({error})") from error
    if grip_node is not None:
        grip_index = _node_index(nodes, world, grip_node)
        grip_terms = tuple(tuple(t[i] for t in node_terms[grip_index]) for i in range(3))
        grip = _vector(tuple(map(math.fsum, grip_terms)), 3, "grip_m")
    else:
        grip = _vector(grip_m, 3, "grip_m")
        grip_terms = tuple((x,) for x in grip)

    measured, surfaces, warnings, local = [], [], [], []
    origin_terms = None
    for i, record in enumerate(parts):
        if not isinstance(record, dict) or record.keys() - {"node", "material", "transform"}:
            raise ValueError(f"parts[{i}] needs node, material and optional transform")
        index = _node_index(nodes, world, record.get("node"))
        node = nodes[index]
        name = node.get("name", "")
        label = f"parts[{i}] node {index} {name!r}"
        material = record.get("material")
        if not isinstance(material, str) or material not in densities:
            raise ValueError(f"{label} has unknown material {material!r}")
        density = densities[material]
        try:
            transform, _ = _affine(record.get("transform", IDENTITY))
            vertices, faces, notices = _geometry(reader, node)
            # Defer both placement and hierarchy translations so large parent or
            # placement offsets cannot round away small child offsets before cancellation.
            t_linear = _linear(transform)
            placed = _from_linear(_mat3_mul(t_linear, node_linear[index]))
            part_terms = (
                transform[12:15],
                *(_mat3_vec(t_linear, step) for step in node_terms[index]),
            )
            props, surface, relative, terms = _measure(
                vertices, faces, density, 1.0, placed, frame, notices,
                translations=part_terms, assembly_origin=origin_terms,
            )
        except (ValueError, KeyError, IndexError, TypeError, AttributeError) as error:
            raise ValueError(f"{label}: {error}") from error
        if origin_terms is None:
            origin_terms = terms
        local.append((props.mass_kg, relative, props.inertia_kg_m2))
        measured.append(Part(index, name, material, density, props))
        surfaces.append(_place(label, surface, relative))
        warnings.extend(f"{label}: {warning}" for warning in props.warnings)

    for a, b in combinations(surfaces, 2):
        warning = _overlap_warning(a, b, threshold)
        if warning:
            warnings.append(warning)
    local.extend((
        p.mass_kg,
        tuple(math.fsum((p.position_m[i], *(-x for x in origin_terms[i]))) for i in range(3)),
        (ZERO, ZERO, ZERO),
    ) for p in points)
    mass, center, tensor, arm = _combine(local, origin_terms, grip_terms)
    perpendicular = _cross(arm, axis)
    swing = _dot(axis, tuple(_dot(row, axis) for row in tensor))
    swing += mass * _dot(perpendicular, perpendicular)
    return ItemProperties(
        frame, mass, center, tensor, *_principal(tensor), grip, axis,
        _number(math.hypot(*arm), "balance_distance_m"), _number(swing, "swing_inertia_kg_m2"),
        tuple(measured), points, threshold, f"sampled {GRID}x{GRID} parallel rays", tuple(warnings),
    )


def _unique_fields(pairs):
    fields = {}
    for key, value in pairs:
        if key in fields:
            raise ValueError(f"duplicate field {key}")
        fields[key] = value
    return fields


def main() -> None:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawTextHelpFormatter
    )
    parser.add_argument("part", help="single shell or GLB assembly JSON file, or - for stdin")
    args = parser.parse_args()
    try:
        if args.part == "-":
            text = sys.stdin.read()
        else:
            text = Path(args.part).read_text(encoding="utf-8")
        part = json.loads(text, object_pairs_hook=_unique_fields)
        if not isinstance(part, dict):
            raise ValueError("expected a part object")
        if "parts" in part:
            if args.part != "-" and isinstance(part.get("glb"), str):
                part["glb"] = Path(args.part).parent / part["glb"]
            result = item_mass(**part)
        else:
            result = solid_mass(**part)
        output = json.dumps(asdict(result), allow_nan=False)
    except (OSError, TypeError, ValueError, OverflowError, RecursionError) as error:
        parser.error(f"{args.part}: {error}")
    print(output)


if __name__ == "__main__":
    main()
