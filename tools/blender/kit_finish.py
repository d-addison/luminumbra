"""Kit finish checks. The native processor embeds this same JSON table."""

from __future__ import annotations

import json
import math
from pathlib import Path
import struct
import zlib

CLASS_KEY = "luminumbra_material_class"
# Close-up relief, also `grain` in a material library row. MaterialGrain.h holds the same names.
GRAIN_KEY = "luminumbra_grain"
GRAINS = ("none", "cloth", "wood", "leather", "stone")
BASIS = "KHR_texture_basisu"
DIRECT = "EXT_luminumbra_texture_bc"
_table = Path(__file__).with_name("kit_finish.json")
TABLE = json.loads(__loader__.get_data(str(_table))
                   if hasattr(globals().get("__loader__"), "archive") else _table.read_bytes())


def extensions(document):
    allowed = set(TABLE["legacy_extensions"]) | {TABLE["emission"]["extension"]}
    materials = document.get("materials")
    if isinstance(materials, list):
        for material in materials:
            extras = material.get("extras") if isinstance(material, dict) else None
            kind = extras.get(CLASS_KEY) if isinstance(extras, dict) else None
            if isinstance(kind, str):
                for layer in TABLE["classes"].get(kind, {}).get("layers", []):
                    allowed.add(TABLE["layers"][layer]["extension"])
    return allowed


def require(ok, message):
    if not ok:
        raise ValueError(message)


def unit(value):
    return type(value) in (float, int) and 0 <= value <= 1


def paeth(left, up, corner):
    p = left + up - corner
    a, b, c = abs(p - left), abs(p - up), abs(p - corner)
    return left if a <= b and a <= c else up if b <= c else corner


def png(data):
    """Decode embedded 8-bit RGB(A) PNG without an image library or unbounded inflate."""
    require(data[:8] == b"\x89PNG\r\n\x1a\n", "expected PNG signature")
    offset, compressed = 8, bytearray()
    while True:
        size, name = struct.unpack_from(">I4s", data, offset)
        end = offset + 8 + size
        require(end + 4 <= len(data), "truncated PNG")
        payload = data[offset + 8:end]
        require(zlib.crc32(data[offset + 4:end]) == struct.unpack_from(">I", data, end)[0], "PNG CRC")
        if offset == 8:
            require(name == b"IHDR", "missing PNG header")
            width, height, depth, kind, method, filters, interlace = struct.unpack(">IIBBBBB", payload)
            require(0 < width * height <= 16777216 and depth == 8 and kind in (2, 6)
                    and method == filters == interlace == 0,
                    "expected non-interlaced 8-bit RGB(A) PNG up to 16M pixels")
        elif name == b"IDAT":
            compressed.extend(payload)
        elif name == b"IEND":
            break
        else:
            require(name == b"PLTE" or name[0] & 32, "unknown critical PNG chunk")
        offset = end + 4

    channels = 3 if kind == 2 else 4
    stride = width * channels
    size = (stride + 1) * height
    decoder = zlib.decompressobj()
    raw = decoder.decompress(compressed, size + 1)
    require(decoder.eof and len(raw) == size, "invalid PNG data length")
    pixels = bytearray()
    prev = bytearray(stride)
    for start in range(0, size, stride + 1):
        mode = raw[start]
        require(mode <= 4, "invalid PNG filter")
        row = bytearray(raw[start + 1:start + stride + 1])
        if mode:
            for i in range(stride):
                left = row[i - channels] if i >= channels else 0
                up = prev[i]
                if mode == 1:
                    predictor = left
                elif mode == 2:
                    predictor = up
                elif mode == 3:
                    predictor = (left + up) // 2
                else:
                    predictor = paeth(left, up, prev[i - channels] if i >= channels else 0)
                row[i] = (row[i] + predictor) & 255
        pixels.extend(row)
        prev = row
    return width, height, channels, pixels


def lookup(doc, key, index):
    items = doc.get(key)
    require(isinstance(items, list) and type(index) is int and 0 <= index < len(items)
            and isinstance(items[index], dict), f"invalid {key} reference")
    return items[index]


def embedded(validator, source, mime):
    doc = validator.document
    image = lookup(doc, "images", source)
    require("uri" not in image and image.get("mimeType") == mime, f"expected embedded {mime}")
    view = lookup(doc, "bufferViews", image.get("bufferView"))
    start, length = view.get("byteOffset", 0), view.get("byteLength")
    require(view.get("buffer") == 0 and type(start) is int and type(length) is int
            and start >= 0 and length > 0 and start + length <= len(validator.binary),
            "invalid image buffer view")
    return validator.binary[start:start + length]


def wrap(i, size, mode):
    if mode == 33071:
        return min(size - 1, max(0, i))
    i %= 2 * size if mode == 33648 else size
    return i if i < size else 2 * size - 1 - i


class Texture:
    def __init__(self, validator, info):
        doc = validator.document
        require(isinstance(info, dict), "expected texture info")
        texture = lookup(doc, "textures", info.get("index"))
        coord = info.get("texCoord", 0)
        require(type(coord) is int and 0 <= coord <= 2147483647, "invalid texCoord")
        self.attribute = f"TEXCOORD_{coord}"
        sampler = lookup(doc, "samplers", texture["sampler"]) if "sampler" in texture else {}
        self.s, self.t = sampler.get("wrapS", 10497), sampler.get("wrapT", 10497)
        require(all(v in (33071, 33648, 10497) for v in (self.s, self.t)), "invalid wrap mode")
        decoded = validator.ktx_images.get(info["index"])
        if decoded is None:
            decoded = png(embedded(validator, texture.get("source"), "image/png"))
        self.width, self.height, self.channels, self.pixels = decoded
        self.used = bytearray(self.width * self.height)
        self.grid = (self.attribute, self.width, self.height, self.s, self.t)

    def uv(self, validator, primitive):
        attrs = primitive["attributes"]
        index = attrs.get(self.attribute)
        accessor = lookup(validator.document, "accessors", index)
        positions = lookup(validator.document, "accessors", attrs["POSITION"])
        require(accessor.get("type") == "VEC2" and accessor.get("componentType") == 5126
                and accessor["count"] == positions["count"], f"invalid {self.attribute} accessor")
        return validator.read_accessor(index)

    def cells(self, polygon, axis, budget):
        # Keep both UV pairs while clipping so a metallic patch is compared only
        # with the colour cells it overlaps, even when their grids differ.
        for y in span(polygon, axis + 1):
            row = slab(polygon, axis + 1, y)
            start = wrap(y, self.height, self.t) * self.width
            columns = span(row, axis)
            budget[0] -= len(columns)
            require(budget[0] >= 0, "excessive UV coverage")
            for x in columns:
                yield start + wrap(x, self.width, self.s), row, x


def span(polygon, axis):
    values = [p[axis] for p in polygon]
    first = math.floor(min(values))
    return range(first, max(first + 1, math.ceil(max(values))))


def slab(polygon, axis, cell):
    for bound, lower in ((cell, True), (cell + 1, False)):
        clipped = []
        prev = polygon[-1]
        for p in polygon:
            inside = p[axis] >= bound if lower else p[axis] <= bound
            if inside != (prev[axis] >= bound if lower else prev[axis] <= bound):
                t = (bound - prev[axis]) / (p[axis] - prev[axis])
                clipped.append(tuple(a + t * (b - a) for a, b in zip(prev, p)))
            if inside:
                clipped.append(p)
            prev = p
        polygon = clipped
    return polygon


def triangles(validator, primitive, packed, colour):
    indices = validator.read_accessor(primitive["indices"])
    mr = packed.uv(validator, primitive) if packed else None
    rgb = colour.uv(validator, primitive) if colour else None
    points = []
    for (i,) in indices:
        u, v = mr[i] if mr else (0, 0)
        s, t = rgb[i] if rgb else (0, 0)
        point = (u * packed.width if packed else 0, v * packed.height if packed else 0,
                 s * colour.width if colour else 0, t * colour.height if colour else 0)
        require(all(abs(x) <= 1e9 for x in point), "invalid UV")
        points.append(point)
        if len(points) == 3:
            yield points
            points = []


def rank(counts, n):
    for i, count in enumerate(counts):
        n -= count
        if n <= 0:
            return i / 255
    raise ValueError("empty texture coverage")


def linear(channel):
    v = channel / 255
    return v / 12.92 if v <= .04045 else ((v + .055) / 1.055) ** 2.4


LINEAR = tuple(map(linear, range(256)))


def measure(validator, index, packed, colour, metallic, threshold):
    count, greens, blues = 0, [0] * 256, [0] * 256
    budget = [67108864]
    constant = (not packed or threshold < 0) and metallic > threshold

    def mark(polygon):
        for i, _, _ in colour.cells(polygon, 2, budget):
            colour.used[i] = 1

    for _, _, primitive in validator.mesh_primitives:
        if primitive.get("material") != index:
            continue
        for triangle in triangles(validator, primitive, packed, colour):
            if packed:
                for i, row, x in packed.cells(triangle, 0, budget):
                    offset = i * packed.channels
                    blue = packed.pixels[offset + 2]
                    if not packed.used[i]:
                        packed.used[i] = 1
                        greens[packed.pixels[offset + 1]] += 1
                        blues[blue] += 1
                        count += 1
                    if threshold >= 0 and metallic * (blue / 255) > threshold:
                        if not colour:
                            constant = True
                        elif packed.grid == colour.grid:
                            colour.used[i] = 1
                        else:
                            mark(slab(row, 0, x))
            if colour and (threshold < 0 or (not packed and metallic > threshold)):
                mark(triangle)
    if packed:
        require(count, "no used metallic-roughness texels")
        median = (rank(greens, (count + 1) // 2) + rank(greens, count // 2 + 1)) / 2
        return (median, rank(greens, (5 * count + 99) // 100), rank(blues, 1),
                rank(blues, (99 * count + 99) // 100), constant)
    return 1, 1, 1, 0, constant


def check_layers(kind, limits, extensions, refuse, record):
    layers = [TABLE["layers"][name] for name in limits["layers"]]
    for key in sorted(extensions.keys() - {layer["extension"] for layer in layers}):
        refuse(key.removeprefix("KHR_materials_"), f"{kind} forbids {key}")
    for layer in layers:
        key = layer["extension"]
        rule = key.removeprefix("KHR_materials_")
        values = extensions.get(key, layer.get("preset"))
        if not isinstance(values, dict):
            refuse(rule, f"{kind} requires {key}")
            continue
        if values.keys() - layer["fields"].keys():
            refuse(rule, f"{kind} supports only {', '.join(layer['fields'])}")
        for name, (low, high, default) in layer["fields"].items():
            value = values.get(name, default)
            record[name] = value
            if isinstance(default, list):
                if not (isinstance(value, list) and len(value) == 3
                        and all(unit(v) and low <= v <= high for v in value)
                        and max(value) >= layer.get("peak_min", 0)):
                    refuse(rule, f"invalid {name} for {kind}")
            elif type(value) not in (float, int) or not low <= value <= high:
                refuse(rule, f"{kind} needs {name} in [{low}, {high}]")


def validate(validator, index, label, material, glass, emission):
    def refuse(rule, message):
        validator.add("material." + rule, f"{label}: {message}")

    extras = material.get("extras")
    default = "glass" if glass else TABLE["default"]
    kind = extras.get(CLASS_KEY, default) if isinstance(extras, dict) else default
    if not isinstance(kind, str) or kind not in TABLE["classes"] or (kind == "glass") != glass:
        return refuse("class", f"invalid {CLASS_KEY} {kind!r}, glass must also use a glass name")
    limits = TABLE["classes"][kind]
    record = {"class": kind, **emission}
    validator.finish_records.append(record)
    extensions = material.get("extensions", {})
    if not isinstance(extensions, dict):
        return  # Already reported by the extension walk.
    extensions = {k: v for k, v in extensions.items() if k != TABLE["emission"]["extension"]}
    glass_extensions = validator._glass_accepted.get(id(material), set()) if glass else set()
    if "layers" in limits:
        check_layers(kind, limits, extensions, refuse, record)
    elif extensions.keys() - set(TABLE["legacy_extensions"]) - glass_extensions:
        validator.add("extension.unsupported", f"{label}: unsupported extension for {kind}")
    for name in limits.get("forbid", []):
        if name in extensions:
            refuse(name.removeprefix("KHR_materials_"), f"{kind} forbids {name}")
    specular = extensions.get("KHR_materials_specular")
    if "layers" not in limits and isinstance(specular, dict):
        value = specular.get("specularFactor", 1)
        maximum = limits.get("specular_max", 1)
        if not unit(value) or value > maximum:
            refuse("specular", f"{kind} needs specularFactor in [0, {maximum}]")
    if glass:
        return
    pbr = material.get("pbrMetallicRoughness", {})
    if not isinstance(pbr, dict):
        return refuse("invalid", "expected pbrMetallicRoughness object")
    metallic, roughness = pbr.get("metallicFactor", 1), pbr.get("roughnessFactor", 1)
    factor = pbr.get("baseColorFactor", [1] * 4)
    minimum = limits.get("metallic_min", 0)
    if not unit(metallic) or not minimum <= metallic <= limits["metallic_max"]:
        return refuse("metallic", f"{kind} needs metallicFactor in [{minimum}, {limits['metallic_max']}]")
    if not unit(roughness):
        return refuse("roughness", "roughnessFactor must be in [0, 1]")
    if not isinstance(factor, list) or len(factor) != 4 or not all(map(unit, factor)):
        return refuse("luminance", "baseColorFactor must have four numbers in [0, 1]")

    threshold = limits.get("luminance_when_metallic_above", -1)
    colour = None
    median, p5, blue_min, p99, constant = 1, 1, 1, 0, metallic > threshold
    try:
        if "baseColorTexture" in pbr:
            colour = Texture(validator, pbr["baseColorTexture"])
        packed = Texture(validator, pbr["metallicRoughnessTexture"]) if "metallicRoughnessTexture" in pbr else None
        if packed or colour:
            for mesh, primitive, row in validator.mesh_primitives:
                if row.get("material") == index and packed and packed.attribute not in row["attributes"]:
                    validator.add("attribute.texcoord", f"{label}: metallicRoughnessTexture needs {packed.attribute}",
                                  mesh=mesh, primitive=primitive, attribute=packed.attribute)
                    return
            median, p5, blue_min, p99, constant = measure(validator, index, packed, colour, metallic, threshold)
    except (KeyError, IndexError, ValueError, TypeError, struct.error, zlib.error) as error:
        return refuse("texture", f"cannot measure used texels: {error}")
    if metallic * blue_min < minimum:
        refuse("metallic", f"effective metallic below {minimum}")
    if p99 > limits.get("metallic_texture_p99_max", 1):
        refuse("metallic", f"metallic texture p99 {p99:g} exceeds {limits['metallic_texture_p99_max']}")
    upper = limits.get("roughness_median_max", 1)
    if not limits["roughness_median_min"] <= roughness * median <= upper or roughness * p5 < limits["roughness_p5_min"]:
        refuse("roughness", f"{kind} effective roughness median {roughness * median:g}, p5 {roughness * p5:g}"
               f" need median in [{limits['roughness_median_min']}, {upper}] and p5 ≥ {limits['roughness_p5_min']}")

    low, high = limits["luminance_min"], limits.get("luminance_max", 1)
    weights = tuple(a * b for a, b in zip((.2126, .7152, .0722), factor))
    if colour:
        for i, used in enumerate(colour.used):
            if used:
                start = i * colour.channels
                luma = sum(weights[c] * LINEAR[colour.pixels[start + c]] for c in range(3))
                if not low - 1e-12 <= luma <= high + 1e-12:
                    return refuse("luminance", f"texel {i} linear luminance {luma:g} outside [{low}, {high}]")
    elif constant and not low - 1e-12 <= sum(weights) <= high + 1e-12:
        refuse("luminance", f"linear luminance {sum(weights):g} outside [{low}, {high}]")
