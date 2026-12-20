"""Independent readback of the engine's compiled prop LOD manifest."""

from __future__ import annotations

import hashlib
from pathlib import Path

from kit_contract import detail_budget
from luminumbra_author.contracts import parse_json
from luminumbra_author.formats import mesh_info

# Acceptance limits from prop-kit-contract.md. Never take budgets from the delivery.
TRIANGLE_PERCENT = (100, 60, 35, 20)
LOD4_MAX_TRIANGLES = 600
ERROR_PPM = (0, 5000, 10000, 20000, 20000)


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
        if (not isinstance(authored, list) or not 1 <= len(authored) <= len(ERROR_PPM)
                or any(type(lod["level"]) is not int or lod["level"] != level
                       for level, lod in enumerate(authored))):
            raise ValueError(f"{key}: invalid authored LODs")
        if not isinstance(rows, list) or len(rows) != len(ERROR_PPM) or len(rows) > len(caps):
            raise ValueError(f"{key}: missing LODs")
        base_format = None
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
                base_format = info["format"]
            if (info["format"] not in ("LMSH", "LMS5")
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
                if (type(row["generator_version"]) is not int or row["generator_version"] != 2
                        or type(row["error_ppm"]) is not int
                        or not 0 <= row["error_ppm"] <= ERROR_PPM[level]
                        or row["triangles"] > limit):
                    raise ValueError(f"{mesh}: generated LOD budget or version")
                check_draws(row, mesh)
            elif {"generator_version", "error_ppm", "draws"}.intersection(row):
                raise ValueError(f"{mesh}: authored LOD has generated metadata")
    return doc
