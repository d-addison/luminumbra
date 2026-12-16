#!/usr/bin/env python3
"""Offline validator for a fracture set: a fragment GLB plus its sidecar.

Contract (luminumbra.fracture.v1), see docs/destruction.md:

* The GLB has one scene with one root node. Every child of the root is a
  fragment: a leaf node named ``frag_<id>`` that carries a mesh and, as its
  translation/rotation, the fragment's rest pose in the intact object's space.
* The sidecar ``<stem>.fracture.json`` carries everything glTF cannot carry
  without extensions or extras: stable ids, stage, grounding, physical material
  ids, collider boxes, masses, support links and the terrain carve footprint.
* glTF extras are neither required nor read; the sidecar is the only source.

Exit codes: 0 valid, 1 findings, 2 usage or unreadable input.
Standard library only; the GLB itself is first checked by validate_glb.py.
"""

from __future__ import annotations

import hashlib
import json
import math
import re
import sys
from collections import deque
from pathlib import Path
from typing import Any, Iterable

sys.path.insert(0, str(Path(__file__).resolve().parent))
import validate_glb  # noqa: E402

SCHEMA_ID = "luminumbra.fracture.v1"
# Count budgets. Keep in sync with FractureLimits in the C++ loader and with
# docs/schemas/fracture-sidecar.v1.schema.json; test_validate_fracture.py pins them.
MAX_FRAGMENTS = 64
MAX_LINKS = 256
MAX_CARVE_SPHERES = 4
MAX_SIDECAR_BYTES = 256 * 1024
MAX_GLB_BYTES = 16 * 1024 * 1024
MIN_STRENGTH, MAX_STRENGTH = 1, 1000
MIN_DENSITY, MAX_DENSITY = 50, 20000
MIN_MASS_G, MAX_MASS_G = 1, 2_000_000
MIN_HALF_EXTENT, MAX_HALF_EXTENT = 0.01, 4.0
MAX_CENTER = 16.0
MIN_CARVE_RADIUS, MAX_CARVE_RADIUS = 0.1, 2.0
COLLIDER_MESH_TOLERANCE = 0.05
STAGES = ("crack", "break")
FRAGMENT_ID = re.compile(r"^[a-z0-9][a-z0-9_]{0,27}$")
MATERIAL_ID = re.compile(r"^[a-z][a-z0-9_]{0,63}$")
SHA256_HEX = re.compile(r"^[0-9a-f]{64}$")
NODE_PREFIX = "frag_"

TOP_KEYS = {"schema", "glb_sha256", "root", "density_kg_m3", "fragments", "links", "carve"}
FRAGMENT_KEYS = {
    "id",
    "stage",
    "grounded",
    "material_id",
    "interior_material_id",
    "collider",
    "mass_g",
}
COLLIDER_KEYS = {"center", "half_extents"}
LINK_KEYS = {"a", "b", "strength"}
CARVE_KEYS = {"spheres"}
SPHERE_KEYS = {"center", "radius"}


class Findings:
    def __init__(self) -> None:
        self.items: list[dict[str, Any]] = []

    def add(self, rule_id: str, message: str, where: str | None = None) -> None:
        self.items.append(
            {"rule_id": rule_id, "severity": "error", "message": message, "where": where}
        )


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _is_number(value: Any) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value)


def _vec3(value: Any) -> bool:
    return isinstance(value, list) and len(value) == 3 and all(_is_number(v) for v in value)


def _closed_keys(findings: Findings, value: dict[str, Any], allowed: set[str], where: str) -> None:
    for key in sorted(set(value) - allowed):
        findings.add("sidecar.unknown_key", f"unknown key {key!r}", where)


def check_sidecar(sidecar: Any, findings: Findings, glb_bytes: bytes | None) -> list[dict[str, Any]]:
    """Validate the sidecar alone. Returns the usable fragment list (maybe empty)."""
    if not isinstance(sidecar, dict):
        findings.add("sidecar.shape", "sidecar root must be an object")
        return []
    _closed_keys(findings, sidecar, TOP_KEYS, "$")
    if sidecar.get("schema") != SCHEMA_ID:
        findings.add("sidecar.schema", f"schema must be {SCHEMA_ID!r}", "schema")
    root = sidecar.get("root")
    if not isinstance(root, str) or not root or len(root) > 64:
        findings.add("sidecar.root", "root must be a non-empty node name of at most 64 bytes", "root")
    digest = sidecar.get("glb_sha256")
    if digest is not None:
        if not isinstance(digest, str) or not SHA256_HEX.match(digest):
            findings.add("sidecar.glb_sha256", "glb_sha256 must be 64 lowercase hex digits", "glb_sha256")
        elif glb_bytes is not None and hashlib.sha256(glb_bytes).hexdigest() != digest:
            findings.add("sidecar.glb_sha256_mismatch", "glb_sha256 does not match the GLB bytes", "glb_sha256")
    density = sidecar.get("density_kg_m3")
    if density is not None and not (_is_int(density) and MIN_DENSITY <= density <= MAX_DENSITY):
        findings.add(
            "sidecar.density",
            f"density_kg_m3 must be an integer in [{MIN_DENSITY}, {MAX_DENSITY}]",
            "density_kg_m3",
        )

    raw_fragments = sidecar.get("fragments")
    if not isinstance(raw_fragments, list) or not raw_fragments:
        findings.add("sidecar.fragments", "fragments must be a non-empty array", "fragments")
        return []
    if len(raw_fragments) > MAX_FRAGMENTS:
        findings.add(
            "fracture.too_many_fragments",
            f"{len(raw_fragments)} fragments exceed the cap of {MAX_FRAGMENTS}",
            "fragments",
        )
    fragments: list[dict[str, Any]] = []
    seen: set[str] = set()
    previous_id: str | None = None
    for index, fragment in enumerate(raw_fragments[: MAX_FRAGMENTS + 1]):
        where = f"fragments[{index}]"
        if not isinstance(fragment, dict):
            findings.add("sidecar.fragment_shape", "fragment must be an object", where)
            continue
        _closed_keys(findings, fragment, FRAGMENT_KEYS, where)
        fragment_id = fragment.get("id")
        if not isinstance(fragment_id, str) or not FRAGMENT_ID.match(fragment_id):
            findings.add("fracture.fragment_id", f"id must match {FRAGMENT_ID.pattern}", where)
            continue
        if fragment_id in seen:
            findings.add("fracture.duplicate_fragment", f"duplicate fragment id {fragment_id!r}", where)
            continue
        seen.add(fragment_id)
        if previous_id is not None and fragment_id < previous_id:
            findings.add(
                "fracture.fragments_unsorted",
                "fragments must be sorted ascending by id (the id order is the spawn order)",
                where,
            )
        previous_id = fragment_id
        if fragment.get("stage") not in STAGES:
            findings.add("fracture.stage", f"stage must be one of {list(STAGES)}", where)
        if not isinstance(fragment.get("grounded"), bool):
            findings.add("fracture.grounded", "grounded must be a boolean", where)
        for key in ("material_id", "interior_material_id"):
            value = fragment.get(key)
            if key == "interior_material_id" and value is None:
                continue
            if not isinstance(value, str) or not MATERIAL_ID.match(value):
                findings.add("fracture.material_id", f"{key} must match {MATERIAL_ID.pattern}", where)
        mass = fragment.get("mass_g")
        if mass is not None and not (_is_int(mass) and MIN_MASS_G <= mass <= MAX_MASS_G):
            findings.add(
                "fracture.mass",
                f"mass_g must be an integer in [{MIN_MASS_G}, {MAX_MASS_G}]",
                where,
            )
        collider = fragment.get("collider")
        if not isinstance(collider, dict):
            findings.add("fracture.collider", "collider must be an object", where)
        else:
            _closed_keys(findings, collider, COLLIDER_KEYS, where + ".collider")
            center, half = collider.get("center"), collider.get("half_extents")
            if not _vec3(center) or any(abs(v) > MAX_CENTER for v in center):
                findings.add("fracture.collider", f"collider.center must be 3 numbers within +/-{MAX_CENTER} m", where)
            if not _vec3(half) or any(not MIN_HALF_EXTENT <= v <= MAX_HALF_EXTENT for v in half):
                findings.add(
                    "fracture.collider",
                    f"collider.half_extents must be 3 numbers in [{MIN_HALF_EXTENT}, {MAX_HALF_EXTENT}] m",
                    where,
                )
        fragments.append(fragment)
    if not any(fragment.get("grounded") is True for fragment in fragments):
        findings.add("fracture.no_grounded", "at least one fragment must be grounded", "fragments")

    _check_links(sidecar.get("links"), fragments, findings)
    _check_carve(sidecar.get("carve"), findings)
    return fragments


def _check_links(raw_links: Any, fragments: list[dict[str, Any]], findings: Findings) -> None:
    ids = {fragment["id"] for fragment in fragments if isinstance(fragment.get("id"), str)}
    if not isinstance(raw_links, list):
        findings.add("sidecar.links", "links must be an array", "links")
        return
    if len(raw_links) > MAX_LINKS:
        findings.add("fracture.too_many_links", f"{len(raw_links)} links exceed the cap of {MAX_LINKS}", "links")
    adjacency: dict[str, list[str]] = {fragment_id: [] for fragment_id in ids}
    seen: set[tuple[str, str]] = set()
    previous: tuple[str, str] | None = None
    for index, link in enumerate(raw_links[: MAX_LINKS + 1]):
        where = f"links[{index}]"
        if not isinstance(link, dict):
            findings.add("sidecar.link_shape", "link must be an object", where)
            continue
        _closed_keys(findings, link, LINK_KEYS, where)
        a, b, strength = link.get("a"), link.get("b"), link.get("strength")
        if not isinstance(a, str) or not isinstance(b, str) or a not in ids or b not in ids:
            findings.add("fracture.link_endpoint", "link endpoints must name existing fragments", where)
            continue
        if not a < b:
            findings.add("fracture.link_order", "link endpoints must satisfy a < b (undirected, normalised)", where)
            continue
        if not (_is_int(strength) and MIN_STRENGTH <= strength <= MAX_STRENGTH):
            findings.add(
                "fracture.link_strength",
                f"strength must be an integer in [{MIN_STRENGTH}, {MAX_STRENGTH}]",
                where,
            )
        if (a, b) in seen:
            findings.add("fracture.duplicate_link", f"duplicate link {a}-{b}", where)
            continue
        if previous is not None and (a, b) < previous:
            findings.add("fracture.links_unsorted", "links must be sorted ascending by (a, b)", where)
        previous = (a, b)
        seen.add((a, b))
        adjacency[a].append(b)
        adjacency[b].append(a)
    # Every fragment must hang off a grounded one, or the object collapses at tick zero.
    grounded = [f["id"] for f in fragments if f.get("grounded") is True and f.get("id") in ids]
    reached = set(grounded)
    queue = deque(grounded)
    while queue:
        current = queue.popleft()
        for neighbour in adjacency.get(current, []):
            if neighbour not in reached:
                reached.add(neighbour)
                queue.append(neighbour)
    for fragment_id in sorted(ids - reached):
        findings.add(
            "fracture.unsupported_at_rest",
            f"fragment {fragment_id!r} has no link path to a grounded fragment",
            "links",
        )


def _check_carve(carve: Any, findings: Findings) -> None:
    if carve is None:
        return
    if not isinstance(carve, dict):
        findings.add("sidecar.carve", "carve must be an object", "carve")
        return
    _closed_keys(findings, carve, CARVE_KEYS, "carve")
    spheres = carve.get("spheres")
    if not isinstance(spheres, list) or not 1 <= len(spheres) <= MAX_CARVE_SPHERES:
        findings.add(
            "fracture.carve",
            f"carve.spheres must hold 1..{MAX_CARVE_SPHERES} spheres",
            "carve",
        )
        return
    for index, sphere in enumerate(spheres):
        where = f"carve.spheres[{index}]"
        if not isinstance(sphere, dict):
            findings.add("fracture.carve", "sphere must be an object", where)
            continue
        _closed_keys(findings, sphere, SPHERE_KEYS, where)
        radius = sphere.get("radius")
        if not _vec3(sphere.get("center")) or any(abs(v) > MAX_CENTER for v in sphere["center"]):
            findings.add("fracture.carve", f"sphere centre must be 3 numbers within +/-{MAX_CENTER} m", where)
        if not _is_number(radius) or not MIN_CARVE_RADIUS <= radius <= MAX_CARVE_RADIUS:
            findings.add(
                "fracture.carve",
                f"sphere radius must be in [{MIN_CARVE_RADIUS}, {MAX_CARVE_RADIUS}] m",
                where,
            )


def _position_bounds(document: dict[str, Any], mesh_index: int) -> tuple[list[float], list[float]] | None:
    mesh = document["meshes"][mesh_index]
    low = [math.inf] * 3
    high = [-math.inf] * 3
    for primitive in mesh.get("primitives", []):
        accessor_index = primitive.get("attributes", {}).get("POSITION")
        accessors = document.get("accessors", [])
        if not _is_int(accessor_index) or not 0 <= accessor_index < len(accessors):
            return None
        accessor = accessors[accessor_index]
        a_min, a_max = accessor.get("min"), accessor.get("max")
        if not _vec3(a_min) or not _vec3(a_max):
            return None
        low = [min(x, y) for x, y in zip(low, a_min)]
        high = [max(x, y) for x, y in zip(high, a_max)]
    if low[0] == math.inf:
        return None
    return low, high


def check_glb_structure(
    document: dict[str, Any], fragments: list[dict[str, Any]], root_name: Any, findings: Findings
) -> None:
    scenes, nodes = document.get("scenes"), document.get("nodes")
    if not isinstance(scenes, list) or len(scenes) != 1 or not isinstance(nodes, list):
        findings.add("fracture.scene", "the GLB must hold exactly one scene and a node array")
        return
    roots = scenes[0].get("nodes") if isinstance(scenes[0], dict) else None
    if not isinstance(roots, list) or len(roots) != 1 or not _is_int(roots[0]):
        findings.add("fracture.root", "the scene must list exactly one root node")
        return
    if not 0 <= roots[0] < len(nodes) or not isinstance(nodes[roots[0]], dict):
        findings.add("fracture.root", "the scene root index is out of range")
        return
    root = nodes[roots[0]]
    if root.get("name") != root_name:
        findings.add("fracture.root", f"root node is named {root.get('name')!r}, sidecar says {root_name!r}")
    if "mesh" in root or "skin" in root or "camera" in root:
        findings.add("fracture.root", "the root node must be an empty transform")
    if "matrix" in root or any(key in root for key in ("translation", "rotation", "scale")):
        findings.add("fracture.root_transform", "the root node must carry no transform (identity)")
    children = root.get("children")
    if not isinstance(children, list) or not children:
        findings.add("fracture.root", "the root node must have fragment children")
        return
    if len(nodes) != len(children) + 1:
        findings.add(
            "fracture.extra_nodes",
            "the GLB must contain only the root and its fragment nodes",
        )
    by_id = {fragment["id"]: fragment for fragment in fragments if isinstance(fragment.get("id"), str)}
    meshes = document.get("meshes", [])
    found: set[str] = set()
    for child_index in children:
        if not _is_int(child_index) or not 0 <= child_index < len(nodes):
            findings.add("fracture.node", "child node index out of range")
            continue
        node = nodes[child_index]
        name = node.get("name")
        if not isinstance(name, str) or not name.startswith(NODE_PREFIX):
            findings.add("fracture.node_name", f"fragment node name {name!r} must start with {NODE_PREFIX!r}")
            continue
        fragment_id = name[len(NODE_PREFIX) :]
        if fragment_id in found:
            findings.add("fracture.duplicate_node", f"duplicate fragment node {name!r}")
            continue
        found.add(fragment_id)
        fragment = by_id.get(fragment_id)
        if fragment is None:
            findings.add("fracture.node_unlisted", f"node {name!r} has no sidecar fragment")
            continue
        if node.get("children"):
            findings.add("fracture.node_children", f"fragment node {name!r} must be a leaf")
        for key in ("skin", "camera", "matrix", "scale"):
            if key in node:
                findings.add("fracture.node_transform", f"fragment node {name!r} must not use {key!r}")
        mesh_index = node.get("mesh")
        if not _is_int(mesh_index) or not 0 <= mesh_index < len(meshes):
            findings.add("fracture.node_mesh", f"fragment node {name!r} needs a mesh")
            continue
        primitives = meshes[mesh_index].get("primitives", [])
        if not 1 <= len(primitives) <= 2:
            findings.add(
                "fracture.primitives",
                f"fragment {name!r} mesh needs 1 (exterior) or 2 (exterior, interior) primitives",
            )
        elif len(primitives) == 1 and fragment.get("interior_material_id") is not None:
            findings.add(
                "fracture.interior_without_primitive",
                f"fragment {fragment_id!r} names an interior material but its mesh has one primitive",
            )
        bounds = _position_bounds(document, mesh_index)
        collider = fragment.get("collider")
        if bounds is None:
            findings.add("fracture.bounds", f"fragment {name!r} POSITION accessor needs min and max")
        elif isinstance(collider, dict) and _vec3(collider.get("center")) and _vec3(collider.get("half_extents")):
            low, high = bounds
            for axis in range(3):
                c_low = collider["center"][axis] - collider["half_extents"][axis]
                c_high = collider["center"][axis] + collider["half_extents"][axis]
                if abs(c_low - low[axis]) > COLLIDER_MESH_TOLERANCE or abs(c_high - high[axis]) > COLLIDER_MESH_TOLERANCE:
                    findings.add(
                        "fracture.collider_mismatch",
                        f"fragment {fragment_id!r} collider differs from its mesh bounds by more than "
                        f"{COLLIDER_MESH_TOLERANCE} m on axis {axis}",
                    )
                    break
    for fragment_id in sorted(set(by_id) - found):
        findings.add("fracture.node_missing", f"sidecar fragment {fragment_id!r} has no node {NODE_PREFIX}{fragment_id}")


def validate(glb_path: Path, sidecar_path: Path) -> tuple[dict[str, Any], int]:
    findings = Findings()
    report: dict[str, Any] = {
        "glb": glb_path.name,
        "sidecar": sidecar_path.name,
        "valid": False,
        "findings": findings.items,
    }
    try:
        glb_bytes = glb_path.read_bytes()
        sidecar_bytes = sidecar_path.read_bytes()
    except OSError as error:
        findings.add("input.unreadable", str(error))
        return report, 2
    if len(glb_bytes) > MAX_GLB_BYTES:
        findings.add("fracture.glb_size", f"GLB exceeds {MAX_GLB_BYTES} bytes")
    if len(sidecar_bytes) > MAX_SIDECAR_BYTES:
        findings.add("sidecar.size", f"sidecar exceeds {MAX_SIDECAR_BYTES} bytes")
        return report, 1
    try:
        sidecar = json.loads(sidecar_bytes.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        findings.add("sidecar.json", f"sidecar is not valid UTF-8 JSON: {error}")
        return report, 1
    fragments = check_sidecar(sidecar, findings, glb_bytes)
    try:
        document, binary = validate_glb.parse_glb_bytes(glb_bytes)
    except validate_glb.GlbError as error:
        findings.add("glb.invalid", str(error))
        return report, 1
    base = validate_glb.Validator(glb_path, document, binary)
    base.validate()
    for finding in base.findings:
        findings.add("glb." + finding["rule_id"], finding["message"])
    if isinstance(sidecar, dict) and not base.findings:
        check_glb_structure(document, fragments, sidecar.get("root"), findings)
    report["valid"] = not findings.items
    return report, 0 if report["valid"] else 1


def main(argv: Iterable[str] | None = None) -> int:
    args = list(sys.argv[1:] if argv is None else argv)
    pretty = "--pretty" in args
    args = [arg for arg in args if arg not in ("--json", "--pretty")]
    usage = "usage: validate_fracture.py [--json] [--pretty] FRAGMENTS.glb [SIDECAR.fracture.json]"
    if args in (["-h"], ["--help"]):
        print(usage)
        return 0
    if len(args) not in (1, 2) or not args[0].lower().endswith(".glb"):
        print(usage, file=sys.stderr)
        return 2
    glb_path = Path(args[0])
    sidecar_path = Path(args[1]) if len(args) == 2 else glb_path.with_suffix(".fracture.json")
    report, status = validate(glb_path, sidecar_path)
    json.dump(report, sys.stdout, indent=2 if pretty else None, sort_keys=True)
    sys.stdout.write("\n")
    return status


if __name__ == "__main__":
    raise SystemExit(main())
