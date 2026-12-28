#!/usr/bin/env python3
"""Draw the small pictures of the items for the chest and pack screen from their models.

Every item of data/common/items/items.json with a `render` model gets data/ui/items/<id>.tga.
An item without one is listed as a placeholder: the screen then draws the shape that its
`fallback` names. The drawing needs no graphics card and gives the same bytes on every run.

  render_item_pictures.py --kits DIR   draw; DIR/<kit key>/ holds manifest.json and its models
  render_item_pictures.py --check      only see that every picture is there and list the rest
"""

from __future__ import annotations

import argparse
import base64
import json
import math
from pathlib import Path
import struct
import sys

ROOT = Path(__file__).resolve().parents[2]
SIZE = 96
SAMPLES = 3  # in each direction of a pixel
FILL = 0.92  # how much of the picture the model's longer side takes
YAW, PITCH = math.radians(35), math.radians(25)
LIGHT = (0.45, 0.75, 0.48)
MAX_TRIANGLES = 200_000
COMPONENTS = {5120: "b", 5121: "B", 5122: "h", 5123: "H", 5125: "I", 5126: "f"}
WIDTHS = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4}
SCALES = {5120: 127, 5121: 255, 5122: 32767, 5123: 65535}


def read_model(path):
    """The document and its buffers, of a .glb or a .gltf."""
    data = path.read_bytes()
    binary = None
    if data[:4] == b"glTF":
        chunks, at = {}, 12
        while at + 8 <= len(data):
            length, kind = struct.unpack_from("<II", data, at)
            chunks.setdefault(kind, data[at + 8:at + 8 + length])
            at += 8 + length
        document, binary = json.loads(chunks[0x4E4F534A]), chunks.get(0x004E4942)
    else:
        document = json.loads(data)
    buffers = []
    for buffer in document.get("buffers", []):
        uri = buffer.get("uri")
        if uri is None:
            buffers.append(binary)
        elif uri.startswith("data:"):
            buffers.append(base64.b64decode(uri.split(",", 1)[1]))
        else:
            source = (path.parent / uri).resolve()
            if not source.is_relative_to(path.parent.resolve()):
                raise ValueError(f"{path}: the buffer {uri} lies outside the model's directory")
            buffers.append(source.read_bytes())
    required = set(document.get("extensionsRequired", []))
    unread = required - {"KHR_materials_unlit", "KHR_mesh_quantization", "KHR_texture_basisu",
                         "KHR_texture_transform"}
    if unread:
        raise ValueError(f"{path}: cannot read {', '.join(sorted(unread))}")
    return document, buffers


def read_accessor(document, buffers, index):
    accessor = document["accessors"][index]
    if "sparse" in accessor or "bufferView" not in accessor:
        raise ValueError("sparse and empty accessors are not supported")
    view = document["bufferViews"][accessor["bufferView"]]
    kind, width = accessor["componentType"], WIDTHS[accessor["type"]]
    row = struct.Struct("<" + COMPONENTS[kind] * width)
    stride = view.get("byteStride", row.size)
    start = view.get("byteOffset", 0) + accessor.get("byteOffset", 0)
    rows = [row.unpack_from(buffers[view["buffer"]], start + i * stride)
            for i in range(accessor["count"])]
    if accessor.get("normalized"):
        rows = [tuple(max(v / SCALES[kind], -1.0) for v in r) for r in rows]
    return rows


def multiply(a, b):  # 4x4, column by column as in glTF
    return [sum(a[k * 4 + r] * b[c * 4 + k] for k in range(4)) for c in range(4) for r in range(4)]


def local_matrix(node):
    if "matrix" in node:
        return node["matrix"]
    x, y, z, w = node.get("rotation", (0, 0, 0, 1))
    sx, sy, sz = node.get("scale", (1, 1, 1))
    tx, ty, tz = node.get("translation", (0, 0, 0))
    return [(1 - 2 * (y * y + z * z)) * sx, 2 * (x * y + z * w) * sx, 2 * (x * z - y * w) * sx, 0,
            2 * (x * y - z * w) * sy, (1 - 2 * (x * x + z * z)) * sy, 2 * (y * z + x * w) * sy, 0,
            2 * (x * z + y * w) * sz, 2 * (y * z - x * w) * sz, (1 - 2 * (x * x + y * y)) * sz, 0,
            tx, ty, tz, 1]


def triangles(document, buffers):
    """Every triangle of the scene: three points in the picture's axes and a linear colour."""
    cy, sy, cp, sp = math.cos(YAW), math.sin(YAW), math.cos(PITCH), math.sin(PITCH)

    def place(matrix, p):
        x, y, z = (matrix[r] * p[0] + matrix[4 + r] * p[1] + matrix[8 + r] * p[2] + matrix[12 + r]
                   for r in range(3))
        x, z = x * cy + z * sy, z * cy - x * sy
        return x, y * cp - z * sp, z * cp + y * sp

    found, textured = [], False
    nodes = document.get("nodes", [])
    scenes = document.get("scenes") or [{"nodes": range(len(nodes))}]
    identity = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]
    waiting = [(i, identity, 0) for i in scenes[document.get("scene", 0)].get("nodes", [])]
    while waiting:
        index, parent, depth = waiting.pop()
        if depth > len(nodes):
            raise ValueError("the nodes form a circle")
        node = nodes[index]
        matrix = multiply(parent, local_matrix(node))
        waiting += [(child, matrix, depth + 1) for child in node.get("children", [])]
        if "mesh" not in node:
            continue
        for part in document["meshes"][node["mesh"]]["primitives"]:
            if part.get("mode", 4) != 4:
                continue
            surface = {}
            if "material" in part:
                surface = document["materials"][part["material"]].get("pbrMetallicRoughness", {})
            textured = textured or "baseColorTexture" in surface
            base = surface.get("baseColorFactor", (0.8, 0.8, 0.8, 1))[:3]
            attributes = part["attributes"]
            points = [place(matrix, p)
                      for p in read_accessor(document, buffers, attributes["POSITION"])]
            tints = (read_accessor(document, buffers, attributes["COLOR_0"])
                     if "COLOR_0" in attributes else None)
            order = ([r[0] for r in read_accessor(document, buffers, part["indices"])]
                     if "indices" in part else range(len(points)))
            order = list(order)
            for i in range(0, len(order) - 2, 3):
                corner = order[i:i + 3]
                colour = base
                if tints:
                    colour = [base[c] * sum(tints[k][c] for k in corner) / 3 for c in range(3)]
                found.append(([points[k] for k in corner], colour))
            if len(found) > MAX_TRIANGLES:
                raise ValueError(f"more than {MAX_TRIANGLES} triangles; name a coarser model")
    return found, textured


def shade(points, colour):
    (ax, ay, az), (bx, by, bz), (cx, cy, cz) = points
    ux, uy, uz, vx, vy, vz = bx - ax, by - ay, bz - az, cx - ax, cy - ay, cz - az
    nx, ny, nz = uy * vz - uz * vy, uz * vx - ux * vz, ux * vy - uy * vx
    length = math.sqrt(nx * nx + ny * ny + nz * nz)
    if length == 0:
        return None
    if nz < 0:  # seen from behind
        length = -length
    lit = max(0.0, (nx * LIGHT[0] + ny * LIGHT[1] + nz * LIGHT[2]) / length)
    return [min(1.0, c * (0.35 + 0.85 * lit)) for c in colour]


def draw(found):
    """RGBA bytes of the picture, from the top left."""
    corners = [p for points, _ in found for p in points]
    if not corners:
        raise ValueError("the model has no triangles")
    low = [min(p[a] for p in corners) for a in range(2)]
    high = [max(p[a] for p in corners) for a in range(2)]
    side = SIZE * SAMPLES
    scale = side * FILL / (max(high[0] - low[0], high[1] - low[1]) or 1.0)
    middle = [(low[a] + high[a]) / 2 for a in range(2)]
    depth = [-math.inf] * (side * side)
    image = [None] * (side * side)
    for points, colour in found:
        lit = shade(points, colour)
        if lit is None:
            continue
        flat = [(side / 2 + (p[0] - middle[0]) * scale, side / 2 - (p[1] - middle[1]) * scale,
                 p[2]) for p in points]
        (ax, ay, az), (bx, by, bz), (cx, cy, cz) = flat
        area = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay)
        if area == 0:
            continue
        first, last = max(0, math.floor(min(ax, bx, cx))), min(side - 1, math.ceil(max(ax, bx, cx)))
        for y in range(max(0, math.floor(min(ay, by, cy))), min(side - 1, math.ceil(max(ay, by, cy))) + 1):
            for x in range(first, last + 1):
                px, py = x + 0.5, y + 0.5
                b = ((px - ax) * (cy - ay) - (cx - ax) * (py - ay)) / area
                c = ((bx - ax) * (py - ay) - (px - ax) * (by - ay)) / area
                if b < 0 or c < 0 or b + c > 1:
                    continue
                z = az + b * (bz - az) + c * (cz - az)
                at = y * side + x
                if z > depth[at]:
                    depth[at], image[at] = z, lit
    pixels = bytearray()
    for y in range(SIZE):
        for x in range(SIZE):
            seen = [s for dy in range(SAMPLES) for s in
                    image[(y * SAMPLES + dy) * side + x * SAMPLES:][:SAMPLES] if s]
            for c in range(3):
                value = sum(s[c] for s in seen) / len(seen) if seen else 0.0
                pixels.append(round(255 * value ** (1 / 2.2)))
            pixels.append(round(255 * len(seen) / SAMPLES ** 2))
    return bytes(pixels)


def tga(pixels):
    """Uncompressed, 32 bits, from the top left."""
    header = struct.pack("<BBBHHBHHHHBB", 0, 0, 2, 0, 0, 0, 0, 0, SIZE, SIZE, 32, 0x28)
    swapped = bytearray(pixels)
    swapped[0::4], swapped[2::4] = pixels[2::4], pixels[0::4]
    return header + bytes(swapped)


def model_path(kits, model_id):
    """The nearest model of "<kit key>:<part id>"."""
    key, part = model_id.split(":", 1)
    manifest = json.loads((kits / key / "manifest.json").read_text(encoding="utf-8"))
    levels = next(p["lods"] for p in manifest["parts"] if p["id"] == part)
    return kits / key / min(levels, key=lambda lod: lod["level"])["glb"]


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--kits", type=Path)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args(argv)
    catalogue = json.loads(
        (args.root / "data/common/items/items.json").read_text(encoding="utf-8"))
    modelled = {i["id"]: i["render"]["model_id"] for i in catalogue["items"] if "render" in i}
    pictures = args.root / "data/ui/items"
    if modelled and not args.check:
        if not args.kits:
            parser.error("--kits is needed: " + ", ".join(sorted(modelled)))
        pictures.mkdir(exist_ok=True)
        for item, model_id in sorted(modelled.items()):
            found, textured = triangles(*read_model(model_path(args.kits, model_id)))
            (pictures / f"{item}.tga").write_bytes(tga(draw(found)))
            print(f"drawn: {item} from {model_id}")
            if textured:
                print(f"  look at {item}: its texture is not read, only the material's colour")
    for item in sorted(i["id"] for i in catalogue["items"] if "render" not in i):
        print(f"placeholder: {item}")
    there = {p.stem for p in pictures.glob("*.tga")} if pictures.is_dir() else set()
    for item in sorted(modelled.keys() - there):
        print(f"missing: data/ui/items/{item}.tga", file=sys.stderr)
    for item in sorted(there - modelled.keys()):
        print(f"no longer used: data/ui/items/{item}.tga", file=sys.stderr)
    return int(there != modelled.keys())


if __name__ == "__main__":
    sys.exit(main())
