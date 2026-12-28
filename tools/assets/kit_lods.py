"""Independent readback of the engine's compiled prop LOD manifest."""

from __future__ import annotations

import hashlib
import math
import struct
from pathlib import Path

from kit_contract import detail_budget, valid_deviation
from luminumbra_author.contracts import parse_json
from luminumbra_author.formats import mesh_info

# Acceptance limits from prop-kit-contract.md. Never take budgets from the delivery.
TRIANGLE_PERCENT = (100, 60, 35, 20)
LOD4_MAX_TRIANGLES = 600
SWITCH_PIXELS = (0, 200, 100, 50, 25)


def check_draws(row, mesh):
    draws = row["draws"]
    if not isinstance(draws, list) or not draws:
        raise ValueError(f"{mesh}: missing material draws")
    end = 0
    for draw in draws:
        index = draw["index_end"]
        if (type(index) is not int or index <= end or index % 3
                or type(draw["material"]) is not int or draw["material"] < -1):
            raise ValueError(f"{mesh}: invalid material draw")
        end = index
    if end != row["triangles"] * 3:
        raise ValueError(f"{mesh}: incomplete material draws")


def readback(directory: Path, source: dict, pin: str):
    doc = parse_json((directory / "kit.lods.json").read_bytes())
    if (doc["schema"] != "luminumbra.kit_lods.v1" or doc["kit_id"] != source["kit_id"]
            or doc["asset_kit_sha256"] != pin
            or doc["parts"].keys() != {p["id"] for p in source["parts"]}):
        raise ValueError("compiled kit identity mismatch")
    for part in source["parts"]:
        key, authored = part["id"], part["lods"]
        rows = doc["parts"][key]
        caps, _ = detail_budget(part)
        if (not isinstance(authored, list) or not 1 <= len(authored) <= len(SWITCH_PIXELS)
                or any(type(lod["level"]) is not int or lod["level"] != level
                       for level, lod in enumerate(authored))):
            raise ValueError(f"{key}: invalid authored LODs")
        if not isinstance(rows, list) or len(rows) != len(SWITCH_PIXELS) or len(rows) > len(caps):
            raise ValueError(f"{key}: missing LODs")
        strict = part.get("detail_role") == "held" or part.get("detail_tier") == "hero"
        pixel_limit = 1 if strict else 2
        previous = 0
        base_format = None
        formats = ("LMSH", "LMS4", "LMS5")
        if "plant_growth" in part:
            growth = part["plant_growth"]
            formats = ("LMS6",) if growth["grows"] else ("LMS5",)
            adult = next(stage for stage in growth["stages"] if stage["stage"] == "adult")
            caps = (adult.get("closeup_triangles", caps[0]), *caps[1:])
        for level, row in enumerate(rows):
            generated = level >= len(authored)
            glb = authored[0 if generated else level]["glb"]
            mesh = f"{key}.lod{level}.lmesh" if level else f"{key}.lmesh"
            if (type(row["level"]) is not int or row["level"] != level or row["mesh"] != mesh
                    or row["generated"] is not generated or row["material_glb"] != glb):
                raise ValueError(f"{mesh}: LOD provenance mismatch")
            data = (directory / mesh).read_bytes()
            info = mesh_info(data)
            if level == 0:
                if (row.get("detail_role") != part.get("detail_role", "placed")
                        or row.get("detail_tier") != part.get("detail_tier", "default")):
                    raise ValueError(f"{mesh}: LOD detail policy mismatch")
                base_format = info["format"]
                # Static mesh versions store the sphere radius after the centre.
                diameter = 2 * struct.unpack_from("<f", data, 24)[0]
            if (info["format"] not in formats
                    or (generated and info["format"] != base_format)
                    or type(row["triangles"]) is not int
                    or info["triangles"] != row["triangles"]
                    or hashlib.sha256(data).hexdigest() != row["sha256"]):
                raise ValueError(f"{mesh}: compiled LOD readback mismatch")
            if row["triangles"] > caps[level] or (level == 4 and row["triangles"] == 0):
                raise ValueError(f"triangle budget exceeded {key} LOD{level} limit {caps[level]}")
            if generated:
                limit = (LOD4_MAX_TRIANGLES if level == 4 else
                         max(1, rows[0]["triangles"] * TRIANGLE_PERCENT[level] // 100))
                deviation = row.get("max_deviation_m")
                if (type(row.get("generator_version")) is not int or row["generator_version"] != 3
                        or diameter <= 0 or type(deviation) not in (int, float)
                        or not previous <= deviation <= diameter / SWITCH_PIXELS[level] * pixel_limit
                        or type(row.get("error_ppm")) is not int
                        or row["error_ppm"] != math.ceil(deviation * 1_000_000 / diameter)
                        or row["triangles"] > limit
                        or (level > len(authored) and row["triangles"] > rows[level - 1]["triangles"])):
                    raise ValueError(f"{mesh}: generated LOD budget or version")
                previous = deviation
                check_draws(row, mesh)
            else:
                if {"generator_version", "error_ppm", "draws"}.intersection(row):
                    raise ValueError(f"{mesh}: authored LOD has generated metadata")
                if "max_deviation_m" in row or "max_deviation_m" in authored[level]:
                    deviation = row.get("max_deviation_m")
                    if (not valid_deviation(deviation, previous)
                            or deviation != authored[level].get("max_deviation_m")):
                        raise ValueError(f"{mesh}: authored deviation mismatch")
                    previous = deviation
    return doc
