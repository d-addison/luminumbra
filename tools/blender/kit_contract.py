"""Offline member contracts shared by the engine importer and producer SDK."""

from __future__ import annotations

import hashlib
import json
import math
import re
import sys

MIB = 1 << 20
ID = re.compile(r"[a-z][a-z0-9_]{0,63}")
GLB = re.compile(r"(?:[a-z0-9][a-z0-9_.-]{0,63}/){0,7}[a-z][a-z0-9_]{0,63}\.glb")
SHA = re.compile(r"[a-f0-9]{64}")


TRIANGLES = {
    ("placed", "default"): (12000, 7200, 4200, 2400, 600),
    ("placed", "hero"): (24000, 14400, 8400, 4800, 600),
    ("held", "default"): (30000, 18000, 10500, 6000, 600),
    ("held", "hero"): (60000, 36000, 21000, 12000, 600),
}


def detail_budget(part):
    role, tier = part.get("detail_role", "placed"), part.get("detail_tier", "default")
    # Placed sets are sized by density. A 4k set requires hero opt-in.
    if role == "held":
        edge = 4096 if tier == "hero" else 2048
    else:
        edge = None if tier == "hero" else 4096 - 1
    return TRIANGLES[role, tier], edge


def valid_deviation(value, previous):
    return type(value) in (int, float) and 0 < value <= sys.float_info.max and value >= previous


class Refusal(ValueError):
    def __init__(self, rule, **where):
        super().__init__(rule)
        self.rule = rule
        self.where = where


def require(test, rule, **where):
    if not test:
        raise Refusal(rule, **where)


def canonical(record):
    return json.dumps(
        record, ensure_ascii=False, sort_keys=True, separators=(",", ":"), allow_nan=False
    ).encode("utf-8")


def digest(data):
    return hashlib.sha256(data).hexdigest()


def parse(data, rule="json.invalid"):
    def unique(pairs):
        obj = dict(pairs)
        require(len(obj) == len(pairs), rule)
        return obj

    def depth(value, n):
        require(n <= 32, rule)
        if isinstance(value, (dict, list)):
            for item in value.values() if isinstance(value, dict) else value:
                depth(item, n + 1)

    try:
        obj = json.loads(
            data.decode("utf-8-sig") if isinstance(data, bytes) else data, object_pairs_hook=unique
        )
        depth(obj, 0)
        canonical(obj)  # Refuse unpaired surrogates and non-finite numbers, even in extras.
        return obj
    except (ValueError, RecursionError, OverflowError):
        raise Refusal(rule) from None


def fields(row, keys, rule="rig.fields", optional=()):
    required = set(keys.split())
    require(isinstance(row, dict) and required <= row.keys() <= required.union(optional), rule)


def identifier(value, rule="rig.id"):
    require(isinstance(value, str) and ID.fullmatch(value), rule)
    return value


def integer(value, lo=0, hi=(1 << 63) - 1):
    return type(value) is int and lo <= value <= hi


def number(value):
    return type(value) in (int, float) and math.isfinite(value) and abs(value) < (1 << 63) / 1e6


def inventory(glbs):
    require(isinstance(glbs, dict) and glbs, "kit.inventory")
    for name, sha in sorted(glbs.items()):
        require(len(name) <= 255 and GLB.fullmatch(name), "kit.path")
        require(isinstance(sha, str) and SHA.fullmatch(sha), "kit.digest")


def variant_warnings(doc, strict=False):
    """Join validated scatter parts to their species within the current bundle."""
    scatter = {part["id"] for part in doc["parts"] if part["kind"] == "scatter"}
    groups = doc.get("species_variants", {})
    require(isinstance(groups, dict), "kit.variants", reason="expected species_variants object")
    trees = doc.get("tree_species", list(groups))
    require(isinstance(trees, list) and all(isinstance(key, str) and key in groups for key in trees)
            and len(set(trees)) == len(trees), "kit.variants", reason="invalid tree_species")
    trees = set(trees)
    used = set()
    warnings = []
    for anchor, ids in sorted(groups.items()):
        require(isinstance(anchor, str) and ID.fullmatch(anchor), "kit.variants",
                reason="invalid variant anchor")
        require(isinstance(ids, list) and 1 <= len(ids) <= 5, "kit.variants", part=anchor,
                reason=f"species {anchor} needs 1 to 5 variants")
        require(ids[0] == anchor, "kit.variants", part=anchor,
                reason=f"first variant must be {anchor}")
        for part in ids:
            require(isinstance(part, str) and part in scatter, "kit.variants", part=anchor,
                    reason=f"unresolved scatter variant {part}")
            require(part not in used, "kit.variants", part=anchor, reason=f"duplicate variant {part}")
            used.add(part)
        if anchor in trees and len(ids) < 3:
            warnings.append(f"species {anchor} needs 3 to 5 variants, found {len(ids)}")
        elif len(ids) < 2:
            warnings.append(f"scatter {anchor} needs at least 2 variants")
    for part in sorted(scatter - used):
        problem = f"species {part} has one part and needs 3 to 5 variants"
        require(doc["schema"] == "luminumbra.asset_kit.v1",
                "kit.variants", part=part, reason=problem)
        warnings.append(problem)
    if strict and warnings:
        raise Refusal("kit.variants", reason="\n".join(warnings))
    return warnings


def manifest(doc):
    require(isinstance(doc, dict) and doc.get("schema") in
            ("luminumbra.asset_kit.v1", "luminumbra.asset_kit.v2"), "kit.schema")
    keys = "schema kit_id material_version acoustic_version glbs parts"
    if doc["schema"] == "luminumbra.asset_kit.v2" and "species_variants" in doc:
        keys += " species_variants"
    if doc["schema"] == "luminumbra.asset_kit.v2" and "tree_species" in doc:
        keys += " tree_species"
    fields(doc, keys, "kit.fields")
    identifier(doc["kit_id"], "kit.id")
    for key in ("material_version", "acoustic_version"):
        require(integer(doc[key], 1, 1), "kit.version")
    inventory(doc["glbs"])
    require(isinstance(doc["parts"], list) and doc["parts"], "kit.parts")
    ids, sounds, used = set(), set(), set()
    for part in doc["parts"]:
        fields(part, "id kind sound_id lods", "kit.fields")
        key = identifier(part["id"], "kit.id")
        require(key not in ids, "kit.duplicate", part=key)
        ids.add(key)
        require(part["kind"] in ("surface", "scatter"), "kit.kind", part=key)
        sound = identifier(part["sound_id"], "kit.id")
        require(sound not in sounds, "kit.sound", part=key)
        sounds.add(sound)
        require(isinstance(part["lods"], list) and 1 <= len(part["lods"]) <= 4, "kit.lods", part=key)
        levels = set()
        for level, lod in enumerate(part["lods"]):
            fields(lod, "level glb", "kit.fields")
            require(integer(lod["level"], level, level), "kit.level", part=key, lod=level)
            name = lod["glb"]
            require(isinstance(name, str) and name in doc["glbs"], "kit.unresolved", part=key, lod=level)
            require(name not in levels, "kit.repeated", part=key, lod=level)
            levels.add(name)
            used.add(name)
    require(used == doc["glbs"].keys(), "kit.unused")
    return doc


def biome_join(doc, atlas, mapping, expected):
    """Optional ordered world projection. Rigs never enter the biome join."""
    fields(mapping, "schema kit_id surface scatter", "biome.fields")
    require(
        mapping["schema"] == "luminumbra.biome_content.v1"
        and mapping["kit_id"] == doc["kit_id"]
        and atlas["schema"] == "luminumbra.biome_table.v1",
        "biome.schema",
    )
    parts = {part["id"]: part["kind"] for part in doc["parts"]}
    used = {"surface": set(), "scatter": set()}
    referenced, names, ids = set(), set(), set()
    projection = []
    require(isinstance(atlas["biomes"], list) and atlas["biomes"], "biome.rows")
    for row in atlas["biomes"]:
        index, name = row["id"], identifier(row["name"], "biome.id")
        require(integer(index, 0, 254) and index not in ids and name not in names, "biome.id")
        ids.add(index)
        names.add(name)
        palette, scatter = row["surface"], row["vegetation"]["scatter"]
        fields(palette, "top filler depth underwater", "biome.fields")
        require(isinstance(scatter, list) and scatter and len(set(scatter)) == len(scatter), "biome.scatter")
        for kind, keys in (("surface", palette.values()), ("scatter", scatter)):
            for key in keys:
                grammar = r"[A-Z][a-zA-Z0-9_]{0,63}" if kind == "surface" else ID
                require(re.fullmatch(grammar, key) and key in mapping[kind], "biome.key")
                part = mapping[kind][key]
                require(parts.get(part) == kind, "biome.part")
                used[kind].add(key)
                if kind == "scatter" and doc["schema"] == "luminumbra.asset_kit.v2":
                    require(part in doc["species_variants"], "biome.part")
                    referenced.update(doc["species_variants"][part])
                else:
                    referenced.add(part)
        projection.append([index, name, palette, scatter])
    require(referenced == parts.keys() and all(used[k] == mapping[k].keys() for k in used), "biome.unused")
    identity = digest(canonical([atlas["schema"], projection, mapping, doc]))
    require(identity == expected, "biome.digest")
    return {
        "sha256": identity,
        "surface": 4 * len(projection),
        "scatter": sum(len(row[3]) for row in projection),
    }
