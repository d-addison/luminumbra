#!/usr/bin/env python3
"""Analytic solids, GLB assemblies and malformed mass inputs."""

from __future__ import annotations

from itertools import product
import json
import math
from pathlib import Path
import subprocess
import sys
import tempfile
import tracemalloc
import unittest

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parent / "blender")]
from fixtures.make_fixtures import GlbBuilder, write_glb  # noqa: E402
from solid_mass import IDENTITY, item_mass, solid_mass  # noqa: E402
from validate_glb import parse_glb_bytes  # noqa: E402


CUBE_MM = (
    (-50, -50, -50), (50, -50, -50), (50, 50, -50), (-50, 50, -50),
    (-50, -50, 50), (50, -50, 50), (50, 50, 50), (-50, 50, 50),
)
CUBE_FACES = (
    (0, 2, 1), (0, 3, 2), (4, 5, 6), (4, 6, 7),
    (0, 1, 5), (0, 5, 4), (3, 7, 6), (3, 6, 2),
    (0, 4, 7), (0, 7, 3), (1, 2, 6), (1, 6, 5),
)
PYRAMID = ((0, 0, 0), (2, 0, 0), (2, 3, 0), (0, 3, 0), (0, 0, 4))
PYRAMID_FACES = ((0, 2, 1), (0, 3, 2), (0, 1, 4), (1, 2, 4), (2, 3, 4), (3, 0, 4))
UNIT_CUBE = tuple(tuple(x / 100 for x in v) for v in CUBE_MM)
CAP_FACES = CUBE_FACES[:2] + ((4, 5, 8), (5, 6, 8), (6, 7, 8), (7, 4, 8)) + CUBE_FACES[4:]


def sphere_shell():
    """Inscribe an octahedron, then split and project each face four times."""
    def midpoint(p, q):
        v = tuple(x + y for x, y in zip(p, q))
        return tuple(x / math.hypot(*v) for x in v)

    faces = []
    for i, j, k in product((-1, 1), repeat=3):
        a, b, c = (i, 0, 0), (0, j, 0), (0, 0, k)
        faces.append((a, b, c) if i * j * k > 0 else (b, a, c))
    for _ in range(4):
        finer = []
        for a, b, c in faces:
            d, e, f = midpoint(a, b), midpoint(b, c), midpoint(c, a)
            finer.extend(((a, d, f), (d, b, e), (f, e, c), (d, e, f)))
        faces = finer
    vertices = [p for face in faces for p in face]
    return vertices, [(i, i + 1, i + 2) for i in range(0, len(vertices), 3)]


def diagonal(x, y, z):
    return ((x, 0, 0), (0, y, 0), (0, 0, z))


class MassAssertions(unittest.TestCase):
    def assertVector(self, actual, expected):
        for value, want in zip(actual, expected, strict=True):
            self.assertAlmostEqual(value, want, places=12)

    def assertTensor(self, actual, expected):
        for row, want in zip(actual, expected, strict=True):
            self.assertVector(row, want)

    def assertPrincipal(self, result, moments):
        self.assertVector(result.principal_moments_kg_m2, moments)
        axes = result.principal_axes
        for i, (axis, moment) in enumerate(zip(axes, moments, strict=True)):
            for j, other in enumerate(axes):
                self.assertAlmostEqual(sum(x * y for x, y in zip(axis, other)), int(i == j))
            for row, x in zip(result.inertia_kg_m2, axis, strict=True):
                self.assertAlmostEqual(sum(a * b for a, b in zip(row, axis)), x * moment)


class SolidMassTests(MassAssertions):
    def test_translated_millimetre_cube(self):
        translation = (1.25, -2, 0.075)
        result = solid_mass(
            CUBE_MM, CUBE_FACES, 1000, metres_per_unit=0.001,
            transform=(*IDENTITY[:12], *translation, 1), frame="assembly",
        )
        self.assertEqual(result.frame, "assembly")
        self.assertAlmostEqual(result.volume_m3, 0.001, places=14)
        self.assertAlmostEqual(result.mass_kg, 1.0, places=12)
        self.assertVector(result.center_m, translation)
        self.assertVector(result.first_moment_m4, (0.00125, -0.002, 0.000075))
        self.assertVector(result.first_moment_kg_m, translation)
        moments = (1 / 600,) * 3
        self.assertTensor(result.inertia_kg_m2, diagonal(*moments))
        self.assertPrincipal(result, moments)
        self.assertEqual(result.warnings, ())

    def test_slender_rod_and_rigid_copy(self):
        # A 6 m rod with a 20 by 40 mm rectangular section and mass 12 kg.
        rod = [tuple(x * d for x, d in zip(v, (6, 0.02, 0.04))) for v in UNIT_CUBE]
        moments = (0.002, 36.0016, 36.0004)
        base = solid_mass(rod, CUBE_FACES, 2500)
        self.assertAlmostEqual(base.mass_kg, 12)
        self.assertTensor(base.inertia_kg_m2, diagonal(*moments))
        axes = ((1 / 3, 2 / 3, 2 / 3), (2 / 3, 1 / 3, -2 / 3), (-2 / 3, 2 / 3, -1 / 3))
        rotation = tuple(x for axis in axes for x in (*axis, 0))
        moved = solid_mass(rod, CUBE_FACES, 2500, transform=(*rotation, 2, -4, 0.5, 1))
        self.assertVector(moved.center_m, (2, -4, 0.5))
        expected = [
            [sum(m * a[i] * a[j] for m, a in zip(moments, axes)) for j in range(3)]
            for i in range(3)
        ]
        self.assertTensor(moved.inertia_kg_m2, expected)
        self.assertPrincipal(moved, sorted(moments))

    def test_inscribed_unit_sphere_within_two_percent(self):
        result = solid_mass(*sphere_shell(), 1)
        sphere_mass = 4 * math.pi / 3
        self.assertVector(result.center_m, (0, 0, 0))
        self.assertGreater(result.mass_kg, 0.98 * sphere_mass)
        self.assertLess(result.mass_kg, sphere_mass)
        for moment in result.principal_moments_kg_m2:
            self.assertGreater(moment, 0.98 * 2 * sphere_mass / 5)
            self.assertLess(moment, 2 * sphere_mass / 5)
        self.assertEqual(result.warnings, ())

    def test_oblique_pyramid_rotated_and_scaled(self):
        # Base area 6, height 4. The centroid lies 1/4 of the way to the apex.
        transform = (0, 2, 0, 0, -3, 0, 0, 0, 0, 0, 1, 0, 4, -3, 1, 1)
        result = solid_mass(PYRAMID, PYRAMID_FACES, 2.5, transform=transform)
        self.assertAlmostEqual(result.volume_m3, 48)
        self.assertAlmostEqual(result.mass_kg, 120)
        self.assertVector(result.center_m, (0.625, -1.5, 2))
        self.assertVector(result.first_moment_m4, (30, -72, 96))
        self.assertVector(result.first_moment_kg_m, (75, -180, 240))
        # At height 4h the rectangular slice scales by s = 1-h. Its volume
        # weighting is 3s², giving E[s] = 3/4 and E[s²] = 3/5.
        self.assertTensor(result.inertia_kg_m2, (
            (186, 40.5, -81), (40.5, 649.125, 36), (-81, 36, 691.125),
        ))

    def test_concave_cap_subtracts_volume_and_moment(self):
        # Indent the top by 75 mm, removing a pyramid with one quarter of the mass.
        points = (*CUBE_MM, (0, 0, -25))
        result = solid_mass(points, CAP_FACES, 1000, metres_per_unit=0.001)
        self.assertAlmostEqual(result.mass_kg, 0.75, places=12)
        self.assertVector(result.center_m, (0, 0, -(0.05 - 0.075 / 4) / 3))
        self.assertEqual(result.warnings, ())

    def test_cap_through_opposite_face_is_refused_despite_closed_face_rings(self):
        with self.assertRaisesRegex(ValueError, r"self-intersection at triangles\["):
            solid_mass((*CUBE_MM, (0, 0, -75)), CAP_FACES, 1000, metres_per_unit=0.001)

    def test_valid_thin_solid_is_not_refused_as_self_intersecting(self):
        thin = 1e-12
        transform = (1, 0, 0, 0, 0, 1, 0, 0, 0, 0, thin, 0, 0, 0, 0, 1)
        by_transform = solid_mass(UNIT_CUBE, CUBE_FACES, 1000, transform=transform)
        self.assertAlmostEqual(by_transform.volume_m3, thin, delta=1e-24)
        self.assertAlmostEqual(by_transform.mass_kg, 1000 * thin, delta=1e-21)
        self.assertAlmostEqual(by_transform.inertia_kg_m2[2][2], 1000 * thin / 6, delta=1e-22)

        thin_vertices = [(x, y, z * thin) for x, y, z in UNIT_CUBE]
        by_vertices = solid_mass(thin_vertices, CUBE_FACES, 1000)
        self.assertAlmostEqual(by_vertices.volume_m3, thin, delta=1e-24)
        self.assertAlmostEqual(by_vertices.mass_kg, 1000 * thin, delta=1e-21)
        self.assertAlmostEqual(by_vertices.inertia_kg_m2[2][2], 1000 * thin / 6, delta=1e-22)
        with self.assertRaisesRegex(ValueError, r"self-intersection at triangles\["):
            solid_mass((*thin_vertices, (0, 0, -0.75 * thin)), CAP_FACES, 1000)

    def test_far_origin_baked_into_vertices(self):
        offset = (10**12, -(10**12), 2 * 10**12)
        points = [tuple(x + t for x, t in zip(p, offset)) for p in CUBE_MM]
        result = solid_mass(points, CUBE_FACES, 1000, metres_per_unit=0.001)
        self.assertAlmostEqual(result.mass_kg, 1, places=12)
        self.assertTensor(result.inertia_kg_m2, diagonal(1 / 600, 1 / 600, 1 / 600))
        for x, t in zip(result.center_m, offset, strict=True):
            self.assertAlmostEqual(x, t * 0.001, delta=1e-6)

    def test_large_translation_cancels_before_adding_centroid_offset(self):
        shift = 2**52
        points = [tuple(x + shift for x in p) for p in PYRAMID]
        transform = (*IDENTITY[:12], -shift, -shift, -shift, 1)
        result = solid_mass(points, PYRAMID_FACES, 1, transform=transform)
        self.assertVector(result.center_m, (0.75, 1.125, 1))

    def test_split_seams_in_metres_and_a_real_gap(self):
        points = [tuple(x / 1000 for x in CUBE_MM[i]) for face in CUBE_FACES for i in face]
        faces = [(i, i + 1, i + 2) for i in range(0, len(points), 3)]
        result = solid_mass(points, iter(faces), 600)
        self.assertAlmostEqual(result.mass_kg, 0.6, places=12)
        self.assertVector(result.center_m, (0, 0, 0))
        points[0] = (-0.05, -0.05, -0.0500001)
        with self.assertRaisesRegex(ValueError, "open edge"):
            solid_mass(points, faces, 600)


def cube_glb(path, *, collapsed=False, cube=UNIT_CUBE):
    """One cube split across indexed and unindexed draws, instanced under a parent."""
    builder = GlbBuilder()
    vertices = [x for v in cube for x in v]
    indices = [i for f in CUBE_FACES[:6] for i in f]
    if collapsed:
        indices.extend((0, 1, 1))
    soup = [x for f in CUBE_FACES[6:] for i in f for x in cube[i]]
    pos = builder.accessor("f", vertices, "VEC3", 5126, count=8)
    idx = builder.accessor("H", indices, "SCALAR", 5123, count=len(indices))
    rest = builder.accessor("f", soup, "VEC3", 5126, count=len(soup) // 3)
    q = math.sqrt(0.5)
    document = {
        "asset": {"version": "2.0"},
        "scenes": [{"nodes": [0, 4]}],
        "nodes": [
            {"translation": [1, 0.5, 0], "children": [1, 2, 3]},
            {"mesh": 0, "name": "foot", "scale": [2, 1, 1]},
            {"mesh": 0, "name": "post", "translation": [-0.5, 1.5, 0],
             "rotation": [0, 0, q, q], "scale": [2, 1, 1]},
            {"name": "handle", "translation": [-1, -0.5, 0]},
            {"mesh": 0, "name": "unit"},
            {"mesh": 0, "name": "foot"},  # Unselected level of detail.
        ],
        "meshes": [{"primitives": [
            {"attributes": {"POSITION": pos}, "indices": idx},
            {"attributes": {"POSITION": rest}},
        ]}],
        "accessors": builder.accessors,
        "bufferViews": builder.views,
        "buffers": [{}],
    }
    write_glb(path, document, bytes(builder.binary))


class ItemMassTests(MassAssertions):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.glb = Path(directory.name) / "boxes.glb"
        cube_glb(self.glb)
        self.item = {
            "glb": str(self.glb),
            "densities_kg_m3": {"light": 1, "heavy": 2},
            "parts": [{"node": "foot", "material": "light"}, {"node": 2, "material": "heavy"}],
            "grip_node": "handle",
            "swing_axis": [0, 0, 5],
        }

    def test_two_box_l_and_its_rigid_copy(self):
        # Foot [0,2] x [0,1], post [0,1] x [1,3], both one metre deep.
        result = item_mass(**self.item)
        self.assertEqual(result.warnings, ())
        foot, post = (p.properties for p in result.parts)
        self.assertVector(foot.center_m, (1, 0.5, 0))
        self.assertVector(post.center_m, (0.5, 2, 0))
        self.assertTensor(foot.inertia_kg_m2, diagonal(1 / 3, 5 / 6, 5 / 6))
        self.assertTensor(post.inertia_kg_m2, diagonal(5 / 3, 2 / 3, 5 / 3))
        self.assertAlmostEqual(result.mass_kg, 6)
        self.assertVector(result.center_m, (2 / 3, 1.5, 0))
        self.assertTensor(result.inertia_kg_m2, ((5, 1, 0), (1, 11 / 6, 0), (0, 0, 35 / 6)))
        eig = ((41 - math.sqrt(505)) / 12, (41 + math.sqrt(505)) / 12, 35 / 6)
        self.assertPrincipal(result, eig)
        self.assertVector(result.grip_m, (0, 0, 0))
        self.assertVector(result.swing_axis, (0, 0, 1))
        self.assertAlmostEqual(result.balance_distance_m, math.sqrt(97) / 6)
        self.assertAlmostEqual(result.swing_inertia_kg_m2, 22)
        diagonal_swing = item_mass(**(self.item | {"swing_axis": [1, 1, 0]}))
        self.assertAlmostEqual(diagonal_swing.swing_inertia_kg_m2, 6.5)

        transform = (0, 1, 0, 0, -1, 0, 0, 0, 0, 0, 1, 0, 4, -3, 5, 1)
        for part in self.item["parts"]:
            part["transform"] = transform
        self.item.pop("grip_node")
        moved = item_mass(**self.item, grip_m=(4, -3, 5))
        self.assertVector(moved.center_m, (2.5, -7 / 3, 5))
        self.assertTensor(moved.inertia_kg_m2, ((11 / 6, -1, 0), (-1, 5, 0), (0, 0, 35 / 6)))
        self.assertPrincipal(moved, eig)
        self.assertAlmostEqual(moved.swing_inertia_kg_m2, 22)

    def test_point_allowance_and_oblique_axis(self):
        self.item.update(parts=[{"node": "unit", "material": "light"}], swing_axis=[2, 2, 0])
        self.item["allowances"] = [{"name": "socket", "mass_kg": 1, "position_m": [2, 0, 0]}]
        result = item_mass(**self.item)
        self.assertAlmostEqual(result.mass_kg, 2)
        self.assertVector(result.center_m, (1, 0, 0))
        self.assertTensor(result.inertia_kg_m2, diagonal(1 / 6, 13 / 6, 13 / 6))
        self.assertAlmostEqual(result.balance_distance_m, 1)
        self.assertAlmostEqual(result.swing_inertia_kg_m2, 13 / 6)

    def test_subunit_centers_survive_distant_assembly_translation(self):
        cube_glb(self.glb, cube=[(x + 0.5, y, z) for x, y, z in UNIT_CUBE])
        shift = 2**52
        first = dict(node="unit", material="light", transform=(*IDENTITY[:12], shift, 0, 0, 1))
        self.item.pop("grip_node")
        self.item.update(parts=[first], grip_m=(shift, 0, 0))
        result = item_mass(**self.item)
        self.assertAlmostEqual(result.balance_distance_m, 0.5)
        self.assertAlmostEqual(result.swing_inertia_kg_m2, 5 / 12)

        # Two adjacent cubes and a point mass on the shared face.
        self.item["parts"].append(dict(first, transform=(*IDENTITY[:12], shift + 1, 0, 0, 1)))
        self.item["allowances"] = [dict(mass_kg=1, position_m=(shift + 1, 0, 0))]
        result = item_mass(**self.item)
        self.assertEqual(result.warnings, ())
        self.assertEqual(result.center_m, (shift + 1, 0, 0))
        self.assertAlmostEqual(result.balance_distance_m, 1)
        self.assertAlmostEqual(result.inertia_kg_m2[2][2], 5 / 6)
        self.assertAlmostEqual(result.swing_inertia_kg_m2, 23 / 6)

    def test_distant_placement_preserves_fractional_node_translation(self):
        shift = 2**52
        self.item.pop("grip_node")
        self.item["parts"] = [dict(node=2, material="light",
                                   transform=(*IDENTITY[:12], shift, 0, 0, 1))]
        result = item_mass(**self.item, grip_m=(shift, 2, 0))
        self.assertAlmostEqual(result.balance_distance_m, 0.5)
        self.assertAlmostEqual(result.swing_inertia_kg_m2, 5 / 6 + 0.5)

    def test_distant_parent_hierarchy_preserves_small_child_translation(self):
        builder = GlbBuilder()
        vertices = [x for v in UNIT_CUBE for x in v]
        indices = [i for f in CUBE_FACES for i in f]
        pos = builder.accessor("f", vertices, "VEC3", 5126, count=8)
        idx = builder.accessor("H", indices, "SCALAR", 5123, count=len(indices))
        shift = float(2**43)
        delta = float(2**-10)
        q = math.sqrt(0.5)
        document = {
            "asset": {"version": "2.0"},
            "scenes": [{"nodes": [0, 2]}],
            "nodes": [
                {"name": "parent", "translation": [shift, 0, 0], "children": [1]},
                {"name": "child", "mesh": 0, "translation": [delta, 0, 0]},
                {"name": "rot_parent", "translation": [shift, shift, 0],
                 "rotation": [0, 0, q, q], "children": [3]},
                {"name": "rot_child", "mesh": 0, "translation": [delta, 0, 0]},
            ],
            "meshes": [{"primitives": [{"attributes": {"POSITION": pos}, "indices": idx}]}],
            "accessors": builder.accessors,
            "bufferViews": builder.views,
            "buffers": [{}],
        }
        path = self.glb.with_name("distant_hierarchy.glb")
        write_glb(path, document, bytes(builder.binary))
        for grip, part, radial in (("parent", "child", 0), ("rot_parent", "rot_child", delta)):
            with self.subTest(grip=grip, part=part):
                result = item_mass(
                    path, [{"node": part, "material": "unit"}], {"unit": 1.0},
                    grip_node=grip, swing_axis=[1, 0, 0],
                )
                self.assertAlmostEqual(result.balance_distance_m, delta, places=15)
                self.assertAlmostEqual(result.swing_inertia_kg_m2, 1 / 6 + radial**2, places=15)

    def test_deep_translated_chain_uses_linear_storage(self):
        doc, binary = parse_glb_bytes(self.glb.read_bytes())
        # A long branch outside the chosen assembly must not materialize
        # one copy of every path prefix. Compare peaks at four times the depth.
        start = len(doc["nodes"])
        doc["scenes"][0]["nodes"].append(start)
        peaks = []
        for depth in (512, 2048):
            doc["nodes"][start:] = [
                {"translation": [1, 0, 0], "children": [i + 1]}
                for i in range(start, start + depth)
            ] + [{}]
            write_glb(self.glb, doc, binary)
            tracemalloc.start()
            try:
                result = item_mass(**self.item)
                peaks.append(tracemalloc.get_traced_memory()[1])
            finally:
                tracemalloc.stop()
            self.assertAlmostEqual(result.swing_inertia_kg_m2, 22)
        self.assertLess(peaks[1], 7 * peaks[0], peaks)

    def test_finite_allowances_overflow_combined_mass(self):
        self.item["allowances"] = [dict(mass_kg=1e308, position_m=[0, 0, 0])] * 2
        with self.assertRaisesRegex(ValueError, "mass_kg"):
            item_mass(**self.item)

    def test_sampled_overlap_threshold_containment_and_rotated_miss(self):
        first = {"node": "unit", "material": "light"}
        second = dict(first, transform=(*IDENTITY[:12], 0.75, 0, 0, 1))
        self.item["parts"] = [first, second]
        result = item_mass(**self.item, overlap_threshold_m3=0.249)
        self.assertIn("overlap (sampled 0.25", " ".join(result.warnings))
        self.assertEqual(result.mass_kg, 2)
        self.assertEqual(item_mass(**self.item, overlap_threshold_m3=0.25).warnings, ())
        second["transform"] = (0.5, 0, 0, 0, 0, 0.5, 0, 0, 0, 0, 0.5, 0, 0, 0, 0, 1)
        self.assertIn("sampled 0.125", " ".join(item_mass(**self.item).warnings))
        # The rotated boxes' bounds overlap but there is a gap along local Y.
        rotation = (0.6, 0.8, 0, 0, -0.8, 0.6, 0, 0, 0, 0, 1, 0)
        first["transform"] = (*rotation, 0, 0, 0, 1)
        second["transform"] = (*rotation, -0.88, 0.66, 0, 1)
        self.assertEqual(item_mass(**self.item, overlap_threshold_m3=0).warnings, ())

    def test_collapsed_export_triangle_is_reported(self):
        cube_glb(self.glb, collapsed=True)
        result = item_mass(**self.item)
        self.assertIn("skipped 1 collapsed", result.warnings[0])
        self.assertAlmostEqual(result.mass_kg, 6)

    def test_invalid_item_arguments(self):
        for changes, reason in (
            ({"swing_axis": [0, 0, 0]}, "swing_axis"),
            ({"grip_m": [0, 0, 0]}, "exactly one"),
            ({"grip_node": "missing"}, "unknown node"),
            ({"overlap_threshold_m3": -1}, "threshold"),
            ({"densities_kg_m3": {"light": 1}}, "unknown material"),
            ({"parts": [{"node": 5, "material": "light"}]}, "unknown node"),
            ({"parts": [{"node": 3, "material": "light"}]}, "needs a mesh"),
            ({"parts": [{"node": 1, "material": "light", "density_kg_m3": 2}]}, "parts"),
            ({"allowances": [{"mass_kg": -1, "position_m": [0, 0, 0]}]}, "mass_kg"),
            ({"allowances": [{"mass_kg": 1}]}, "position_m"),
        ):
            with self.subTest(changes=changes), self.assertRaisesRegex(ValueError, reason):
                item_mass(**(self.item | changes))

    def test_one_json_resolves_relative_glb(self):
        path = self.glb.with_suffix(".json")
        self.item["glb"] = self.glb.name
        path.write_text(json.dumps(self.item), encoding="utf-8")
        result = subprocess.run(
            [sys.executable, "-I", "-B", str(HERE / "solid_mass.py"), str(path)],
            capture_output=True, encoding="utf-8", check=False,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        report = json.loads(result.stdout)
        self.assertEqual(report["schema"], "luminumbra.item_mass.v1")
        self.assertEqual([p["node"] for p in report["parts"]], [1, 2])
        self.assertAlmostEqual(report["swing_inertia_kg_m2"], 22)


class RefusalTests(unittest.TestCase):
    def test_reversed_shell(self):
        with self.assertRaisesRegex(ValueError, "reversed winding"):
            solid_mass(CUBE_MM, ((c, b, a) for a, b, c in CUBE_FACES), 1000)

    def test_flipped_face_open_edge_and_overused_edge(self):
        with self.assertRaisesRegex(ValueError, r"triangles\[.*inconsistent winding"):
            solid_mass(CUBE_MM, ((0, 1, 2), *CUBE_FACES[1:]), 1000)
        with self.assertRaisesRegex(ValueError, r"triangles\[.*open edge"):
            solid_mass(CUBE_MM, CUBE_FACES[1:], 1000)
        with self.assertRaisesRegex(ValueError, r"triangles\[12\].*non-manifold"):
            solid_mass(CUBE_MM, (*CUBE_FACES, CUBE_FACES[0]), 1000)

    def test_two_shells_separate_or_touching_at_one_vertex(self):
        faces = CUBE_FACES + tuple(tuple(i + 8 for i in f) for f in CUBE_FACES)
        for shift, reason in ((200, "disconnected shell"), (100, "multiple face rings")):
            with self.subTest(shift=shift), self.assertRaisesRegex(ValueError, reason):
                other = [tuple(x + shift for x in p) for p in CUBE_MM]
                solid_mass([*CUBE_MM, *other], faces, 1000)

    def test_flat_shell_and_collinear_face(self):
        with self.assertRaisesRegex(ValueError, "zero signed volume"):
            solid_mass((*PYRAMID[:4], (1, 1, 0)), PYRAMID_FACES, 1)
        with self.assertRaisesRegex(ValueError, r"triangles\[2\].*zero area"):
            solid_mass((*PYRAMID[:4], (1, 0, 0)), PYRAMID_FACES, 1)

    def test_missing_and_invalid_geometry(self):
        for points, faces, reason in (
            ([], [], "vertices"),
            (PYRAMID, [], "triangles"),
            (PYRAMID, [(0, 1)], r"triangles\[0\].*3 entries"),
            (PYRAMID, [(1, 2, 1)], r"triangles\[0\].*repeats"),
            ([(1, 2)], [], r"vertices\[0\].*3 entries"),
            ([(1, math.inf, 3)], [], r"vertices\[0\]\[1\].*finite"),
        ):
            with self.subTest(reason=reason), self.assertRaisesRegex(ValueError, reason):
                solid_mass(points, faces, 1)
        for bad in (-1, len(PYRAMID), 2.0, True):
            with self.subTest(index=bad):
                with self.assertRaisesRegex(ValueError, r"triangles\[0\]\[2\]"):
                    solid_mass(PYRAMID, [(0, 1, bad)], 1)

    def test_invalid_density_and_source_units(self):
        for bad in (0, -1, math.nan, math.inf, False, "1"):
            with self.subTest(value=bad):
                with self.assertRaisesRegex(ValueError, "density_kg_m3"):
                    solid_mass(PYRAMID, PYRAMID_FACES, bad)
                with self.assertRaisesRegex(ValueError, "metres_per_unit"):
                    solid_mass(PYRAMID, PYRAMID_FACES, 1, metres_per_unit=bad)

    def test_transform_must_preserve_orientation_and_be_affine(self):
        for matrix, reason in (
            (IDENTITY[:-1], "transform.*16"),
            ((*IDENTITY[:12], math.nan, 0, 0, 1), r"transform\[12\].*finite"),
            ((*IDENTITY[:3], 2, *IDENTITY[4:]), "transform.*affine"),
            ((0, *IDENTITY[1:]), "transform determinant"),
            ((-1, *IDENTITY[1:]), "transform determinant"),
        ):
            with self.subTest(matrix=matrix), self.assertRaisesRegex(ValueError, reason):
                solid_mass(PYRAMID, PYRAMID_FACES, 1, transform=matrix)


class CommandLineTests(unittest.TestCase):
    def run_tool(self, text):
        return subprocess.run(
            [sys.executable, "-I", "-B", str(HERE / "solid_mass.py"), "-"],
            input=text, capture_output=True, encoding="utf-8", check=False,
        )

    def test_versioned_result(self):
        part = dict(vertices=PYRAMID, triangles=PYRAMID_FACES, density_kg_m3=4)
        result = self.run_tool(json.dumps(part))
        self.assertEqual(result.returncode, 0, result.stderr)
        record = json.loads(result.stdout)
        self.assertEqual(record["schema"], "luminumbra.solid_mass.v1")
        self.assertEqual(record["frame"], "local")
        self.assertAlmostEqual(record["mass_kg"], 32)

    def test_deep_crossing_cannot_publish_negative_inertia(self):
        part = dict(vertices=(*UNIT_CUBE, (0, 0, -2)), triangles=CAP_FACES, density_kg_m3=1)
        result = self.run_tool(json.dumps(part))
        self.assertEqual(result.returncode, 2)
        self.assertIn("self-intersection", result.stderr)
        self.assertEqual(result.stdout, "")

    def test_conflicting_density_is_refused(self):
        part = json.dumps(dict(vertices=PYRAMID, triangles=PYRAMID_FACES, density_kg_m3=4))
        result = self.run_tool(part[:-1] + ', "density_kg_m3": 2}')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("duplicate field density_kg_m3", result.stderr)
        deep = self.run_tool("[" * 12000 + "]" * 12000)
        self.assertEqual(deep.returncode, 2)
        self.assertNotIn("Traceback", deep.stderr)
        self.assertEqual(result.stdout, "")


if __name__ == "__main__":
    unittest.main()
