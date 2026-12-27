"""Decode Basis and direct BC kit images with the same bounded transcoder as the runtime."""

import contextlib
import hashlib
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import zlib

from kit_finish import BASIS, DIRECT, embedded, lookup, png, require

EXTENSION = BASIS
_memo = None


class SharedDecodes:
    """Results of one validation pass, replayed in order by the next pass over the same images."""

    def __init__(self):
        self.results = {}
        self.used = {}

    def next_pass(self):
        self.used = {}

    def take(self, key):
        number = self.used[key] = self.used.get(key, 0) + 1
        rows = self.results.get(key, [])
        return rows[number - 1] if number <= len(rows) else None

    def put(self, key, decoded):
        rows = self.results.setdefault(key, [])
        if len(rows) < self.used[key]:
            rows.append(decoded)


@contextlib.contextmanager
def shared_decodes():
    """Decode each image occurrence once when one caller validates the same files twice."""
    global _memo
    outer, _memo = _memo, SharedDecodes()
    try:
        yield _memo
    finally:
        _memo = outer


def decode(data, kind, processor, *, direct=False):
    require(len(data) >= 104 and data[:12] == b"\xabKTX 20\xbb\r\n\x1a\n",
            "truncated or invalid KTX2 header")
    vk = struct.unpack_from("<I", data, 12)[0]
    if direct:
        require(vk != 0, "expected a direct BC payload")
    else:
        require(vk == 0, "KHR_texture_basisu requires a Basis payload")
    if processor is None:
        processor = os.environ.get("LUMINUMBRA_ASSET_PROCESSOR") or shutil.which("asset_processor")
    require(processor, "KTX2 needs asset_processor on PATH or LUMINUMBRA_ASSET_PROCESSOR")
    key = hashlib.sha256(data).digest(), kind, direct, str(processor)
    if _memo is not None:
        cached = _memo.take(key)
        if cached is not None:
            return cached
    with tempfile.TemporaryDirectory() as directory:
        source = Path(directory) / "image.ktx2"
        output = source.with_suffix(".rgba")
        source.write_bytes(data)
        result = subprocess.run([processor, "--decode-ktx2", kind, source, output],
                                capture_output=True, text=True, encoding="utf-8", errors="replace")
        require(result.returncode == 0, result.stderr.strip() or "KTX2 decode failed")
        width, height = struct.unpack_from("<II", data, 20)
        pixels = output.read_bytes()
        require(len(pixels) == 4 * width * height, "invalid KTX2 decode extent")
        decoded = width, height, 4, pixels
        if _memo is not None:
            _memo.put(key, decoded)
        return decoded


def compare(decoded, reference, kind):
    width, height, _, pixels = decoded
    w, h, stride, source = reference
    require((w, h) == (width, height), "fallback extent mismatch")
    channels = {"mask": 1, "normal": 2}.get(kind, 4)
    for c in range(channels):
        bound = 4 if c == 3 else 10 if kind in ("color", "emissive") else 8
        if c == 3 and stride == 3:
            error = sum((a - 255)**2 for a in pixels[c::4])
        else:
            error = sum((a - b)**2 for a, b in zip(pixels[c::4], source[c::stride], strict=True))
        require(error <= width * height * bound**2, "exceeds per-channel round-trip error budget")


def bindings(doc):
    by_texture = {}
    multichannel = set()
    for number, material in enumerate(doc.get("materials", [])):
        pbr = material.get("pbrMetallicRoughness", {})
        extensions = material.get("extensions", {})
        volume = extensions.get("KHR_materials_volume", {})
        transmission = extensions.get("KHR_materials_transmission", {})
        for obj, slot, kind in ((pbr, "baseColorTexture", "color"),
                                (pbr, "metallicRoughnessTexture", "orm"),
                                (material, "occlusionTexture", "mask"),
                                (material, "normalTexture", "normal"),
                                (material, "emissiveTexture", "emissive"),
                                (volume, "thicknessTexture", "orm"),
                                (transmission, "transmissionTexture", "orm")):
            if slot not in obj:
                continue
            index = obj[slot]["index"]
            texture = lookup(doc, "textures", index)
            by_texture.setdefault(index, []).append((number, slot, kind))
            direct = texture.get("extensions", {}).get(DIRECT)
            if kind != "mask" and isinstance(direct, dict):
                multichannel.add(direct.get("source"))
    return by_texture, multichannel


def ktx_source(validator, payload):
    require(isinstance(payload, dict), "invalid KTX2 extension")
    source = payload.get("source")
    images = validator.document.get("images")
    require(type(source) is int and isinstance(images, list) and 0 <= source < len(images),
            "invalid KTX2 texture source")
    return embedded(validator, source, "image/ktx2")


def selected_image(processor, kind, direct, basis, fallback):
    if direct is None:
        return decode(basis, kind, processor)
    selected = decode(direct, kind, processor, direct=True)
    if basis is not None:
        basis_kind = "orm" if kind == "mask" else kind
        compare(selected, decode(basis, basis_kind, processor), kind)
    if fallback is not None:
        compare(selected, fallback, kind)
    return selected


def prepare(validator):
    doc = validator.document
    try:
        by_texture, multichannel = bindings(doc)
    except (AttributeError, KeyError, TypeError, ValueError) as error:
        validator.add("material.texture", f"invalid KTX2 binding: {error}")
        return
    for index, texture in enumerate(doc["textures"]):
        if not isinstance(texture, dict) or not isinstance(texture.get("extensions"), dict):
            continue
        extensions = texture["extensions"]
        if BASIS not in extensions and DIRECT not in extensions:
            continue
        try:
            roles = by_texture.get(index)
            require(roles, "unbound KTX2 texture")
            basis = direct = fallback = image = None
            if BASIS in extensions:
                require(BASIS in doc.get("extensionsUsed", [])
                        and ("source" in texture or BASIS in doc.get("extensionsRequired", [])),
                        "missing KHR_texture_basisu declaration")
                basis = ktx_source(validator, extensions[BASIS])
            if DIRECT in extensions:
                require(DIRECT in doc.get("extensionsUsed", []), "missing direct BC in extensionsUsed")
                require("source" in texture or basis is not None, "direct BC needs a PNG or Basis fallback")
                direct = ktx_source(validator, extensions[DIRECT])
                image = extensions[DIRECT]["source"]
                identity = dict(image=image, source_bytes=len(direct),
                                sha256=hashlib.sha256(direct).hexdigest())
                if "source" in texture:
                    fallback = png(embedded(validator, texture["source"], "image/png"))
            checked = set()
            for material, role, kind in roles:
                if kind == "mask" and (direct is None or image in multichannel):
                    kind = "orm"
                if direct is not None:
                    validator.direct_textures.append(dict(identity, material=material, role=role,
                                                          kind=kind))
                if kind in checked:
                    continue
                checked.add(kind)
                decoded = selected_image(validator.processor, kind, direct, basis, fallback)
                if kind in ("color", "orm"):
                    validator.ktx_images[index] = decoded
        except (AttributeError, KeyError, TypeError, ValueError, OSError, struct.error, zlib.error) as error:
            validator.add("material.texture", f"KTX2 texture {index}: {error}")
