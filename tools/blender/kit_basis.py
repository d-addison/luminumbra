"""Decode kit Basis images with the same bounded transcoder as the runtime."""

import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

from kit_finish import lookup, require

EXTENSION = "KHR_texture_basisu"


def decode(data, kind, processor):
    require(len(data) >= 104 and data[:12] == b"\xabKTX 20\xbb\r\n\x1a\n",
            "truncated or invalid KTX2 header")
    require(struct.unpack_from("<I", data, 12)[0] == 0, "KHR_texture_basisu requires a Basis payload")
    processor = processor or os.environ.get("LUMINUMBRA_ASSET_PROCESSOR") or shutil.which("asset_processor")
    require(processor, "KTX2 needs asset_processor on PATH or LUMINUMBRA_ASSET_PROCESSOR")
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
        return width, height, 4, pixels


def roles(doc):
    for material in doc.get("materials", []):
        pbr = material.get("pbrMetallicRoughness", {})
        extensions = material.get("extensions", {})
        volume = extensions.get("KHR_materials_volume", {})
        transmission = extensions.get("KHR_materials_transmission", {})
        for obj, slot, kind in ((pbr, "baseColorTexture", "color"),
                                (pbr, "metallicRoughnessTexture", "orm"),
                                (material, "occlusionTexture", "orm"),
                                (material, "normalTexture", "normal"),
                                (material, "emissiveTexture", "emissive"),
                                (volume, "thicknessTexture", "orm"),
                                (transmission, "transmissionTexture", "orm")):
            if slot in obj:
                yield obj[slot]["index"], kind


def prepare(validator):
    doc = validator.document
    textures = doc.get("textures", [])
    if not isinstance(textures, list):
        return
    for index, texture in enumerate(textures):
        if not isinstance(texture, dict) or not isinstance(texture.get("extensions"), dict):
            continue
        if EXTENSION not in texture["extensions"]:
            continue
        try:
            require(EXTENSION in doc.get("extensionsUsed", [])
                    and ("source" in texture or EXTENSION in doc.get("extensionsRequired", [])),
                    "missing KHR_texture_basisu declaration")
            extension = texture["extensions"][EXTENSION]
            require(isinstance(extension, dict), "invalid extension")
            image = lookup(doc, "images", extension.get("source"))
            require("uri" not in image and image.get("mimeType") == "image/ktx2",
                    "expected embedded image/ktx2")
            view = lookup(doc, "bufferViews", image.get("bufferView"))
            start, size = view.get("byteOffset", 0), view.get("byteLength")
            require(view.get("buffer") == 0 and type(start) is int and type(size) is int
                    and start >= 0 and size > 0 and start + size <= len(validator.binary),
                    "invalid KTX2 buffer view")
            kinds = sorted({kind for ref, kind in roles(doc) if ref == index})
            require(kinds, "unbound KTX2 texture")
            for kind in kinds:
                decoded = decode(validator.binary[start:start + size], kind, validator.processor)
                if kind in ("color", "orm"):
                    validator.basis_images[index] = decoded
        except (AttributeError, KeyError, TypeError, ValueError, OSError) as error:
            validator.add("material.texture", f"KTX2 texture {index}: {error}")
