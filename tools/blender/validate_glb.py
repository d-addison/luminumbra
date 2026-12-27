#!/usr/bin/env python3
"""Validate a GLB against luminumbra's asset-processor input profile."""

from __future__ import annotations

import functools
import json
import math
import os
import re
import runpy
import struct
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any, Callable, Iterable


GLB_MAGIC = b"glTF"
GLB_VERSION = 2
JSON_CHUNK = 0x4E4F534A
BIN_CHUNK = 0x004E4942
MAX_JOINTS_PER_SKELETON = 128
BODY_ROLES = ("player", "npc", "large_creature", "hero_creature", "creature", "mob")
BODY_INFLUENCES = (4, 4, 2, 1, 1)
WEIGHT_SUM_TOLERANCE = 1.0e-4

# Validation profiles. "ordinary" is the asset processor's mesh profile.
# "kit" adds the prop-kit material rules (glass, emission, finish). "morph" is "kit" plus the
# bounded static morph target subset documented in docs/static-morph-assets.md.
PROFILES = ("ordinary", "kit", "morph", "skinned_morph")
MAX_SKIN_MORPHS = 4
MAX_MORPH_TARGETS = 64
MORPH_TARGET_ATTRIBUTES = ("POSITION", "NORMAL")
MORPH_BASE_ATTRIBUTES = ("POSITION", "NORMAL", "TEXCOORD_0")
GLASS_MATERIAL_NAME = re.compile(r"glass(_[a-z0-9]+)*")
ALPHA_MODES = ("OPAQUE", "MASK", "BLEND")
EMISSION_SIDECAR_KEY = "luminumbra_emission"

COMPONENTS = {
    5120: ("b", 1),
    5121: ("B", 1),
    5122: ("h", 2),
    5123: ("H", 2),
    5125: ("I", 4),
    5126: ("f", 4),
}
TYPE_WIDTHS = {
    "SCALAR": 1,
    "VEC2": 2,
    "VEC3": 3,
    "VEC4": 4,
    "MAT2": 4,
    "MAT3": 9,
    "MAT4": 16,
}


@functools.cache
def glass_finish() -> dict[str, Any]:
    # Only the static kit profile needs this module. The standalone v1 SDK
    # bundles the ordinary validator in a zipapp without the authoring service.
    path = Path(__file__).resolve().parent / "authoring/service/luminumbra_author/kit_finish_glass.py"
    return runpy.run_path(str(path))


class GlbError(ValueError):
    """Raised when a file cannot be decoded as a GLB."""


class GlbProfileError(GlbError):
    """A source representation the native importer cannot read consistently."""

    def __init__(self, rule, message):
        super().__init__(message)
        self.rule = rule


def check_plant_strings(text):
    if "\\" not in text:
        return
    colon = re.compile(r"\s*:")
    start = text.find('"')
    key = None
    while start >= 0:
        value, end = json.decoder.scanstring(text, start + 1)
        escaped = "\\" in text[start:end]
        if colon.match(text, end):
            if escaped:
                raise GlbProfileError("glb.escaped_key", "Write plant property names literally.")
            key = value
        elif escaped and key not in ("generator", "copyright"):
            raise GlbProfileError("glb.escaped_value", "Write semantic plant values literally.")
        start = text.find('"', end)


def check_plant_profile(document, text, grows):
    def rows(parent, key):
        children = parent.get(key)
        if isinstance(children, list):
            yield from (row for row in children if isinstance(row, dict))

    ordered = any(isinstance(draw.get("attributes"), dict)
                  and "_GROWTH_ORDER" in draw["attributes"]
                  for mesh in rows(document, "meshes") for draw in rows(mesh, "primitives"))
    if grows is not None or ordered:
        check_plant_strings(text)
    if not (grows or ordered):
        return
    # Check every original view before decoding can replace an embedded fallback.
    extension = "EXT_meshopt_compression"

    def compressed(row):
        return isinstance(row.get("extensions"), dict) and extension in row["extensions"]

    buffers = document.get("buffers")
    if (not isinstance(buffers, list) or len(buffers) != 1 or not isinstance(buffers[0], dict)
            or "uri" in buffers[0] or compressed(buffers[0])
            or any(isinstance(document.get(key), list) and extension in document[key]
                   for key in ("extensionsUsed", "extensionsRequired"))
            or any(map(compressed, rows(document, "bufferViews")))):
        raise GlbProfileError("plant.order_compressed",
                              "Keep growing stages uncompressed in one embedded GLB buffer "
                              "without EXT_meshopt_compression.")


def empty_location() -> dict[str, Any]:
    return {
        "mesh": None,
        "primitive": None,
        "joint": None,
        "accessor": None,
        "vertex": None,
        "attribute": None,
        "extension": None,
    }


class Validator:
    def __init__(
        self,
        source: Path,
        document: dict[str, Any],
        binary: bytes,
        profile: str = "ordinary",
        matlib=None,
        *,
        processor: Path | None = None,
    ):
        if profile not in PROFILES:
            raise ValueError(f"unknown validation profile {profile!r}")
        self._glass_uv: dict[int, int] = {}
        self._glass_accepted: dict[int, set[str]] = {}
        self.matlib = matlib
        self.profile = profile
        self.finish = None
        self.finish_records: list[dict[str, Any]] = []
        if profile in ("kit", "morph"):
            # Keep ordinary validation standalone, including vendored exporter copies.
            if not getattr(globals().get("__loader__"), "archive", None):
                here = str(Path(__file__).resolve().parent)
                if here not in sys.path:
                    sys.path.insert(0, here)
            import kit_finish
            self.finish = kit_finish
        self.processor = processor
        self.ktx_images = {}
        self.direct_textures = []
        self.source = source
        self.document = document
        self.binary = binary
        self.findings: list[dict[str, Any]] = []
        self._decoded_accessors: dict[int, list[tuple[float | int, ...]]] = {}
        self._accessor_failures: set[int] = set()
        self.has_wind = False
        self.morph_node: int | None = None
        self.morph_count = 0
        self.body_role = None
        self.body_levels = {}
        self.body_triangles = []
        self._body_counts = {}
        self._scene_nodes = None
        self.mesh_primitives: list[tuple[int, int, dict[str, Any]]] = []

    def add(
        self,
        rule_id: str,
        message: str,
        *,
        mesh: int | None = None,
        primitive: int | None = None,
        joint: int | None = None,
        accessor: int | None = None,
        vertex: int | None = None,
        attribute: str | None = None,
        extension: str | None = None,
    ) -> None:
        location = empty_location()
        location.update(
            mesh=mesh,
            primitive=primitive,
            joint=joint,
            accessor=accessor,
            vertex=vertex,
            attribute=attribute,
            extension=extension,
        )
        self.findings.append(
            {
                "rule_id": rule_id,
                "severity": "error",
                "message": message,
                "location": location,
            }
        )

    def validate(self, *, static_morph: bool = False, grows: bool | None = None) -> str:
        self._validate_extensions()
        self._validate_accessors()
        self._collect_primitives()

        has_skin_attributes = any(
            any(name.startswith(("JOINTS_", "WEIGHTS_")) for name in primitive.get("attributes", {}))
            for _, _, primitive in self.mesh_primitives
            if isinstance(primitive.get("attributes"), dict)
        )
        skins = self.document.get("skins", [])
        skinned = bool(skins) or has_skin_attributes
        self._body_profile(skinned)

        if self.profile == "kit":
            if grows is not None:
                nodes = self.document.get("nodes", [])
                if skinned or any("skin" in node for node in nodes):
                    self.add("plant.skin", "plant stages cannot use skinning")
                if any("weights" in row for row in self.document["meshes"] + nodes):
                    self.add("plant.morph", "plant stages cannot use morph weights")
            self.has_wind = any(
                "_WIND" in row["attributes"] for _, _, row in self.mesh_primitives
                if isinstance(row.get("attributes"), dict)
            )
            if self.has_wind and skinned:
                self.add("attribute.wind_static", "_WIND requires static kit geometry")

        # Only an explicit profile selects LMOR. Never strip targets or retry a
        # failed ordinary import as a different profile.
        if static_morph:
            if skinned or self.document.get("animations") or len(self.mesh_primitives) != 1:
                self.add("morph.profile", "expected one static unanimated primitive")
            for mesh, index, primitive in self.mesh_primitives:
                self._validate_morph(mesh, index, primitive)
            return "static_morph"

        for mesh_index, primitive_index, primitive in self.mesh_primitives:
            self._validate_primitive(mesh_index, primitive_index, primitive, skinned, grows=grows)

        if skinned:
            self._validate_skin_profile(skins)
            if self.body_role is not None:
                self._check_body_chain()
        elif self.profile != "morph":
            self._validate_static_scene()
        if self.profile == "skinned_morph":
            self._validate_skinned_morph(skins)
        self._validate_animations(skinned, skins)
        if not skinned or self.profile in ("kit", "morph"):
            self._validate_materials()
        if self.profile == "morph":
            self._validate_morph_document(skinned)
        if self.profile == "skinned_morph":
            return "skinned_morph"
        return "skinned" if skinned else "static"

    def _body_profile(self, skinned: bool) -> None:
        asset = self.document.get("asset", {})
        extras = asset.get("extras") if isinstance(asset, dict) else None
        tagged = isinstance(extras, dict) and "body_role" in extras
        if tagged:
            if not skinned or extras["body_role"] not in BODY_ROLES:
                self.add("skin.lod.role", "body_role requires a supported skinned role")
                return
            self.body_role = extras["body_role"]
        meshes = self.document.get("meshes")
        if not isinstance(meshes, list):
            return
        for index, mesh in enumerate(meshes):
            fields = mesh.get("extras") if isinstance(mesh, dict) else None
            fields = fields if isinstance(fields, dict) else {}
            if not tagged and "body_lod" not in fields:
                continue
            level = fields.get("body_lod")
            if not tagged or type(level) is not int or not 0 <= level <= 4:
                self.add("skin.lod.level", "supply body_role and integer body_lod 0 through 4",
                         mesh=index)
            else:
                self.body_levels[index] = level

    def _check_body_chain(self) -> None:
        nodes = self.document.get("nodes")
        if not isinstance(nodes, list):
            self.add("skin.lod.chain", "missing body instances")
            return
        totals = {}
        for index, node in enumerate(nodes):
            if self._scene_nodes is not None and index not in self._scene_nodes:
                continue
            mesh = node.get("mesh") if isinstance(node, dict) else None
            if type(mesh) is int and mesh in self.body_levels:
                level = self.body_levels[mesh]
                totals[level] = totals.get(level, 0) + self._body_counts.get(mesh, 0)
        small = self.body_role in ("creature", "mob")
        cap, target = (35000, 5600) if small else (50000, 8000)
        levels = 5 if totals.get(3, 0) > target else 4
        if set(totals) != set(range(levels)):
            self.add("skin.lod.chain", f"{self.body_role} requires LOD0 through LOD{levels - 1}")
            return
        self.body_triangles = [totals[level] for level in range(levels)]
        previous = cap
        for level, count in enumerate(self.body_triangles):
            limit = cap * (100, 60, 35, 20)[level] // 100 if level < 4 else target
            limit = min(previous, limit)
            if not 0 < count <= limit:
                self.add("skin.lod.triangles",
                         f"{self.body_role} LOD{level} has {count} triangles, limit {limit}")
            previous = count

    def _validate_static_scene(self) -> None:
        nodes = self.document.get("nodes", [])
        scenes = self.document.get("scenes", [])
        if not isinstance(nodes, list) or not isinstance(scenes, list):
            self.add("scene.hierarchy", "nodes and scenes must be arrays")
            return
        if not scenes and not nodes and "scene" not in self.document:
            return  # Native mesh-only library fallback.
        parents = set()
        for node in nodes:
            if not isinstance(node, dict) or not isinstance(node.get("children", []), list):
                self.add("scene.hierarchy", "expected a node with a child index array")
                return
            for child in node.get("children", []):
                if type(child) is not int or not 0 <= child < len(nodes) or child in parents:
                    self.add("scene.hierarchy", "invalid or multiply parented child node")
                    return
                parents.add(child)
        if scenes or "scene" in self.document:
            scene = self.document.get("scene", 0 if len(scenes) == 1 else None)
            if type(scene) is not int or not 0 <= scene < len(scenes) or not isinstance(scenes[scene], dict):
                self.add("scene.ambiguous", "select a valid default scene")
                return
            roots = scenes[scene].get("nodes", [])
        else:
            roots = [i for i in range(len(nodes)) if i not in parents]
        if not isinstance(roots, list) or any(
            type(i) is not int or not 0 <= i < len(nodes) or i in parents for i in roots
        ):
            self.add("scene.hierarchy", "invalid scene root")
            return
        pending = list(reversed(roots))
        seen = set()
        meshes = self.document.get("meshes", [])
        while pending:
            index = pending.pop()
            if index in seen:
                self.add("scene.hierarchy", f"repeated or cyclic node {index}")
                return
            seen.add(index)
            node = nodes[index]
            if "mesh" in node and (type(node["mesh"]) is not int or not isinstance(meshes, list)
                                   or not 0 <= node["mesh"] < len(meshes)):
                self.add("scene.mesh", f"node {index} has an invalid mesh index")
                return
            self._validate_static_transform(index, node)
            pending.extend(reversed(node.get("children", [])))
        if not any("mesh" in nodes[i] for i in seen):
            self.add("scene.empty", "selected scene contains no mesh instances")

    def _validate_static_transform(self, index: int, node: dict[str, Any]) -> None:
        for name, size in (("translation", 3), ("rotation", 4), ("scale", 3), ("matrix", 16)):
            if name not in node:
                continue
            values = node[name]
            if (not isinstance(values, list) or len(values) != size or
                    any(type(x) not in (int, float) or not abs(x) <= 3.4028234663852886e38 for x in values)):
                self.add("scene.transform", f"node {index} needs {size} finite floats for {name}")
                return
        if "matrix" in node:
            m = node["matrix"]
            if node.keys() & {"translation", "rotation", "scale"} or m[3::4] != [0, 0, 0, 1]:
                self.add("scene.transform", f"node {index} needs an affine matrix without TRS")
                return
            # Static LMSH bakes any invertible affine matrix, including shear.
            determinant = (m[0] * (m[5]*m[10] - m[6]*m[9]) - m[4] * (m[1]*m[10] - m[2]*m[9])
                           + m[8] * (m[1]*m[6] - m[2]*m[5]))
            singular = determinant == 0
        else:
            if "rotation" in node and abs(sum(x*x for x in node["rotation"]) - 1) > 1e-4:
                self.add("scene.rotation", f"normalize the rotation quaternion on node {index}")
            singular = 0 in node.get("scale", [])
        if singular:
            self.add("scene.singular_transform", f"remove singular transform on node {index}")

    def _validate_morph(self, mesh: int, primitive: int, row: dict[str, Any]) -> None:
        context = {"mesh": mesh, "primitive": primitive}
        attributes = row.get("attributes")
        targets = row.get("targets")
        if not isinstance(attributes, dict) or set(attributes) != {"POSITION", "NORMAL", "TEXCOORD_0"}:
            self.add("morph.attributes", "expected only POSITION, NORMAL and TEXCOORD_0", **context)
            return
        if not isinstance(targets, list) or not 1 <= len(targets) <= 64:
            self.add("morph.targets", "expected 1..64 ordered targets", **context)
            return
        self._validate_primitive(mesh, primitive, row, False, morph=True)
        base = self._count(self._accessor_for_attribute(attributes, "POSITION", mesh, primitive))
        for target in targets:
            if not isinstance(target, dict) or not target or set(target) - {"POSITION", "NORMAL"}:
                self.add("morph.delta", "expected position and/or normal deltas", **context)
                return
            for name in sorted(target):
                ref = self._accessor_for_attribute(target, name, mesh, primitive)
                self._check_accessor_shape(ref, "VEC3", {5126}, name, **context)
                if ref is not None and (self._count(ref) != base or ref[1].get("normalized")):
                    self.add("morph.delta", "expected dense deltas matching POSITION", **context)
                self._check_finite(ref, name, **context)

    def _validate_extensions(self) -> None:
        names: set[str] = set()
        allowed = self.finish.extensions(self.document) if self.finish else set()
        materials = self.document.get("materials", [])
        textures = self.document.get("textures", [])
        ktx = {self.finish.BASIS, self.finish.DIRECT} if self.finish else set()
        if (self.profile == "kit" and isinstance(materials, list)
                and not self.document.get("skins") and not self.document.get("animations")):
            count = len(textures) if isinstance(textures, list) else 0
            for index, material in enumerate(materials):
                if (not isinstance(material, dict) or "extensions" not in material
                        or not glass_finish()["candidate"](material)):
                    continue
                self._glass_accepted[id(material)] = (
                    material["extensions"].keys() & glass_finish()["FIELDS"].keys()
                )
                try:
                    _, maps = glass_finish()["decode"](
                        material, count, allow_emissive_strength=True
                    )
                    sets = {info.get("texCoord", 0) for info in maps.values()}
                    if len(sets) > 1:
                        raise ValueError("glass maps must share one UV set")
                    self._glass_uv[index] = next(iter(sets), 0)
                except ValueError as error:
                    self.add("material.glass_volume", f"material {index}: {error}")
        glass_allowed = set().union(*self._glass_accepted.values())
        for field in ("extensionsUsed", "extensionsRequired"):
            value = self.document.get(field, [])
            if isinstance(value, list) and all(isinstance(item, str) for item in value):
                names.update(set(value) - allowed - glass_allowed - ktx)
                if self.finish and field == "extensionsRequired" and self.finish.DIRECT in value:
                    self.add("extension.unsupported", "direct BC forbidden in extensionsRequired",
                             extension=self.finish.DIRECT)
            else:
                self.add("extension.unsupported", f"{field} must be an array of extension names")

        def visit(value: Any, *, material: bool = False, texture: bool = False) -> None:
            if isinstance(value, dict):
                extensions = value.get("extensions")
                if isinstance(extensions, dict):
                    accepted_material = allowed | self._glass_accepted.get(id(value), set())
                    names.update(name for name, payload in extensions.items()
                                 if not ((material and name in accepted_material)
                                         or (texture and name in ktx))
                                 or not isinstance(payload, dict))
                elif "extensions" in value:
                    self.add("extension.unsupported", "extensions must be an object")
                for child in value.values():
                    visit(child)
            elif isinstance(value, list):
                for child in value:
                    visit(child, material=value is materials, texture=value is textures)

        visit(self.document)
        if self.finish and isinstance(textures, list) and any(
                isinstance(tex, dict) and isinstance(tex.get("extensions"), dict)
                and ktx.intersection(tex["extensions"]) for tex in textures):
            import kit_basis
            kit_basis.prepare(self)
        for name in sorted(names):
            self.add(
                "extension.unsupported",
                f"extension {name!r} is not supported by the asset processor",
                extension=name,
            )

    def _validate_accessors(self) -> None:
        accessors = self.document.get("accessors", [])
        if not isinstance(accessors, list):
            self.add("accessor.invalid", "accessors must be an array")
            return
        for index, accessor in enumerate(accessors):
            if not isinstance(accessor, dict):
                self.add("accessor.invalid", "accessor must be an object", accessor=index)
                continue
            if "sparse" in accessor:
                self.add(
                    "accessor.sparse",
                    "sparse accessors are outside the supported profile",
                    accessor=index,
                )

    def _collect_primitives(self) -> None:
        meshes = self.document.get("meshes", [])
        if not isinstance(meshes, list) or not meshes:
            self.add("mesh.missing", "the GLB must contain at least one mesh")
            return
        for mesh_index, mesh in enumerate(meshes):
            if not isinstance(mesh, dict):
                self.add("mesh.invalid", "mesh must be an object", mesh=mesh_index)
                continue
            primitives = mesh.get("primitives", [])
            if not isinstance(primitives, list) or not primitives:
                self.add("primitive.missing", "mesh has no primitives", mesh=mesh_index)
                continue
            for primitive_index, primitive in enumerate(primitives):
                if not isinstance(primitive, dict):
                    self.add(
                        "primitive.invalid",
                        "primitive must be an object",
                        mesh=mesh_index,
                        primitive=primitive_index,
                    )
                    continue
                self.mesh_primitives.append((mesh_index, primitive_index, primitive))

    def _validate_primitive(
        self, mesh_index: int, primitive_index: int, primitive: dict[str, Any], skinned: bool,
        *, morph: bool = False, grows: bool | None = None,
    ) -> None:
        context = {"mesh": mesh_index, "primitive": primitive_index}
        if primitive.get("mode", 4) != 4:
            self.add(
                "primitive.triangles",
                "only triangle-list primitives are supported",
                **context,
            )
        if "targets" in primitive and not morph and self.profile not in ("morph", "skinned_morph"):
            self.add(
                "primitive.morph_targets",
                "morph targets are not converted by the asset processor",
                **context,
            )

        attributes = primitive.get("attributes")
        if not isinstance(attributes, dict):
            self.add("primitive.attributes", "primitive attributes must be an object", **context)
            return
        if self.profile in ("morph", "skinned_morph"):
            self._validate_morph_primitive(primitive, attributes, mesh_index, primitive_index)

        position = self._required_attribute(attributes, "POSITION", mesh_index, primitive_index)
        normal = self._required_attribute(attributes, "NORMAL", mesh_index, primitive_index)
        texcoord_name = self._selected_texcoord(primitive)
        texcoord = None
        if texcoord_name not in attributes:
            material_index = primitive.get("material")
            if type(material_index) is not int or material_index not in self._glass_uv:
                self.add(
                    "attribute.texcoord",
                    f"primitive is missing {texcoord_name} required by the base colour "
                    "(default set 0)",
                    attribute=texcoord_name,
                    **context,
                )
        else:
            texcoord = self._accessor_for_attribute(
                attributes, texcoord_name, mesh_index, primitive_index
            )

        indices = primitive.get("indices")
        index_accessor = None
        if type(indices) is not int:
            self.add("primitive.indexed", "primitive must have an index accessor", **context)
        else:
            index_accessor = self._accessor(indices, mesh_index, primitive_index, "INDICES")

        if mesh_index in self.body_levels:
            count = self._count(index_accessor) or 0
            self._body_counts[mesh_index] = self._body_counts.get(mesh_index, 0) + count // 3
        self._check_accessor_shape(position, "VEC3", {5126}, "POSITION", **context)
        self._check_accessor_shape(normal, "VEC3", {5126}, "NORMAL", **context)
        self._check_accessor_shape(texcoord, "VEC2", {5126}, texcoord_name, **context)
        self._check_accessor_shape(index_accessor, "SCALAR", {5121, 5123, 5125}, "INDICES", **context)

        # The SDK reads ordinary geometry first. Its kit pass validates declared
        # stages together, including the member name in any growth diagnostic.
        if grows is None and "_GROWTH_ORDER" in attributes:
            self._validate_growth(attributes, position, None, **context)

        wind = None
        if self.profile == "kit":
            if grows is not None:
                self._validate_growth(attributes, position, grows, **context)
            for name in attributes:
                if name == "_GROWTH_ORDER":
                    continue
                if name.startswith("_") and name != "_WIND":
                    self.add("attribute.custom", f"unknown kit attribute {name}",
                             attribute=name, **context)
            if (self.has_wind or grows is not None) and "_WIND" not in attributes:
                self.add("attribute.wind_missing", "all primitives must supply _WIND",
                         attribute="_WIND", **context)
            elif self.has_wind:
                wind = self._accessor_for_attribute(attributes, "_WIND", mesh_index, primitive_index)
                self._check_accessor_shape(wind, "VEC4", {5121}, "_WIND", **context)
                if wind is not None:
                    if wind[1].get("normalized") is not True:
                        self.add("attribute.wind_normalized", "_WIND must be normalized",
                                 accessor=wind[0], attribute="_WIND", **context)
                    self._decode_accessor(wind[0], mesh_index, primitive_index, "_WIND")

        position_count = self._count(position)
        for name, accessor in (("NORMAL", normal), (texcoord_name, texcoord), ("_WIND", wind)):
            if position_count is not None and accessor is not None and self._count(accessor) != position_count:
                self.add(
                    "attribute.count",
                    f"{name} count must match POSITION count",
                    accessor=accessor[0],
                    attribute=name,
                    **context,
                )

        self._check_finite(position, "POSITION", **context)
        self._check_finite(normal, "NORMAL", **context)
        self._check_finite(texcoord, texcoord_name, **context)
        if position_count is not None:
            self._check_indices(index_accessor, position_count, **context)

        joint_names = sorted(name for name in attributes if name.startswith("JOINTS_"))
        weight_names = sorted(name for name in attributes if name.startswith("WEIGHTS_"))
        has_base_skinning = "JOINTS_0" in attributes and "WEIGHTS_0" in attributes
        if skinned and not has_base_skinning:
            self.add(
                "geometry.mixed_static_skinned",
                "every primitive in a skinned GLB must provide JOINTS_0 and WEIGHTS_0",
                **context,
            )
        if not skinned and (joint_names or weight_names):
            self.add(
                "geometry.mixed_static_skinned",
                "skinning attributes require exactly one skin",
                **context,
            )
        for name in joint_names + weight_names:
            if name not in ("JOINTS_0", "WEIGHTS_0"):
                self.add(
                    "skin.extra_influence_set",
                    f"{name} would be ignored; only four influence lanes are supported",
                    attribute=name,
                    **context,
                )

        if skinned:
            joints = self._accessor_for_attribute(
                attributes, "JOINTS_0", mesh_index, primitive_index, required=False
            )
            weights = self._accessor_for_attribute(
                attributes, "WEIGHTS_0", mesh_index, primitive_index, required=False
            )
            self._validate_influences(joints, weights, position_count, **context)

    def _validate_growth(self, attributes, position, grows, *, mesh, primitive):
        name = "_GROWTH_ORDER"
        context = dict(mesh=mesh, primitive=primitive, attribute=name)
        if not grows:
            if name in attributes:
                self.add("plant.order_forbidden", "requires a plant stage with grows: true",
                         **context)
            return
        if name not in attributes:
            self.add("plant.order_missing", "all primitives must supply _GROWTH_ORDER", **context)
            return
        ref = self._accessor_for_attribute(attributes, name, mesh, primitive)
        if ref is None:
            return
        index, accessor = ref
        context["accessor"] = index
        if (accessor.get("type") != "SCALAR" or type(accessor.get("componentType")) is not int
                or accessor.get("componentType") != 5126):
            self.add("plant.order_format", "expected FLOAT SCALAR", **context)
        elif accessor.get("normalized", False) is not False:
            self.add("plant.order_normalized", "growth order cannot be normalized", **context)
        elif type(accessor.get("count")) is not int or self._count(ref) != self._count(position):
            self.add("plant.order_count", "one growth value per POSITION", **context)
        else:
            values = self._decode_accessor(index, mesh, primitive, name)
            for vertex, (value,) in enumerate(values or ()):
                if not math.isfinite(value) or not 0 <= value <= 1:
                    self.add("plant.order_range", "expected finite growth order in [0, 1]",
                             vertex=vertex, **context)
                    break

    def _validate_materials(self) -> None:
        materials = self.document.get("materials", [])
        if not isinstance(materials, list):
            self.add("material.invalid", "materials must be an array")
            return
        if any(isinstance(m, dict) and isinstance(m.get("extras"), dict)
               and "luminumbra_matlib" in m["extras"] for m in materials):
            if self.matlib is None or self.profile != "kit":
                self.add("matlib.required", "Library parts require --profile kit and --matlib")
                return
            try:
                import matlib
                matlib.validate_part(self, materials)
            except ValueError as error:
                self.add(str(error), f"Library material refused: {error}")
            return
        textures = self.document.get("textures", [])
        texture_count = len(textures) if isinstance(textures, list) else 0
        for index, material in enumerate(materials):
            if not isinstance(material, dict):
                self.add("material.invalid", f"material {index} must be an object")
                continue
            name = material.get("name")
            label = f"material {index}" + (f" {name!r}" if isinstance(name, str) else "")
            glass = isinstance(name, str) and GLASS_MATERIAL_NAME.fullmatch(name) is not None
            mode = material.get("alphaMode", "OPAQUE")
            if mode not in ALPHA_MODES:
                self.add("material.alpha_mode", f"{label}: alphaMode must be one of {ALPHA_MODES}")
            if mode == "MASK":
                cutoff = material.get("alphaCutoff", 0.5)
                if type(cutoff) not in (int, float) or not 0 <= cutoff <= 1:
                    self.add("material.alpha_cutoff", f"{label}: alphaCutoff must be a number in [0, 1]")
            if self.profile == "ordinary":
                continue  # Glass and emission rules belong to the kit profiles.
            if mode == "BLEND" and not glass:
                self.add(
                    "material.blend_not_glass",
                    f"{label}: alphaMode BLEND is admitted only for glass materials named "
                    "'glass' or 'glass_<suffix>' (lowercase); use MASK for cutouts",
                )
            if glass:
                self._validate_glass(label, material, mode)
            emission = self._validate_emission(label, material, texture_count)
            self.finish.validate(self, index, label, material, glass, emission)

    def _validate_glass(self, label: str, material: dict[str, Any], mode: Any) -> None:
        # Glass is real alpha blending, never an opaque or masked stand-in. The renderer blends
        # it order-independently, so there is no sort key to author and glass never writes depth.
        if mode != "BLEND":
            self.add(
                "material.glass_not_blend",
                f"{label}: glass must use alphaMode BLEND; an opaque or masked glass would fake "
                "transparency",
            )
        if material.get("doubleSided", False) is not False:
            self.add(
                "material.glass_double_sided",
                f"{label}: glass must be single sided (doubleSided false); model a closed shell "
                "with real thickness instead of a two-sided pane",
            )
        pbr = material.get("pbrMetallicRoughness", {})
        pbr = pbr if isinstance(pbr, dict) else {}
        factor = pbr.get("baseColorFactor", [1.0, 1.0, 1.0, 1.0])
        alpha = factor[3] if isinstance(factor, list) and len(factor) == 4 else None
        textured = isinstance(pbr.get("baseColorTexture"), dict)
        valid_alpha = (
            isinstance(alpha, (int, float))
            and not isinstance(alpha, bool)
            and math.isfinite(alpha)
            and 0.0 < alpha <= 1.0
        )
        transmission = (
            self.profile == "kit"
            and not self.document.get("skins")
            and not self.document.get("animations")
            and glass_finish()["candidate"](material)
        )
        if not valid_alpha or (not transmission and not textured and alpha >= 1.0):
            self.add(
                "material.glass_alpha",
                f"{label}: glass baseColorFactor alpha must be in (0, 1). A base colour "
                "texture or refractive transmission permits a factor of 1",
            )

    def _validate_emission(self, label: str, material: dict[str, Any], texture_count: int) -> dict[str, Any]:
        record = {}
        emissive = False
        if "emissiveFactor" in material:
            factor = material["emissiveFactor"]
            if not (isinstance(factor, list) and len(factor) == 3 and all(map(self.finish.unit, factor))):
                self.add("material.emissive_factor", f"{label}: expected three finite numbers in [0, 1]")
            else:
                record["emissiveFactor"] = factor
                emissive = any(v > 0 for v in factor)
        if "emissiveTexture" in material:
            texture = material["emissiveTexture"]
            index = texture.get("index") if isinstance(texture, dict) else None
            if type(index) is not int or not 0 <= index < texture_count:
                self.add("material.emissive_texture", f"{label}: expected an existing texture")
            else:
                record["emissiveTexture"] = texture
                emissive = True

        extras = material.get("extras")
        extras = extras if isinstance(extras, dict) else {}
        for key in sorted(extras):
            if key.startswith("luminumbra_") and key not in (
                    EMISSION_SIDECAR_KEY, self.finish.CLASS_KEY, self.finish.GRAIN_KEY):
                self.add("material.extras_unknown", f"{label}: unknown sidecar field {key!r}")
        if self.finish.GRAIN_KEY in extras and extras[self.finish.GRAIN_KEY] not in self.finish.GRAINS:
            self.add("material.grain", f"{label}: {self.finish.GRAIN_KEY} must be one of {self.finish.GRAINS}")
        layer = self.finish.TABLE["emission"]
        low, high, default = layer["strength"]
        extensions = material.get("extensions", {})
        if isinstance(extensions, dict) and layer["extension"] in extensions:
            payload = extensions[layer["extension"]]
            rule = "material.emissive_strength"
            if (EMISSION_SIDECAR_KEY in extras or not isinstance(payload, dict)
                    or payload.keys() - {"emissiveStrength"}):
                self.add(rule, f"{label}: use only emissiveStrength or the intensity extra")
                return {}
            strength = payload.get("emissiveStrength", default)
        elif EMISSION_SIDECAR_KEY in extras:
            payload = extras[EMISSION_SIDECAR_KEY]
            rule = "material.emission_sidecar"
            strength = payload["intensity"] if isinstance(payload, dict) and set(payload) == {"intensity"} else None
        else:
            return record
        if type(strength) not in (float, int) or not low <= strength <= high:
            self.add(rule, f"{label}: expected a finite emission strength in [{low}, {high}]")
        elif strength > 0 and not emissive:
            self.add("material.emission_without_emissive",
                     f"{label}: positive strength needs a non-zero emissiveFactor or an emissiveTexture")
        record["emissiveStrength"] = strength
        return record

    def _validate_skinned_morph(self, skins: Any) -> None:
        meshes = self.document.get("meshes")
        nodes = self.document.get("nodes")
        if (not isinstance(meshes, list) or not meshes
                or (self.body_role is None and len(meshes) != 1)
                or [m for m, _, _ in self.mesh_primitives] != list(range(len(meshes)))
                or not isinstance(nodes, list) or not isinstance(skins, list) or len(skins) != 1
                or not isinstance(skins[0], dict) or type(skins[0].get("inverseBindMatrices")) is not int):
            self.add("morph.profile", "expected one primitive per level and one skin with inverse binds")
            return
        self._validate_static_scene()
        levels = {}
        for index, node in enumerate(nodes):
            if not isinstance(node, dict) or not node.keys() & {"mesh", "skin", "weights"}:
                continue
            mesh = node.get("mesh")
            if (type(mesh) is not int or not 0 <= mesh < len(meshes)
                    or type(node.get("skin")) is not int or node["skin"] != 0
                    or (self._scene_nodes is not None and index not in self._scene_nodes)):
                self.add("morph.instance", "bind each selected mesh instance to skin 0")
                return
            level = self.body_levels.get(mesh, 0)
            if level in levels:
                self.add("morph.instance", "expected one mesh instance per level")
                return
            levels[level] = (index, mesh)
        if set(levels) != set(range(len(meshes))):
            self.add("morph.instance", "supply consecutive mesh levels starting at LOD0")
            return
        self.morph_node = levels[0][0]
        binding = None
        for level in range(len(levels)):
            index, mesh = levels[level]
            primitive = self.mesh_primitives[mesh][2]
            current = self._morph_binding(mesh, meshes[mesh], nodes[index], primitive)
            if level == 0:
                binding = current
                self.morph_count = current[0]
            elif current != binding:
                self.add("morph.binding", "match target order and defaults across levels", mesh=mesh)

    def _morph_binding(self, index, mesh, node, primitive):
        targets = primitive.get("targets")
        count = len(targets) if isinstance(targets, list) else 0
        extras = mesh.get("extras")
        names = extras.get("targetNames") if isinstance(extras, dict) else None
        if (not isinstance(names, list) or len(names) != count
                or any(not isinstance(name, str) or not re.fullmatch(r"[ -~]{1,63}", name)
                       or name.strip() != name for name in names)
                or len(set(names)) != len(names)):
            self.add("morph.name", "supply distinct printable names in mesh extras.targetNames", mesh=index)
        defaults = [0] * count
        for owner in (mesh, node):
            if "weights" in owner:
                defaults = owner["weights"]
                if (not isinstance(defaults, list) or len(defaults) != count
                        or any(type(w) not in (int, float) or not 0 <= w <= 1 for w in defaults)):
                    self.add("morph.weights", "supply one weight in [0,1] per target", mesh=index)
        attributes = primitive.get("attributes")
        if isinstance(attributes, dict):
            sizes = {}
            for key, ref_index, limit in (("POSITION", attributes.get("POSITION"), 1_000_000),
                                          ("indices", primitive.get("indices"), 3_000_000)):
                if type(ref_index) is int:
                    ref = self._accessor(ref_index, index, 0, key)
                    sizes[key] = self._count(ref) or 0
                    if sizes[key] > limit:
                        self.add("morph.limit", f"{key} exceeds {limit} elements", mesh=index)
            if self.body_role is not None and sizes.get("POSITION", 0) > sizes.get("indices", 0):
                self.add("morph.geometry", "body vertex count exceeds index count", mesh=index)
        return count, names, defaults

    def _validate_weight_channel(self, animation: dict[str, Any], channel: dict[str, Any]) -> None:
        samplers = animation.get("samplers")
        index = channel.get("sampler")
        if (not isinstance(samplers, list) or type(index) is not int or not 0 <= index < len(samplers)
                or not isinstance(samplers[index], dict)):
            self.add("morph.sampler", "expected a weights sampler")
            return
        sampler = samplers[index]
        if sampler.get("interpolation", "LINEAR") not in ("STEP", "LINEAR"):
            self.add("morph.sampler", "weights require STEP or LINEAR interpolation")
            return
        streams = []
        for key in ("input", "output"):
            accessor = sampler.get(key)
            ref = self._accessor(accessor, None, None, key) if type(accessor) is int else None
            if (ref is None or ref[1].get("type") != "SCALAR"
                    or ref[1].get("componentType") != 5126
                    or ref[1].get("normalized", False) is not False):
                self.add("morph.sampler", "expected unnormalized float SCALAR streams")
                return
            rows = self._decode_accessor(accessor, None, None, key)
            if rows is None:
                return
            if "byteStride" in self.document["bufferViews"][ref[1]["bufferView"]]:
                self.add("morph.sampler", "expected tightly packed weight keys")
            streams.append([row[0] for row in rows])
        times, values = streams
        if (any(not math.isfinite(t) or t < 0 for t in times)
                or any(b <= a for a, b in zip(times, times[1:]))):
            self.add("morph.times", "expected strictly increasing nonnegative finite times")
        if len(values) != len(times) * self.morph_count or any(not 0 <= w <= 1 for w in values):
            self.add("morph.weights", "expected one weight in [0,1] per key and target")

    # Shared morph validation and the static profile's document rules.

    def _validate_morph_document(self, skinned: bool) -> None:
        if skinned:
            self.add("morph.skinned", "the morph profile refuses skins and skinning attributes")
        if self.document.get("animations"):
            self.add("morph.animation", "the morph profile refuses animations")
        if len(self.mesh_primitives) != 1:
            self.add(
                "morph.single_primitive",
                "the morph profile needs exactly one mesh with one triangle primitive",
            )
        meshes = self.document.get("meshes", [])
        for mesh_index, mesh in enumerate(meshes if isinstance(meshes, list) else []):
            if not isinstance(mesh, dict) or "weights" not in mesh:
                continue
            weights = mesh["weights"]
            targets = [
                len(p.get("targets", []))
                for p in mesh.get("primitives", [])
                if isinstance(p, dict) and isinstance(p.get("targets"), list)
            ]
            if not isinstance(weights, list) or any(len(weights) != count for count in targets):
                self.add(
                    "morph.weights",
                    "mesh weights must have exactly one entry per morph target",
                    mesh=mesh_index,
                )

    def _validate_morph_primitive(
        self, primitive: dict[str, Any], attributes: dict[str, Any], mesh: int, prim: int
    ) -> None:
        context = {"mesh": mesh, "primitive": prim}
        for name in sorted(attributes):
            if name in MORPH_BASE_ATTRIBUTES or name.startswith(("JOINTS_", "WEIGHTS_")):
                continue
            self.add(
                "morph.base_attribute",
                f"{name} is outside the morph profile (POSITION, NORMAL and TEXCOORD_0 only)",
                attribute=name,
                **context,
            )
        targets = primitive.get("targets")
        count = len(targets) if isinstance(targets, list) else 0
        limit = MAX_SKIN_MORPHS if self.profile == "skinned_morph" else MAX_MORPH_TARGETS
        if not isinstance(targets, list) or not 1 <= count <= limit:
            self.add(
                "morph.target_count",
                f"the morph profile needs 1 to {limit} targets, found {count}",
                **context,
            )
            return
        position = attributes.get("POSITION")
        accessors = self.document.get("accessors", [])
        position_count = None
        if isinstance(position, int) and isinstance(accessors, list) and 0 <= position < len(accessors):
            position_count = self._count((position, accessors[position])) if isinstance(accessors[position], dict) else None
        for target_index, target in enumerate(targets):
            if not isinstance(target, dict) or not target:
                self.add(
                    "morph.target_empty",
                    f"target {target_index} must carry POSITION and/or NORMAL deltas",
                    **context,
                )
                continue
            for name in sorted(target):
                label = f"targets[{target_index}].{name}"
                if name not in MORPH_TARGET_ATTRIBUTES:
                    self.add(
                        "morph.target_attribute",
                        f"{label} is outside the morph profile (POSITION and NORMAL deltas only)",
                        attribute=label,
                        **context,
                    )
                    continue
                ref = self._accessor_for_attribute(target, name, mesh, prim)
                self._check_accessor_shape(ref, "VEC3", {5126}, label, **context)
                if ref is not None and ref[1].get("normalized", False) is not False:
                    self.add("morph.delta", "float deltas cannot be normalized", **context)
                if ref is not None and position_count is not None and self._count(ref) != position_count:
                    self.add(
                        "morph.target_vertex_count",
                        f"{label} must have exactly the base vertex count",
                        accessor=ref[0],
                        attribute=label,
                        **context,
                    )
                self._check_finite(ref, label, **context)

    def _required_attribute(
        self, attributes: dict[str, Any], name: str, mesh: int, primitive: int
    ) -> tuple[int, dict[str, Any]] | None:
        if name not in attributes:
            self.add(
                f"attribute.{name.lower()}",
                f"primitive is missing {name}",
                mesh=mesh,
                primitive=primitive,
                attribute=name,
            )
            return None
        return self._accessor_for_attribute(attributes, name, mesh, primitive)

    def _accessor_for_attribute(
        self,
        attributes: dict[str, Any],
        name: str,
        mesh: int,
        primitive: int,
        *,
        required: bool = True,
    ) -> tuple[int, dict[str, Any]] | None:
        value = attributes.get(name)
        if type(value) is not int:
            if required or name in attributes:
                self.add(
                    "attribute.accessor",
                    f"{name} must reference an accessor",
                    mesh=mesh,
                    primitive=primitive,
                    attribute=name,
                )
            return None
        return self._accessor(value, mesh, primitive, name)

    def _accessor(
        self, index: int, mesh: int | None, primitive: int | None, attribute: str
    ) -> tuple[int, dict[str, Any]] | None:
        accessors = self.document.get("accessors", [])
        if not isinstance(accessors, list) or index < 0 or index >= len(accessors):
            self.add(
                "accessor.reference",
                f"{attribute} references invalid accessor {index}",
                mesh=mesh,
                primitive=primitive,
                accessor=index,
                attribute=attribute,
            )
            return None
        accessor = accessors[index]
        if not isinstance(accessor, dict):
            return None
        return index, accessor

    def _selected_texcoord(self, primitive: dict[str, Any]) -> str:
        material_index = primitive.get("material")
        materials = self.document.get("materials", [])
        if "material" not in primitive:
            return "TEXCOORD_0"
        if type(material_index) is int and material_index in self._glass_uv:
            preferred = f"TEXCOORD_{self._glass_uv[material_index]}"
            if preferred not in primitive.get("attributes", {}):
                self.add("material.glass_volume", f"missing glass UV attribute {preferred}")
            return preferred
        if (type(material_index) is not int or not isinstance(materials, list)
                or not 0 <= material_index < len(materials)):
            self.add("material.slot", "primitive must reference an existing material")
            return "TEXCOORD_0"
        material = materials[material_index]
        pbr = material.get("pbrMetallicRoughness", {}) if isinstance(material, dict) else {}
        texture = pbr.get("baseColorTexture", {}) if isinstance(pbr, dict) else {}
        coord = texture.get("texCoord", 0) if isinstance(texture, dict) else None
        if type(coord) is not int or not 0 <= coord <= 2147483647:
            self.add("attribute.texcoord", "baseColorTexture.texCoord must be a nonnegative integer")
            return "TEXCOORD_0"
        return f"TEXCOORD_{coord}"

    def _check_accessor_shape(
        self,
        accessor_ref: tuple[int, dict[str, Any]] | None,
        expected_type: str,
        component_types: set[int],
        attribute: str | None,
        *,
        mesh: int,
        primitive: int,
    ) -> None:
        if accessor_ref is None:
            return
        index, accessor = accessor_ref
        if (accessor.get("type") != expected_type or type(accessor.get("componentType")) is not int
                or accessor.get("componentType") not in component_types):
            allowed = ", ".join(str(value) for value in sorted(component_types))
            self.add(
                "accessor.format",
                f"{attribute} must be {expected_type} with component type in [{allowed}]",
                mesh=mesh,
                primitive=primitive,
                accessor=index,
                attribute=attribute,
            )

    @staticmethod
    def _count(accessor_ref: tuple[int, dict[str, Any]] | None) -> int | None:
        if accessor_ref is None:
            return None
        count = accessor_ref[1].get("count")
        return count if isinstance(count, int) and count >= 0 else None

    def _check_finite(
        self,
        accessor_ref: tuple[int, dict[str, Any]] | None,
        attribute: str | None,
        *,
        mesh: int,
        primitive: int,
    ) -> None:
        if accessor_ref is None:
            return
        values = self._decode_accessor(accessor_ref[0], mesh, primitive, attribute or "")
        if values is None:
            return
        for vertex, lanes in enumerate(values):
            if any(not math.isfinite(float(value)) for value in lanes):
                self.add(
                    "accessor.non_finite",
                    f"{attribute} contains a non-finite value",
                    mesh=mesh,
                    primitive=primitive,
                    accessor=accessor_ref[0],
                    vertex=vertex,
                    attribute=attribute,
                )
                return

    def _check_indices(
        self,
        accessor_ref: tuple[int, dict[str, Any]] | None,
        vertex_count: int,
        *,
        mesh: int,
        primitive: int,
    ) -> None:
        if accessor_ref is None:
            return
        values = self._decode_accessor(accessor_ref[0], mesh, primitive, "INDICES")
        if values is None:
            return
        if not values or len(values) % 3:
            self.add("index.count", "expected a positive multiple of three indices",
                     mesh=mesh, primitive=primitive, accessor=accessor_ref[0])
        for position, lanes in enumerate(values):
            if len(lanes) != 1 or int(lanes[0]) < 0 or int(lanes[0]) >= vertex_count:
                self.add(
                    "index.range",
                    f"index {position} is outside the primitive vertex range",
                    mesh=mesh,
                    primitive=primitive,
                    accessor=accessor_ref[0],
                    vertex=position,
                    attribute="INDICES",
                )
                return

    def _validate_influences(
        self,
        joints_ref: tuple[int, dict[str, Any]] | None,
        weights_ref: tuple[int, dict[str, Any]] | None,
        vertex_count: int | None,
        *,
        mesh: int,
        primitive: int,
    ) -> None:
        self._check_accessor_shape(joints_ref, "VEC4", {5121, 5123}, "JOINTS_0", mesh=mesh, primitive=primitive)
        self._check_accessor_shape(weights_ref, "VEC4", {5121, 5123, 5126}, "WEIGHTS_0", mesh=mesh, primitive=primitive)
        for name, ref in (("JOINTS_0", joints_ref), ("WEIGHTS_0", weights_ref)):
            if vertex_count is not None and ref is not None and self._count(ref) != vertex_count:
                self.add(
                    "attribute.count",
                    f"{name} count must match POSITION count",
                    mesh=mesh,
                    primitive=primitive,
                    accessor=ref[0],
                    attribute=name,
                )
        if joints_ref is not None and joints_ref[1].get("normalized") is True:
            self.add(
                "skin.joint_format",
                "JOINTS_0 must not be normalized",
                mesh=mesh,
                primitive=primitive,
                accessor=joints_ref[0],
                attribute="JOINTS_0",
            )
        if weights_ref is not None and weights_ref[1].get("componentType") != 5126:
            if weights_ref[1].get("normalized") is not True:
                self.add(
                    "skin.weight_format",
                    "integer WEIGHTS_0 accessors must be normalized",
                    mesh=mesh,
                    primitive=primitive,
                    accessor=weights_ref[0],
                    attribute="WEIGHTS_0",
                )
        if weights_ref is None:
            return
        weights = self._decode_accessor(weights_ref[0], mesh, primitive, "WEIGHTS_0")
        if weights is None:
            return
        for vertex, lanes in enumerate(weights):
            if len(lanes) != 4:
                continue
            floats = [float(value) for value in lanes]
            if any(not math.isfinite(value) or value < 0.0 for value in floats):
                self.add(
                    "skin.weights_invalid",
                    "weights must be finite and non-negative",
                    mesh=mesh,
                    primitive=primitive,
                    accessor=weights_ref[0],
                    vertex=vertex,
                    attribute="WEIGHTS_0",
                )
            elif sum(value > 0 for value in floats) > BODY_INFLUENCES[self.body_levels.get(mesh, 0)]:
                self.add("skin.lod.influences", "too many positive weights for this detail level",
                         mesh=mesh, primitive=primitive, vertex=vertex, attribute="WEIGHTS_0")
            elif abs(sum(floats) - 1.0) > WEIGHT_SUM_TOLERANCE:
                self.add(
                    "skin.weights_normalized",
                    "the four weights for each vertex must sum to one",
                    mesh=mesh,
                    primitive=primitive,
                    accessor=weights_ref[0],
                    vertex=vertex,
                    attribute="WEIGHTS_0",
                )

    def _validate_skin_profile(self, skins: Any) -> None:
        if not isinstance(skins, list) or len(skins) != 1:
            count = len(skins) if isinstance(skins, list) else 0
            self.add("skin.count", f"skinned content must contain exactly one skin; found {count}")
        if not isinstance(skins, list) or not skins or not isinstance(skins[0], dict):
            return
        skin = skins[0]
        joint_nodes = skin.get("joints", [])
        if not isinstance(joint_nodes, list):
            self.add("skin.joints", "skin joints must be an array")
            return
        joint_count = len(joint_nodes)
        if joint_count == 0:
            self.add("skin.joints", "skin must contain at least one joint")
        expanded_count = max(joint_count, self._validate_expanded_skeleton(joint_nodes))
        if expanded_count > MAX_JOINTS_PER_SKELETON:
            self.add(
                "skin.joint_limit",
                f"skin has {joint_count} joints and {expanded_count} with their ancestors; "
                f"the producer limit is {MAX_JOINTS_PER_SKELETON}",
            )

        nodes = self.document.get("nodes", [])
        names: dict[str, int] = {}
        for joint_index, node_index in enumerate(joint_nodes):
            if not isinstance(node_index, int) or not isinstance(nodes, list) or not 0 <= node_index < len(nodes):
                self.add(
                    "skin.joint_node",
                    "joint references an invalid node",
                    joint=joint_index,
                )
                continue
            node = nodes[node_index]
            name = node.get("name") if isinstance(node, dict) else None
            if not isinstance(name, str) or not name.strip():
                self.add("skin.joint_name", "joint node must have a non-empty name", joint=joint_index)
            elif name in names:
                self.add(
                    "skin.joint_name",
                    f"joint name {name!r} is duplicated",
                    joint=joint_index,
                )
            else:
                names[name] = joint_index

        inverse_bind = skin.get("inverseBindMatrices")
        if inverse_bind is not None:
            if not isinstance(inverse_bind, int):
                self.add("skin.inverse_bind", "inverseBindMatrices must reference an accessor")
            else:
                ref = self._accessor(inverse_bind, None, None, "inverseBindMatrices")
                if ref is not None:
                    self._check_accessor_shape(
                        ref, "MAT4", {5126}, "inverseBindMatrices", mesh=-1, primitive=-1
                    )
                    if ref[1].get("normalized") is True:
                        self.add(
                            "skin.inverse_bind",
                            "inverse-bind float matrices must not be normalized",
                            accessor=ref[0],
                        )
                    if self._count(ref) != joint_count:
                        self.add(
                            "skin.inverse_bind",
                            "inverse-bind matrix count must match skin joint count",
                            accessor=ref[0],
                        )
                    self._check_finite(ref, "inverseBindMatrices", mesh=-1, primitive=-1)

        self._validate_mesh_bindings()
        self._validate_joint_ranges(joint_count)

    def _validate_expanded_skeleton(self, joint_nodes: list[Any]) -> int:
        """Return the expanded joint count: each skin joint plus its ancestors, once.

        The importer keeps every transform ancestor of a skin joint up to the scene
        root, so the producer limit applies to this union, not to the skin's own list.
        """
        nodes = self.document.get("nodes", [])
        if not isinstance(nodes, list):
            return 0
        parents: dict[int, int] = {}
        multiple_parents: set[int] = set()
        for node_index, node in enumerate(nodes):
            children = node.get("children") if isinstance(node, dict) else None
            if not isinstance(children, list):
                continue
            for child in children:
                if not isinstance(child, int) or not 0 <= child < len(nodes):
                    continue
                if child in parents:
                    multiple_parents.add(child)
                parents[child] = node_index

        expanded: set[int] = set()
        roots: set[int] = set()
        refused = False
        for node_index in joint_nodes:
            if not isinstance(node_index, int) or not 0 <= node_index < len(nodes):
                continue
            path: list[int] = []
            current: int | None = node_index
            while current is not None:
                if current in path:
                    if not refused:
                        self.add("skin.hierarchy", "the skin's ancestors form a cycle")
                    refused = True
                    break
                path.append(current)
                if current in multiple_parents and not refused:
                    self.add("skin.hierarchy", f"node {current} has more than one parent")
                    refused = True
                parent = parents.get(current)
                if parent is None:
                    roots.add(current)
                current = parent
            expanded.update(path)
        if len(roots) > 1 and not refused:
            self.add("skin.hierarchy", "skin joints must share one scene root")

        scenes = self.document.get("scenes")
        if isinstance(scenes, list) and scenes:
            selected = self.document.get("scene")
            if not isinstance(selected, int):
                selected = 0 if len(scenes) == 1 else None
            if isinstance(selected, int) and 0 <= selected < len(scenes):
                in_scene: set[int] = set()
                scene = scenes[selected]
                roots_in_scene = scene.get("nodes") if isinstance(scene, dict) else None
                if not isinstance(roots_in_scene, list):
                    self.add("skin.scene", "expected an array of scene roots")
                    return len(expanded)
                pending = [index for index in roots_in_scene if type(index) is int]
                while pending:
                    index = pending.pop()
                    if index in in_scene or not 0 <= index < len(nodes):
                        continue
                    in_scene.add(index)
                    node = nodes[index]
                    children = node.get("children") if isinstance(node, dict) else None
                    if isinstance(children, list):
                        pending.extend(child for child in children if isinstance(child, int))
                self._scene_nodes = in_scene
                if not expanded <= in_scene:
                    self.add("skin.scene", "all joint ancestors must belong to the selected scene")
        return len(expanded)

    def _validate_mesh_bindings(self) -> None:
        nodes = self.document.get("nodes", [])
        bindings: dict[int, list[tuple[int, Any]]] = {}
        if isinstance(nodes, list):
            for node_index, node in enumerate(nodes):
                if isinstance(node, dict) and isinstance(node.get("mesh"), int):
                    bindings.setdefault(node["mesh"], []).append((node_index, node.get("skin")))
        meshes = self.document.get("meshes", [])
        if not isinstance(meshes, list):
            return
        for mesh_index in range(len(meshes)):
            mesh_bindings = bindings.get(mesh_index, [])
            if not mesh_bindings:
                self.add(
                    "skin.mesh_binding",
                    "every mesh in a skinned GLB must be instantiated by a node using skin 0",
                    mesh=mesh_index,
                )
                continue
            for node_index, skin_index in mesh_bindings:
                if skin_index != 0:
                    self.add(
                        "skin.mesh_binding",
                        f"mesh node {node_index} must use skin 0",
                        mesh=mesh_index,
                    )

    def _validate_joint_ranges(self, joint_count: int) -> None:
        for mesh, primitive_index, primitive in self.mesh_primitives:
            attributes = primitive.get("attributes", {})
            if not isinstance(attributes, dict) or not isinstance(attributes.get("JOINTS_0"), int):
                continue
            accessor_index = attributes["JOINTS_0"]
            values = self._decode_accessor(accessor_index, mesh, primitive_index, "JOINTS_0")
            if values is None:
                continue
            for vertex, lanes in enumerate(values):
                for value in lanes:
                    joint = int(value)
                    if joint < 0 or joint >= joint_count:
                        self.add(
                            "skin.joint_range",
                            f"joint index {joint} is outside skin 0",
                            mesh=mesh,
                            primitive=primitive_index,
                            joint=joint,
                            accessor=accessor_index,
                            vertex=vertex,
                            attribute="JOINTS_0",
                        )
                        break

    def _validate_animations(self, skinned: bool, skins: Any) -> None:
        animations = self.document.get("animations", [])
        if not isinstance(animations, list):
            self.add("animation.invalid", "animations must be an array")
            return
        if not animations:
            return
        if not skinned:
            if self.profile != "morph":
                self.add("animation.static", "bake a static pose and remove animations before export")
            return
        joint_nodes: set[int] = set()
        if isinstance(skins, list) and skins and isinstance(skins[0], dict):
            raw_joints = skins[0].get("joints", [])
            if isinstance(raw_joints, list):
                joint_nodes = {value for value in raw_joints if isinstance(value, int)}
        seen_names: set[str] = set()
        for animation_index, animation in enumerate(animations):
            if not isinstance(animation, dict):
                self.add("animation.invalid", f"animation {animation_index} must be an object")
                continue
            name = animation.get("name")
            if not isinstance(name, str) or not name or any(char not in "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-" for char in name):
                self.add("animation.name", f"animation {animation_index} has an unsafe or empty name")
            elif name in seen_names:
                self.add("animation.name", f"animation name {name!r} is duplicated")
            else:
                seen_names.add(name)
            channels = animation.get("channels", [])
            if not isinstance(channels, list) or not channels:
                self.add("animation.empty", f"animation {animation_index} has no channels")
                continue
            seen_weights = False
            for channel_index, channel in enumerate(channels):
                target = channel.get("target", {}) if isinstance(channel, dict) else {}
                path = target.get("path") if isinstance(target, dict) else None
                node = target.get("node") if isinstance(target, dict) else None
                if self.profile == "skinned_morph" and path == "weights":
                    if seen_weights or type(node) is not int or node != self.morph_node:
                        self.add("morph.channel", "only one weights channel on the mesh is allowed")
                    else:
                        self._validate_weight_channel(animation, channel)
                    seen_weights = True
                    continue
                if path not in ("translation", "rotation", "scale"):
                    self.add(
                        "animation.path",
                        f"animation {animation_index} channel {channel_index} uses unsupported path {path!r}",
                    )
                if type(node) is not int or node not in joint_nodes:
                    self.add(
                        "animation.target",
                        f"animation {animation_index} channel {channel_index} targets a node outside skin 0",
                        joint=node if isinstance(node, int) else None,
                    )

    def read_accessor(self, index: int) -> list[tuple[float | int, ...]]:
        """Return decoded lanes for profile readback, sharing the validation cache."""
        if type(index) is not int or not 0 <= index < len(self.document["accessors"]):
            raise GlbError(f"invalid accessor index {index}")
        values = self._decode_accessor(index, None, None, "readback")
        if values is None:
            raise GlbError(f"cannot decode accessor {index}")
        return values

    def _decode_accessor(
        self, index: int, mesh: int | None, primitive: int | None, attribute: str
    ) -> list[tuple[float | int, ...]] | None:
        if index in self._decoded_accessors:
            return self._decoded_accessors[index]
        if index in self._accessor_failures:
            return None
        try:
            values = self._decode_accessor_unchecked(index)
        except (KeyError, IndexError, TypeError, ValueError, struct.error) as error:
            self._accessor_failures.add(index)
            self.add(
                "accessor.data",
                f"cannot read accessor: {error}",
                mesh=mesh,
                primitive=primitive,
                accessor=index,
                attribute=attribute,
            )
            return None
        self._decoded_accessors[index] = values
        return values

    def _decode_accessor_unchecked(self, index: int) -> list[tuple[float | int, ...]]:
        accessors = self.document["accessors"]
        accessor = accessors[index]
        if "sparse" in accessor:
            raise ValueError("sparse accessor data is unsupported")
        view_index = accessor.get("bufferView")
        if type(view_index) is not int:
            raise ValueError("accessor has no bufferView")
        views = self.document.get("bufferViews", [])
        if not isinstance(views, list) or not 0 <= view_index < len(views):
            raise ValueError("invalid bufferView reference")
        view = views[view_index]
        if not isinstance(view, dict) or type(view.get("buffer")) is not int or view["buffer"] != 0:
            raise ValueError("only the GLB binary buffer is supported")
        component_type = accessor.get("componentType")
        accessor_type = accessor.get("type")
        if component_type not in COMPONENTS or accessor_type not in TYPE_WIDTHS:
            raise ValueError("unsupported accessor format")
        count = accessor.get("count")
        if type(count) is not int or count <= 0:
            raise ValueError("invalid accessor count")
        format_char, component_size = COMPONENTS[component_type]
        width = TYPE_WIDTHS[accessor_type]
        element_size = component_size * width
        stride = view.get("byteStride", element_size)
        if (type(stride) is not int or stride < element_size or
                ("byteStride" in view and (stride > 252 or stride % 4))):
            raise ValueError("invalid byte stride")
        start = view.get("byteOffset", 0)
        relative = accessor.get("byteOffset", 0)
        length = view.get("byteLength", 0)
        if (any(type(x) is not int or x < 0 for x in (start, relative, length))
                or start % component_size or relative % component_size):
            raise ValueError("invalid byte offset")
        offset = start + relative
        view_end = start + length
        if count and offset + (count - 1) * stride + element_size > view_end:
            raise ValueError("accessor exceeds its bufferView")
        if view_end > len(self.binary):
            raise ValueError("bufferView exceeds the GLB binary chunk")
        unpack_format = "<" + format_char * width
        normalized = accessor.get("normalized") is True
        result: list[tuple[float | int, ...]] = []
        for element in range(count):
            lanes = struct.unpack_from(unpack_format, self.binary, offset + element * stride)
            if normalized and component_type != 5126:
                lanes = tuple(self._normalize_component(value, component_type) for value in lanes)
            result.append(lanes)
        return result

    @staticmethod
    def _normalize_component(value: int, component_type: int) -> float:
        if component_type == 5120:
            return max(float(value) / 127.0, -1.0)
        if component_type == 5121:
            return float(value) / 255.0
        if component_type == 5122:
            return max(float(value) / 32767.0, -1.0)
        if component_type == 5123:
            return float(value) / 65535.0
        return float(value)


def parse_glb(path: Path) -> tuple[dict[str, Any], bytes]:
    return parse_glb_bytes(path.read_bytes())


def parse_glb_bytes(
    data: bytes, *, json_loader: Callable[[str], Any] = json.loads,
    kit: bool = False, processor: Path | None = None, grows: bool | None = None,
) -> tuple[dict[str, Any], bytes]:
    """Parse the same immutable bytes used for a file digest."""
    if len(data) < 12:
        raise GlbError("file is shorter than the GLB header")
    magic, version, declared_length = struct.unpack_from("<4sII", data, 0)
    if magic != GLB_MAGIC:
        raise GlbError("file does not have the GLB magic")
    if version != GLB_VERSION:
        raise GlbError(f"unsupported GLB version {version}")
    if declared_length != len(data):
        raise GlbError("GLB header length does not match file length")

    offset = 12
    chunks: list[tuple[int, bytes]] = []
    while offset < len(data):
        if offset + 8 > len(data):
            raise GlbError("truncated GLB chunk header")
        chunk_length, chunk_type = struct.unpack_from("<II", data, offset)
        offset += 8
        end = offset + chunk_length
        if end > len(data):
            raise GlbError("truncated GLB chunk")
        chunks.append((chunk_type, data[offset:end]))
        offset = end
    if not chunks or chunks[0][0] != JSON_CHUNK:
        raise GlbError("the first GLB chunk must be JSON")
    if sum(1 for chunk_type, _ in chunks if chunk_type == JSON_CHUNK) != 1:
        raise GlbError("GLB must contain exactly one JSON chunk")
    try:
        text = chunks[0][1].decode("utf-8").rstrip(" \t\r\n\0")
        document = json_loader(text)
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise GlbError(f"invalid GLB JSON chunk: {error}") from error
    if not isinstance(document, dict):
        raise GlbError("GLB JSON root must be an object")
    asset = document.get("asset")
    if not isinstance(asset, dict) or asset.get("version") != "2.0":
        raise GlbError("GLB asset.version must be 2.0")
    binary_chunks = [payload for chunk_type, payload in chunks if chunk_type == BIN_CHUNK]
    if len(binary_chunks) != 1:
        raise GlbError("GLB must contain exactly one binary chunk")
    check_plant_profile(document, text, grows)
    used = document.get("extensionsUsed", [])
    if kit and isinstance(used, list) and any(
        name in used for name in ("EXT_meshopt_compression", "KHR_mesh_quantization")
    ):
        return _decode_kit_geometry(data, processor, json_loader)
    buffers = document.get("buffers", [])
    if not isinstance(buffers, list) or len(buffers) != 1 or not isinstance(buffers[0], dict):
        raise GlbError("GLB must declare exactly one buffer")
    if "uri" in buffers[0]:
        raise GlbError("GLB buffer must use the embedded binary chunk")
    byte_length = buffers[0].get("byteLength")
    if not isinstance(byte_length, int) or byte_length < 0 or byte_length > len(binary_chunks[0]):
        raise GlbError("declared buffer length exceeds the binary chunk")
    return document, binary_chunks[0][:byte_length]


def _decode_kit_geometry(data, processor, json_loader):
    """Use the importer on the immutable input, then run all ordinary profile checks."""
    tool = processor or os.environ.get("LUMINUMBRA_ASSET_PROCESSOR", "asset_processor")
    with tempfile.TemporaryDirectory() as work:
        source = Path(work) / "source.glb"
        decoded = Path(work) / "decoded.glb"
        source.write_bytes(data)
        try:
            result = subprocess.run([tool, source, decoded, "--decode-kit"], capture_output=True)
        except OSError as error:
            raise GlbError(f"Set LUMINUMBRA_ASSET_PROCESSOR for compressed kits: {error}") from error
        if result.returncode:
            raise GlbError(result.stderr.decode("utf-8", errors="replace").strip() or "meshopt.decode")
        return parse_glb_bytes(decoded.read_bytes(), json_loader=json_loader)


def validate_wind_lods(parts, wind_glbs: set[str]) -> None:
    """A single GLB has no knowledge of its sibling authored levels."""
    for part in parts:
        if len({lod["glb"] in wind_glbs for lod in part["lods"]}) > 1:
            raise GlbError(f"kit.lod.wind: {part['id']} requires _WIND on every LOD")


def report_for_path(path: Path, profile: str = "ordinary", matlib=None, *,
                    processor: Path | None = None,
                    grows: bool | None = None) -> tuple[dict[str, Any], int]:
    try:
        document, binary = parse_glb_bytes(path.read_bytes(), kit=profile in ("kit", "morph"),
                                           processor=processor, grows=grows)
    except (OSError, GlbError) as error:
        finding = {
            "rule_id": error.rule if isinstance(error, GlbProfileError) else "glb.invalid",
            "severity": "error",
            "message": str(error),
            "location": empty_location(),
        }
        return {
            "path": os.fspath(path),
            "valid": False,
            "profile": None,
            "validation_profile": profile,
            "findings": [finding],
        }, 1
    validator = Validator(path, document, binary, profile, matlib, processor=processor)
    return report_for_validator(validator, grows=grows)


def report_for_validator(validator: Validator, *,
                         grows: bool | None = None) -> tuple[dict[str, Any], int]:
    """Run the CLI profile on already decoded bytes, preserving the accessor cache."""
    detected = validator.validate(grows=grows)
    report = {
        "path": os.fspath(validator.source),
        "valid": not validator.findings,
        "profile": detected,
        "validation_profile": validator.profile,
        "findings": validator.findings,
    }
    if validator.body_role is not None:
        report["body"] = {"role": validator.body_role, "triangles": validator.body_triangles}
    if validator.has_wind:
        report["wind"] = True
    # Check every slot when a kit uses a layered surface or authored emission.
    if report["valid"] and any(len(record) > 1 or "layers" in validator.finish.TABLE["classes"][record["class"]]
                               for record in validator.finish_records):
        report["finishes"] = {"schema": "luminumbra.kit_finishes.v1", "materials": validator.finish_records}
    if report["valid"] and validator.direct_textures:
        report["direct_textures"] = validator.direct_textures
    return report, 0 if report["valid"] else 1


USAGE = "validate_glb.py [--json] [--pretty] [--profile ordinary|kit|morph|skinned_morph] [--matlib DIR SHA256 REGISTRY] [--processor PATH] FILE.glb"


def _usage_error(message: str) -> int:
    json.dump(
        {
            "error": "usage",
            "message": message,
            "usage": USAGE,
        },
        sys.stderr,
        sort_keys=True,
    )
    sys.stderr.write("\n")
    return 2


def main(argv: Iterable[str] | None = None) -> int:
    args = list(sys.argv[1:] if argv is None else argv)
    if args in (["-h"], ["--help"]):
        print(f"usage: {USAGE}")
        return 0
    pretty = "--pretty" in args
    args = [arg for arg in args if arg not in ("--json", "--pretty")]
    profile = "ordinary"
    if "--profile" in args:
        position = args.index("--profile")
        if position + 1 >= len(args) or args[position + 1] not in PROFILES:
            return _usage_error(f"--profile must be one of {', '.join(PROFILES)}")
        profile = args[position + 1]
        del args[position : position + 2]
    processor = None
    if "--processor" in args:
        position = args.index("--processor")
        if position + 1 >= len(args):
            return _usage_error("--processor requires the asset_processor path")
        processor = Path(args[position + 1])
        del args[position : position + 2]
    library = None
    if "--matlib" in args:
        pos = args.index("--matlib")
        if profile != "kit" or pos + 3 >= len(args):
            return _usage_error("--matlib requires --profile kit and DIR SHA256 REGISTRY")
        sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "assets"))
        import matlib
        directory, pin, registry = args[pos + 1:pos + 4]
        del args[pos:pos + 4]
        try:
            library = pin, matlib.load(directory, pin, registry)[1]
        except (ValueError, OSError, RecursionError) as error:
            print(f"Library refused: {error}", file=sys.stderr)
            return 1
    if len(args) != 1:
        return _usage_error("exactly one GLB path is required")
    path = Path(args[0])
    if path.suffix.lower() != ".glb":
        return _usage_error("input path must end in .glb")
    if not path.is_file():
        return _usage_error(f"input file does not exist: {path}")
    report, exit_code = report_for_path(path, profile, library, processor=processor)
    json.dump(report, sys.stdout, indent=2 if pretty else None, sort_keys=True)
    sys.stdout.write("\n")
    return exit_code


if __name__ == "__main__":
    raise SystemExit(main())
