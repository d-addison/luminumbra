"""Blender 5.2.5 preset library for the kit finish classes (standard library only).

The finish-class table (kit_finish.json) is the engine contract. This module derives, for every
class in that table, the Principled BSDF parameters an EEVEE preview must use so the preview and
the engine agree, and the same reference sample the engine shader-ball suite renders. The derived
data is committed as kit_finish_presets.json and regenerated with `--write`; a unit test fails when
the committed file, the table or the recipes drift apart, and a class with no recipe fails closed.

Nothing here imports bpy at module scope. `install()` receives the bpy module, so the generated
data is validated headlessly and the Blender side is a thin loop over it.
"""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import sys

SCHEMA = "luminumbra.kit_finish_presets.v1"
HERE = Path(__file__).resolve().parent
TABLE_PATH = HERE / "kit_finish.json"
PRESETS_PATH = HERE / "kit_finish_presets.json"
CLASS_KEY = "luminumbra_material_class"
GROUP_PREFIX = "LUM_Finish_"
LUMA = (0.2126, 0.7152, 0.0722)

# Reference samples. Values are scene-linear. `ball` is a factor-only material; `cloth` is a
# two-tone weave whose texels alternate between the lo and hi values, so the capture exercises
# the texture rules (roughness median and p5, metallic p99, luminance on metallic texels).
# Classes a later finish lane adds to kit_finish.json already have a recipe here; the generator
# only emits classes the table defines, and a table class with no recipe is an error.
RECIPES = {
    "matte_dielectric": {
        "ball": {"base_color": [0.33, 0.30, 0.27], "metallic": 0.0, "roughness": 0.80},
        "cloth": {"base_a": [0.42, 0.34, 0.24], "base_b": [0.22, 0.26, 0.30],
                  "roughness_lo": 0.70, "roughness_hi": 0.90, "metallic_lo": 0.0, "metallic_hi": 0.0},
        "specular": 0.4,
    },
    "painted_worn_metal": {
        "ball": {"base_color": [0.62, 0.60, 0.58], "metallic": 1.0, "roughness": 0.55},
        "cloth": {"base_a": [0.55, 0.20, 0.16], "base_b": [0.66, 0.64, 0.62],
                  "roughness_lo": 0.52, "roughness_hi": 0.70, "metallic_lo": 0.0, "metallic_hi": 1.0},
        "specular": 0.5,
    },
    "glossy_dielectric": {
        "ball": {"base_color": [0.30, 0.12, 0.10], "metallic": 0.0, "roughness": 0.35},
        "cloth": {"base_a": [0.32, 0.14, 0.12], "base_b": [0.14, 0.18, 0.30],
                  "roughness_lo": 0.30, "roughness_hi": 0.45, "metallic_lo": 0.0, "metallic_hi": 0.0},
        "specular": 0.5,
    },
    "clearcoat": {
        "ball": {"base_color": [0.10, 0.16, 0.34], "metallic": 0.0, "roughness": 0.45},
        "cloth": {"base_a": [0.12, 0.18, 0.36], "base_b": [0.30, 0.10, 0.10],
                  "roughness_lo": 0.40, "roughness_hi": 0.55, "metallic_lo": 0.0, "metallic_hi": 0.0},
        "specular": 0.5, "coat": 1.0, "coat_roughness": 0.08,
    },
    "sheen": {
        "ball": {"base_color": [0.30, 0.10, 0.22], "metallic": 0.0, "roughness": 0.85},
        "cloth": {"base_a": [0.32, 0.12, 0.24], "base_b": [0.18, 0.08, 0.14],
                  "roughness_lo": 0.80, "roughness_hi": 0.95, "metallic_lo": 0.0, "metallic_hi": 0.0},
        "specular": 0.3, "sheen": 0.8, "sheen_roughness": 0.5,
    },
    "pearlescent": {
        "ball": {"base_color": [0.70, 0.68, 0.72], "metallic": 0.0, "roughness": 0.30},
        "cloth": {"base_a": [0.72, 0.70, 0.74], "base_b": [0.56, 0.60, 0.70],
                  "roughness_lo": 0.25, "roughness_hi": 0.40, "metallic_lo": 0.0, "metallic_hi": 0.0},
        "specular": 0.6, "coat": 0.6, "coat_roughness": 0.15,
    },
    "iridescent_metal": {
        "ball": {"base_color": [0.76, 0.74, 0.78], "metallic": 1.0, "roughness": 0.22},
        "cloth": {"base_a": [0.76, 0.74, 0.78], "base_b": [0.68, 0.70, 0.74],
                  "roughness_lo": 0.16, "roughness_hi": 0.30, "metallic_lo": 1.0, "metallic_hi": 1.0},
        "specular": 0.5,
    },
    "polished_metal": {
        "ball": {"base_color": [0.80, 0.78, 0.74], "metallic": 1.0, "roughness": 0.18},
        "cloth": {"base_a": [0.80, 0.78, 0.74], "base_b": [0.72, 0.70, 0.68],
                  "roughness_lo": 0.12, "roughness_hi": 0.25, "metallic_lo": 1.0, "metallic_hi": 1.0},
        "specular": 0.5,
    },
    "brushed_metal": {
        "ball": {"base_color": [0.70, 0.68, 0.66], "metallic": 1.0, "roughness": 0.42},
        "cloth": {"base_a": [0.70, 0.68, 0.66], "base_b": [0.60, 0.58, 0.56],
                  "roughness_lo": 0.36, "roughness_hi": 0.50, "metallic_lo": 1.0, "metallic_hi": 1.0},
        "specular": 0.5,
    },
    "eye": {
        "ball": {"base_color": [0.80, 0.78, 0.74], "metallic": 0.0, "roughness": 0.10},
        "cloth": {"base_a": [0.80, 0.78, 0.74], "base_b": [0.20, 0.34, 0.50],
                  "roughness_lo": 0.08, "roughness_hi": 0.14, "metallic_lo": 0.0, "metallic_hi": 0.0},
        "specular": 0.6, "coat": 1.0, "coat_roughness": 0.03,
    },
    "thin_translucent": {
        "ball": {"base_color": [0.55, 0.50, 0.30], "metallic": 0.0, "roughness": 0.60},
        "cloth": {"base_a": [0.56, 0.52, 0.32], "base_b": [0.40, 0.46, 0.28],
                  "roughness_lo": 0.55, "roughness_hi": 0.70, "metallic_lo": 0.0, "metallic_hi": 0.0},
        "specular": 0.4, "subsurface": 0.3,
    },
    "subsurface": {
        "ball": {"base_color": [0.80, 0.62, 0.48], "metallic": 0.0, "roughness": 0.45},
        "cloth": {"base_a": [0.82, 0.64, 0.50], "base_b": [0.70, 0.48, 0.40],
                  "roughness_lo": 0.40, "roughness_hi": 0.55, "metallic_lo": 0.0, "metallic_hi": 0.0},
        "specular": 0.5, "subsurface": 1.0,
    },
    "glass": {
        "ball": {"base_color": [0.90, 0.95, 1.00], "metallic": 0.0, "roughness": 0.05},
        "cloth": {"base_a": [0.90, 0.95, 1.00], "base_b": [0.80, 0.90, 0.95],
                  "roughness_lo": 0.03, "roughness_hi": 0.08, "metallic_lo": 0.0, "metallic_hi": 0.0},
        "specular": 0.5, "transmission": 1.0, "ior": 1.45,
        "capture": "pending", "pending_reason": "refractive glass is not rendered by the static profile",
    },
}


def luminance(color):
    return sum(w * c for w, c in zip(LUMA, color))


def principled(recipe):
    """Principled BSDF inputs (Blender 5.x socket names) for the recipe's ball sample."""
    ball = recipe["ball"]
    return {
        "Base Color": [*ball["base_color"], 1.0],
        "Metallic": ball["metallic"],
        "Roughness": ball["roughness"],
        "Specular IOR Level": recipe.get("specular", 0.5),
        "Coat Weight": recipe.get("coat", 0.0),
        "Coat Roughness": recipe.get("coat_roughness", 0.03),
        "Sheen Weight": recipe.get("sheen", 0.0),
        "Sheen Roughness": recipe.get("sheen_roughness", 0.5),
        "Subsurface Weight": recipe.get("subsurface", 0.0),
        "Transmission Weight": recipe.get("transmission", 0.0),
        "IOR": recipe.get("ior", 1.5),
    }


def build_presets(table=None, recipes=None):
    """Derive the preset document from the finish table. A class with no recipe is an error."""
    table = json.loads(TABLE_PATH.read_bytes()) if table is None else table
    recipes = RECIPES if recipes is None else recipes
    classes = table["classes"]
    missing = sorted(set(classes) - set(recipes))
    if missing:
        raise ValueError("finish classes without a preview recipe: " + ", ".join(missing))
    out = {}
    for name in sorted(classes):
        recipe = recipes[name]
        entry = {
            "limits": classes[name],
            "principled": principled(recipe),
            "ball": recipe["ball"],
            "cloth": recipe["cloth"],
            "node_group": GROUP_PREFIX + name,
            "material_property": {CLASS_KEY: name},
        }
        if "capture" in recipe:
            entry["capture"] = recipe["capture"]
            entry["pending_reason"] = recipe["pending_reason"]
        out[name] = entry
    return {
        "schema": SCHEMA,
        "default": table["default"],
        "extensions": table["legacy_extensions"],
        "classes": out,
    }


def render(document, depth=0):
    """Stable JSON: sorted keys, objects one member per line, short arrays inline."""
    if isinstance(document, dict):
        if not document:
            return "{}"
        pad = "  " * (depth + 1)
        members = [f"{pad}{json.dumps(key)}: {render(document[key], depth + 1)}" for key in sorted(document)]
        return "{\n" + ",\n".join(members) + "\n" + "  " * depth + "}"
    text = json.dumps(document)
    return text + "\n" if depth == 0 else text


def node_group_spec(name, entry):
    """Nodes and links of one preset node group, as plain data."""
    inputs = entry["principled"]
    return {
        "name": entry["node_group"],
        "nodes": [
            {"id": "principled", "type": "ShaderNodeBsdfPrincipled", "inputs": inputs},
            {"id": "output", "type": "NodeGroupOutput"},
        ],
        "links": [{"from": "principled.BSDF", "to": "output.Shader"}],
        "outputs": [{"name": "Shader", "type": "NodeSocketShader"}],
        "label": name,
    }


def install(bpy, document=None):
    """Create one node group and one material per class. Idempotent; returns the class names."""
    document = json.loads(PRESETS_PATH.read_bytes()) if document is None else document
    created = []
    for name, entry in sorted(document["classes"].items()):
        spec = node_group_spec(name, entry)
        group = bpy.data.node_groups.get(spec["name"]) or bpy.data.node_groups.new(
            spec["name"], "ShaderNodeTree")
        group.nodes.clear()
        for item in spec["outputs"]:
            group.interface.new_socket(item["name"], in_out="OUTPUT", socket_type=item["type"])
        nodes = {}
        for node in spec["nodes"]:
            made = group.nodes.new(node["type"])
            nodes[node["id"]] = made
            for socket, value in node.get("inputs", {}).items():
                made.inputs[socket].default_value = value
        for link in spec["links"]:
            source, source_socket = link["from"].split(".")
            target, target_socket = link["to"].split(".")
            group.links.new(nodes[source].outputs[source_socket], nodes[target].inputs[target_socket])
        material = bpy.data.materials.get("LUM_" + name) or bpy.data.materials.new("LUM_" + name)
        material.use_nodes = True
        for key, value in entry["material_property"].items():
            material[key] = value
        created.append(name)
    return created


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--write", action="store_true", help="regenerate kit_finish_presets.json")
    args = parser.parse_args(argv)
    text = render(build_presets())
    if args.write:
        PRESETS_PATH.write_text(text, encoding="utf-8", newline="\n")
        return 0
    if PRESETS_PATH.read_text(encoding="utf-8") != text:
        print("kit_finish_presets.json is stale; run with --write", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
