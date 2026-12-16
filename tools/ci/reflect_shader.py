"""Reflect T3 modules and compare their observable ABI with a v1 manifest.

Call reflect_program with compile_unit or link_program artifacts and the same
HostTools. Logical bindings come from Cross. Only the manifest supplies GL
remaps, required/optional policy and initial block bytes.
"""

from __future__ import annotations

import json
from pathlib import Path
import re
import struct
import subprocess
import tempfile

if __package__:
    from . import compile_shaders as shaders
else:
    import compile_shaders as shaders


SCHEMA = json.loads(Path(__file__).with_name("shader_layout.schema.json").read_text(encoding="utf-8"))
KINDS = {"textures": "sampled_image", "separate_images": "texture", "separate_samplers": "sampler",
         "images": "storage_image", "ubos": "uniform_block", "ssbos": "storage_block"}
# The encoder has 16 texture units. Use the GL 4.5 portable binding limits for other classes.
SLOTS = {"sampled_image": 16, "texture": 16, "sampler": 16, "storage_image": 8,
         "uniform_block": 36, "storage_block": 8}


def _interpolation(payload: bytes) -> dict[tuple[str, int], str]:
    """Cross JSON omits Flat and NoPerspective. Read them by storage class and location."""
    words = memoryview(payload)
    directions, locations, qualifiers = {}, {}, {}
    offset = 20  # Five-word SPIR-V header. spirv-val has already checked the stream.
    while offset < len(words):
        op, length = struct.unpack_from("<HH", words, offset)
        if not length or offset + 4 * length > len(words):
            raise shaders.ShaderError("invalid SPIR-V instruction length")
        if op == 59:  # OpVariable
            variable, storage = struct.unpack_from("<II", words, offset + 8)
            if storage in (1, 3):
                directions[variable] = "in" if storage == 1 else "out"
        elif op == 71:  # OpDecorate
            variable, decoration = struct.unpack_from("<II", words, offset + 4)
            if decoration == 30:
                locations[variable] = struct.unpack_from("<I", words, offset + 12)[0]
            elif decoration in (13, 14):
                qualifiers[variable] = "flat" if decoration == 14 else "noperspective"
        offset += length * 4
    return {(direction, locations[key]): qualifiers.get(key, "smooth")
            for key, direction in directions.items() if key in locations}


def _count(row: dict, *, runtime: bool = False) -> int:
    if "array" not in row:
        return 1
    extent = row["array"]
    if (not isinstance(extent, list) or len(extent) != 1 or type(extent[0]) is not int
            or extent[0] < (0 if runtime else 1) or row.get("array_size_is_literal", [True]) != [True]):
        raise shaders.ShaderError(f"{row['name']} unsupported array extent {extent}")
    return extent[0]


def _member(row: dict, storage: bool) -> dict:
    matrix = row.get("matrix_stride", 0)
    return {"name": row["name"], "type": row["type"], "offset": row["offset"],
            "count": _count(row, runtime=storage), "array_stride": row.get("array_stride", 0),
            "matrix_stride": matrix, "major": "row" if row.get("row_major") else "column" if matrix else "none"}


def _resource(row: dict, kind: str, stage: str, types: dict) -> dict:
    storage = kind in ("storage_block", "storage_image")
    if row.get("writeonly") and (not storage or row.get("readonly")):
        raise shaders.ShaderError(f"{row['name']} invalid access")
    access = "read" if not storage or row.get("readonly") else "write" if row.get("writeonly") else "read_write"
    result = {"name": row["name"], "kind": kind, "set": row["set"], "binding": row["binding"],
              "stages": [stage], "access": access, "count": _count(row)}
    if kind in ("uniform_block", "storage_block"):
        members = types[row["type"]]["members"]
        result.update(block_size=row["block_size"], members=[_member(m, storage) for m in members])
    elif kind == "sampler" and row["type"] in ("sampler", "samplerShadow"):
        result.update(scalar="none", dimension="none", comparison=row["type"] == "samplerShadow")
    else:
        prefix = {"sampled_image": "sampler", "storage_image": "image", "texture": "texture"}.get(kind)
        match = re.fullmatch(rf"([iu]?){prefix}(.+?)(Shadow)?", row["type"])
        if not match:
            raise shaders.ShaderError(f"{row['name']} invalid {kind} type {row['type']}")
        result.update(scalar={"i": "int", "u": "uint", "": "float"}[match[1]],
                      dimension=match[2], comparison=bool(match[3]))
    return result


def normalize_stage(doc: dict, stage: str, *, program: str, variant: str = "", payload: bytes | None = None) -> dict:
    """Convert the single main entry's Cross JSON into the reflected subset of v1."""
    try:
        extra = set(doc) - {"entryPoints", "types", "inputs", "outputs", *KINDS}
        if extra:
            raise shaders.ShaderError(f"unsupported reflection sections {sorted(extra)}")
        entry, = doc["entryPoints"]
        if entry["name"] != "main" or entry["mode"] != stage:
            raise shaders.ShaderError("wrong entry or stage")
        qualifiers = _interpolation(payload) if payload is not None else None
        io = []
        for section, direction in (("inputs", "in"), ("outputs", "out")):
            for row in doc.get(section, []):
                location = row["location"]
                interpolation = (qualifiers[direction, location] if qualifiers is not None
                                 else row.get("interpolation", "smooth"))
                io.append({"name": row["name"], "stage": stage, "direction": direction, "location": location,
                           "type": row["type"], "count": _count(row), "interpolation": interpolation})
        resources = [_resource(row, kind, stage, doc.get("types", {}))
                     for section, kind in KINDS.items() for row in doc.get(section, [])]
        result = {"schema": SCHEMA["properties"]["schema"]["const"], "program": program, "variant": variant,
                  "stages": [stage], "io": io, "resources": resources}
        _check_shape(result, SCHEMA, stage, manifest=False)
        _check_bindings(result, manifest=False)
        return result
    except (AttributeError, KeyError, TypeError, ValueError, struct.error) as error:
        raise shaders.ShaderError(f"{program} {stage} reflection: {error}") from error


def _reflect(program, unit, module, tools):
    linked = bool(module.key.linked_inputs)
    if module.key != shaders.artifact_key(unit, program, tools, shaders.VULKAN, linked=linked):
        raise shaders.ShaderError(f"{program.name} {unit.stage} artifact mismatch")
    shaders.validate_module(unit, module.payload, tools)
    # T3 already verifies all three executables together in host/bin.
    compiler = Path(tools.compiler)
    cross = compiler.with_name("spirv-cross" + compiler.suffix)
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / (unit.stage + ".spv")
        path.write_bytes(module.payload)
        result = subprocess.run([str(cross), str(path), "--reflect"], stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, encoding="utf-8", timeout=30, check=False)
    if result.returncode:
        raise shaders.ShaderError(f"{program.name} {unit.stage} spirv-cross: {result.stderr.strip()}")
    try:
        doc = json.loads(result.stdout)
    except ValueError as error:
        raise shaders.ShaderError(f"{program.name} {unit.stage} invalid Cross JSON: {error}") from error
    return normalize_stage(doc, unit.stage, program=program.name, variant=program.variant, payload=module.payload)


def reflect_program(program: shaders.Program, modules: tuple[shaders.Module, ...], tools: shaders.HostTools) -> dict:
    """Require every stage, and merge shared bindings only when their declarations agree."""
    if not modules or len(modules) != len(program.units):
        raise shaders.ShaderError(f"{program.name} incomplete stage artifacts")
    stages = [_reflect(program, unit, module, tools) for unit, module in zip(program.units, modules)]
    resources = {}
    for stage in stages:
        for item in stage["resources"]:
            previous = resources.setdefault(item["name"], item)
            if previous is not item:
                _compare(item, previous, item["stages"][0], skip={"stages"})
                previous["stages"].extend(item["stages"])
    layout = {**stages[0], "stages": [unit.stage for unit in program.units],
              "resources": list(resources.values()), "io": [item for stage in stages for item in stage["io"]]}
    _check_shape(layout, SCHEMA, program.name, manifest=False)
    _check_bindings(layout, manifest=False)
    check_interfaces(layout)
    return layout


# The manifest owns these fields. Neither the linker nor Cross reports them.
_POLICY = {"required", "reason", "gl_slot", "default_bytes"}


def _check_shape(value, rule, path, *, manifest):
    """Use the schema's field table for both the manifest and its observable projection."""
    if "$ref" in rule:
        rule = SCHEMA["$defs"][rule["$ref"].split("/")[-1]]
    kind = rule.get("type")
    if ("const" in rule and value != rule["const"]) or ("enum" in rule and value not in rule["enum"]):
        raise shaders.ShaderError(f"{path} unexpected {value!r}")
    if not kind:
        return
    if type(value) is not {"boolean": bool, "string": str, "integer": int, "object": dict, "array": list}[kind]:
        raise shaders.ShaderError(f"{path} expected {kind}")
    if kind == "integer" and not rule["minimum"] <= value <= rule["maximum"]:
        raise shaders.ShaderError(f"{path} out of range")
    if kind == "string" and "pattern" in rule and not re.search(rule["pattern"], value):
        raise shaders.ShaderError(f"{path} invalid {value!r}")
    if kind == "array":
        for item in value:
            _check_shape(item, rule["items"], path, manifest=manifest)
        if len(value) < rule.get("minItems", 0) or (rule.get("uniqueItems") and len(set(value)) != len(value)):
            raise shaders.ShaderError(f"{path} empty or duplicate entries")
    if kind == "object":
        if "name" in value:
            stages = value.get("stage", value.get("stages", ""))
            path += f" {stages} {value['name']}"
        fields = set(rule["required"])
        if "then" in rule:
            block = value.get("kind") in ("uniform_block", "storage_block")
            fields.update(rule["then" if block else "else"]["required"])
        if not manifest:
            fields -= _POLICY
        if fields != value.keys():
            raise shaders.ShaderError(f"{path} missing or extra fields {sorted(fields ^ value.keys())}")
        for name, child in value.items():
            _check_shape(child, rule["properties"][name], f"{path}.{name}", manifest=manifest)
        if "required" in value and (value["reason"] if value["required"] else not value["reason"].strip()):
            raise shaders.ShaderError(f"{path} optional omission needs a reason, required declarations use none")


def _index(rows, path, key=lambda item: item["name"]):
    indexed = {}
    for item in rows:
        name = key(item)
        if name in indexed:
            raise shaders.ShaderError(f"{path} duplicate {name}")
        indexed[name] = item
    return indexed


def _reserve(ranges, space, start, count, path):
    end = start + count
    for low, high in ranges.setdefault(space, []):
        if low < end and start < high:
            raise shaders.ShaderError(f"{path} overlap at {start}")
    ranges[space].append((start, end))


def _shape(spelling):
    """Return component width, column count and scalar bytes after the schema checked the spelling."""
    size = 8 if spelling.startswith("d") or spelling in ("int64_t", "uint64_t") else 4
    if "mat" in spelling:
        return int(spelling[-1]), int(spelling.split("mat")[1][0]), size
    return int(spelling[-1]) if "vec" in spelling else 1, 1, size


def _check_members(block, path):
    _index(block["members"], path)
    used = {}
    for member in block["members"]:
        field = f"{path}.{member['name']}"
        width, columns, scalar = _shape(member["type"])
        stride, matrix = member["array_stride"], member["matrix_stride"]
        if columns > 1:
            if member["major"] == "row":
                width, columns = columns, width
            if member["major"] == "none" or matrix < width * scalar:
                raise shaders.ShaderError(f"{field} invalid matrix_stride or major order")
        elif matrix or member["major"] != "none":
            raise shaders.ShaderError(f"{field} unexpected matrix_stride or major order")
        size = (columns - 1) * matrix + width * scalar
        if (member["count"] != 1 or stride) and stride < size:
            raise shaders.ShaderError(f"{field} inconsistent array_stride/matrix_stride")
        if member["count"] == 0:
            if (block["kind"] != "storage_block" or member is not block["members"][-1]
                    or member["offset"] != block["block_size"]):
                raise shaders.ShaderError(f"{field} invalid runtime extent")
            continue
        size += (member["count"] - 1) * stride
        if member["offset"] + size > block["block_size"]:
            raise shaders.ShaderError(f"{field} offset exceeds block_size")
        _reserve(used, "offset", member["offset"], size, field + " offset")


def _check_bindings(layout, *, manifest):
    ranges = {}
    _index(layout["resources"], ",".join(layout["stages"]))
    for item in layout["resources"]:
        path = f"{','.join(item['stages'])} {item['name']}"
        kind = item["kind"]
        if not set(item["stages"]) <= set(layout["stages"]):
            raise shaders.ShaderError(f"{path} stage visibility")
        # One descriptor binding can hold an array. GL allocates a unit per element.
        _reserve(ranges, item["set"], item["binding"], 1, path + " binding")
        if manifest:
            if item["gl_slot"] + item["count"] > SLOTS[kind]:
                raise shaders.ShaderError(f"{path} gl_slot exceeds {kind} limit")
            _reserve(ranges, kind, item["gl_slot"], item["count"], path + " gl_slot")
        if "members" in item:
            _check_members(item, path)
            if manifest and len(item["default_bytes"]) != item["block_size"]:
                raise shaders.ShaderError(f"{path} default_bytes must include padding")


def _io_key(item):
    return item["stage"], item["direction"], item["name"]


def check_interfaces(layout: dict) -> None:
    """GL exposes endpoints only. Check producer/consumer locations on the stage modules."""
    io = layout["io"]
    _index(io, "io", _io_key)
    ranges, outputs = {}, {}
    for item in io:
        stage, direction, name = _io_key(item)
        location = item["location"]
        if stage not in layout["stages"] or stage == "comp":
            raise shaders.ShaderError(f"{stage} {name} invalid stage IO")
        width, columns, scalar = _shape(item["type"])
        count = 1 if (stage, direction) == ("geom", "in") else item["count"]
        _reserve(ranges, (stage, direction), location, count * columns * (2 if width * scalar > 16 else 1),
                 f"{stage} {name} location")
        if direction == "out":
            outputs[stage, location] = item
    for item in io:
        stage = item["stage"]
        if item["direction"] == "in" and stage != "vert":
            previous = "geom" if stage == "frag" and "geom" in layout["stages"] else "vert"
            source = outputs.get((previous, item["location"]))
            if not source:
                raise shaders.ShaderError(f"{stage} {item['name']} location has no {previous} output")
            for field in ("type", "interpolation", "count"):
                if field == "count" and stage == "geom":
                    continue  # The outer extent is the primitive's vertex count.
                if item[field] != source[field]:
                    raise shaders.ShaderError(f"{stage} {item['name']} {field} differs from {previous}")


def _compare(actual, expected, path, *, skip=()):
    path += " " + expected["name"]
    for key, value in expected.items():
        if key in _POLICY or key in skip:
            continue
        if key == "members":
            _compare_rows(actual.get(key, []), value, path)
        elif key == "stages":
            if set(actual[key]) != set(value):
                raise shaders.ShaderError(f"{path} stage visibility mismatch")
        elif actual.get(key) != value:
            raise shaders.ShaderError(f"{path} {key} expected {value!r}, reflected {actual.get(key)!r}")


def _compare_rows(actual, expected, path, key=lambda item: item["name"]):
    remaining = _index(actual, path, key)
    for item in expected:
        found = remaining.pop(key(item), None)
        stage = item.get("stage") or ",".join(item.get("stages", [])) or path
        if found is not None:
            _compare(found, item, stage)
        elif item.get("required", True):
            raise shaders.ShaderError(f"{stage} missing required {item['name']}")
    if remaining:
        item = next(iter(remaining.values()))
        raise shaders.ShaderError(f"{path} extra {item['name']}")


def validate_layout(reflected: dict, expected: dict) -> None:
    """Validate a complete program, permitting only explicit, reasoned omissions."""
    for layout, manifest in ((expected, True), (reflected, False)):
        _check_shape(layout, SCHEMA, "layout", manifest=manifest)
        _check_bindings(layout, manifest=manifest)
        check_interfaces(layout)
    for field in ("program", "variant", "stages"):
        if expected[field] != reflected[field]:
            raise shaders.ShaderError(f"{expected['stages']} {field} mismatch")
    path = ",".join(expected["stages"])
    _compare_rows(reflected["io"], expected["io"], path, _io_key)
    _compare_rows(reflected["resources"], expected["resources"], path)
