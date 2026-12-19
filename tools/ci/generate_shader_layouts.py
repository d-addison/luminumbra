#!/usr/bin/env python3
"""Emit C++20 mirrors or GLSL block declarations for one v1 shader manifest."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import re
import sys

if not __package__:
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import reflect_shader as reflection
else:
    from . import reflect_shader as reflection

ShaderError = reflection.shaders.ShaderError


def _round_up(value, alignment):
    return (value + alignment - 1) // alignment * alignment


def _scalar(spelling):
    if spelling.startswith("d"):
        return "double"
    if spelling in ("int64_t", "uint64_t"):
        return "std::" + spelling
    if spelling.startswith(("b", "u")):
        return "std::uint32_t"
    if spelling.startswith("i"):
        return "std::int32_t"
    return "float"


def _array(element, count, size, stride):
    if stride > size:
        element = f"ShaderPadded<{element}, {stride - size}>"
    return f"std::array<{element}, {count}>"


def _field(member, uniform):
    """Compute natural std140/std430 layout independently of the supplied offsets."""
    width, vectors, scalar = reflection._shape(member["type"])
    if member["major"] == "row":
        width, vectors = vectors, width
    alignment = (4 if width == 3 else width) * scalar
    size = width * scalar
    cpp = _scalar(member["type"])
    if width > 1:
        cpp = f"std::array<{cpp}, {width}>"
    for key, count in (("matrix_stride", vectors), ("array_stride", member["count"])):
        if count == 1 and not member[key]:
            continue
        if uniform:
            alignment = max(16, alignment)
        stride = _round_up(size, alignment)
        if member[key] != stride:
            raise ShaderError(f"{member['name']} {key} must be {stride}")
        cpp = _array(cpp, count, size, stride)
        size = count * stride
    return cpp, size, alignment


def _block(block, index):
    name = block["name"]
    uniform = block["kind"] == "uniform_block"
    alignment = 16 if uniform else 1
    fields, checks = [], []
    cursor = 0

    def pad(end):
        if end > cursor:
            fields.append(f"    std::array<std::byte, {end - cursor}> padding_{cursor}{{}};")

    for member in block["members"]:
        field = member["name"]
        if not member["count"]:
            raise ShaderError(f"{name}.{field} runtime array needs an explicit extent for upload")
        cpp, size, align = _field(member, uniform)
        alignment = max(alignment, align)
        offset = _round_up(cursor, align)
        if member["offset"] != offset:
            raise ShaderError(f"{name}.{field} offset must be {offset}")
        pad(offset)
        fields.append(f"    {cpp} {field}{{}};")
        checks.append(f"static_assert(offsetof({name}, {field}) == {offset});")
        checks.append(f"static_assert(sizeof({name}::{field}) == {size});")
        element = f"{name}::{field}"
        for key in ("array_stride", "matrix_stride"):
            if member[key]:
                element += "[0]"
                checks.append(f"static_assert(sizeof({element}) == {member[key]});")
        cursor = offset + size
    size = _round_up(cursor, alignment)
    if block["block_size"] != size:
        raise ShaderError(f"{name} block_size must be {size}")
    pad(size)
    return [f"struct alignas({alignment}) {name} {{",
            f"    static constexpr std::size_t resource_index = {index};",
            "    static const ExpectedLayout& layout() { return expected_layout(); }",
            *fields, "};", f"static_assert(sizeof({name}) == {size});", *checks, ""]


def _initializer(value):
    """Designated fields follow the declaration order in ShaderReflection.h."""
    if isinstance(value, list):
        return "{" + ", ".join(map(_initializer, value)) + "}"
    if not isinstance(value, dict):
        return json.dumps(value)
    if "kind" in value:
        keys = ("name kind stages set binding gl_slot count access scalar dimension comparison "
                "block_size members default_bytes required reason")
    elif "offset" in value:
        keys = "name type offset count array_stride matrix_stride major required reason"
    elif "direction" in value:
        keys = "name stage direction location type count interpolation required reason"
    else:
        keys = "program variant stages io resources"
    return "{" + ", ".join(f".{key} = {_initializer(value[key])}" for key in keys.split() if key in value) + "}"


def _glsl(block):
    uniform = block["kind"] == "uniform_block"
    standard = "std140" if uniform else "std430"
    access = {"read": "readonly ", "write": "writeonly ", "read_write": ""}[block["access"]]
    keyword = "uniform" if uniform else access + "buffer"
    lines = ["#ifdef VULKAN",
             f"layout({standard}, set = {block['set']}, binding = {block['binding']})",
             "#else", f"layout({standard}, binding = {block['gl_slot']})", "#endif",
             f"{keyword} {block['name']} {{"]
    for member in block["members"]:
        major = "layout(row_major) " if member["major"] == "row" else ""
        extent = f"[{member['count']}]" if member["array_stride"] else ""
        lines.append(f"    {major}{member['type']} {member['name']}{extent};")
    return [*lines, "};", ""]


def generate(layout: dict, *, glsl_stage: str | None = None) -> str:
    reflection._check_shape(layout, reflection.SCHEMA, "layout", manifest=True)
    reflection._check_bindings(layout, manifest=True)
    reflection.check_interfaces(layout)
    if glsl_stage is not None and glsl_stage not in layout["stages"]:
        raise ShaderError(f"undeclared stage {glsl_stage}")
    namespace = "program_" + layout["program"]
    if layout["variant"]:
        namespace += "::variant_" + layout["variant"].encode().hex()
    blocks = []
    for index, block in enumerate(layout["resources"]):
        if "members" not in block:
            continue
        if block["count"] != 1:
            raise ShaderError(f"{block['name']} descriptor arrays require per-element bindings")
        if block["kind"] == "uniform_block" and block["access"] != "read":
            raise ShaderError(f"{block['name']} uniform blocks must be read-only")
        for item in (block, *block["members"]):
            if not re.fullmatch(r"[A-Za-z][A-Za-z0-9_]*", item["name"]):
                raise ShaderError(f"invalid host identifier {item['name']!r}")
        host = _block(block, index)
        if glsl_stage is None:
            blocks.extend(host)
        elif glsl_stage in block["stages"]:
            blocks.extend(_glsl(block))
    if glsl_stage is not None:
        return "\n".join(blocks)
    if not re.fullmatch(r"[A-Za-z0-9_]+", layout["program"]):
        raise ShaderError("invalid program identifier")
    return "\n".join([
        "// Generated by tools/ci/generate_shader_layouts.py", "#pragma once", "",
        '#include "rendering/rhi/ShaderBlock.h"', "",
        f"namespace Luminumbra::Rendering::Rhi::Layouts::{namespace} {{",
        "inline const ExpectedLayout& expected_layout() {",
        "    static const ExpectedLayout expected{",
        f"        .pass_name = {json.dumps(layout['program'])},",
        "        .samplers = {}, .uniform_blocks = {}, .storage_blocks = {},",
        "        .abi = ShaderLayoutV1" + _initializer(layout) + "};",
        "    return expected;", "}", "", *blocks, "}", ""])


def write_layout(layout: dict, output: Path, *, glsl_stage: str | None = None) -> None:
    source = generate(layout, glsl_stage=glsl_stage).encode()
    if not output.is_file() or output.read_bytes() != source:
        output.write_bytes(source)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--glsl-stage", choices=reflection.shaders.STAGES,
                        help="emit this stage's GLSL declarations instead of the host header")
    args = parser.parse_args()
    try:
        write_layout(json.loads(args.manifest.read_text(encoding="utf-8")), args.output,
                     glsl_stage=args.glsl_stage)
    except (ValueError, OSError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
