"""Exercise PNG, KHR_texture_basisu and direct BC kit textures through admission and load."""

import argparse
import copy
import hashlib
import json
import math
import os
from pathlib import Path
import random
import shutil
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_part_admission import part, surface, texture, write_glb
from validate_glb import report_for_path

WIDTH, HEIGHT = 64, 32
BASIS = "KHR_texture_basisu"
DIRECT = "EXT_luminumbra_texture_bc"
KINDS = ("color", "orm", "normal", "emissive")
SLOTS = ("baseColorTexture", "metallicRoughnessTexture", "normalTexture", "emissiveTexture")
# Direct BC Vulkan formats and their KHR data format models.
VK = {"color": 146, "orm": 145, "normal": 141, "emissive": 146, "mask": 139, "hdr": 143}
MODEL = {146: 134, 145: 134, 141: 132, 139: 131, 143: 133}


def fixture(root):
    rng = random.Random(2737)
    doc, binary = part(surface(roughness=1, grey=1))
    material = doc["materials"][0]
    pbr = material["pbrMetallicRoughness"]
    for i, slot in enumerate(SLOTS):
        pixels = []
        for y in range(HEIGHT):
            for x in range(WIDTH):
                noise = rng.randrange(-4, 5)
                pixels.append(((96 + x + noise, 132 + y + noise, 143 + noise),
                               (173 + noise, 208 + noise, 0),
                               (105 + noise, 146 + noise, 251),
                               (88 + noise, 50 + noise, 43 + noise))[i])
        doc, binary = texture((doc, binary), slot, pixels, width=WIDTH)
        if i >= 2:
            material[slot] = pbr.pop(slot)
        (root / f"{i}.rgba").write_bytes(b"".join(bytes((*pixel, 255)) for pixel in pixels))
    material["occlusionTexture"] = {"index": 1}
    write_glb(root / "png.glb", doc, binary)
    return doc, binary


def twin(original, blobs, path, fallback=False, extension=BASIS):
    doc, binary = copy.deepcopy(original)
    doc.setdefault("extensionsUsed", []).append(extension)
    if not fallback:
        doc["extensionsRequired"] = [BASIS]
        binary = binary[:doc["bufferViews"][doc["images"][0]["bufferView"]]["byteOffset"]]
        del doc["bufferViews"][doc["images"][0]["bufferView"]:]
        doc["images"].clear()
    for tex, blob in zip(doc["textures"], blobs, strict=True):
        if not fallback:
            del tex["source"]
        binary += b"\0" * (-len(binary) % 4)
        doc["bufferViews"].append({"buffer": 0, "byteOffset": len(binary), "byteLength": len(blob)})
        doc["images"].append({"mimeType": "image/ktx2", "bufferView": len(doc["bufferViews"]) - 1})
        tex.setdefault("extensions", {})[extension] = {"source": len(doc["images"]) - 1}
        binary += blob
    write_glb(path, doc, binary)
    return doc, binary


def change(blob, offset, data):
    return blob[:offset] + data + blob[offset + len(data):]


def decode(processor, root, kind, blob, error=None):
    source, output = root / "direct.ktx2", root / "direct.out"
    source.write_bytes(blob)
    result = subprocess.run([processor, "--decode-ktx2", kind, source, output],
                            capture_output=True, text=True, encoding="utf-8")
    if error:
        assert result.returncode == 1 and error in result.stderr, (kind, error, result.stderr)
        return None
    assert result.returncode == 0, result.stderr
    return output.read_bytes()


def levels(width, height, block):
    return block * sum(max(1, (width >> l) + 3 >> 2) * max(1, (height >> l) + 3 >> 2)
                       for l in range(max(width, height).bit_length()))


def check_direct(blob, kind, width, height):
    assert blob[:12] == b"\xabKTX 20\xbb\r\n\x1a\n"
    assert struct.unpack_from("<IIII", blob, 12) == (VK[kind], 1, width, height)
    count, scheme, dfd = struct.unpack_from("<III", blob, 40)
    assert (count, scheme) == (max(width, height).bit_length(), 2), (count, scheme)
    srgb = kind in ("color", "emissive")
    assert blob[dfd+12:dfd+15] == bytes((MODEL[VK[kind]], 1 if srgb or kind == "hdr" else 0,
                                         2 if srgb else 1))


def check_error(decoded, reference, bounds):
    assert len(decoded) == len(reference)
    squared = [sum((a - b)**2 for a, b in zip(decoded[c::4], reference[c::4])) for c in range(4)]
    for c, bound in enumerate(bounds):
        assert squared[c] <= len(reference) // 4 * bound**2, (c, squared)
    return squared


def rgbe(red, green, blue):
    mantissa, exponent = math.frexp(max(red, green, blue))
    scale = mantissa * 256 / max(red, green, blue)
    return bytes((int(red * scale), int(green * scale), int(blue * scale), exponent + 128))


def check_recompilation(processor, root):
    plain = root / "plain.glb"
    write_glb(plain, *part(surface()))
    output = root / "reused.lmesh"
    index = root / "reused.lmesh.textures.json"
    orphan = root / "reused.lmesh.12.ktx2"
    output.write_bytes(b"old mesh")
    for companion in (index, orphan):
        companion.write_bytes(b"old companion")
        result = subprocess.run([processor, plain, output], capture_output=True, text=True, encoding="utf-8")
        assert result.returncode == 1 and "Error [textures.stale]" in result.stderr, result
        assert output.read_bytes() == b"old mesh"
        assert companion.read_bytes() == b"old companion"
        companion.unlink()

    def compile_kit(source, count):
        subprocess.run([processor, source, output, "--kit"], check=True)
        assert output.read_bytes()[:4] in (b"LMSH", b"LMS4")
        rows = json.loads(index.read_bytes())["maps"]
        assert [row["suffix"] for row in rows] == [f".{i}.ktx2" for i in range(count)]
        for row in rows:
            payload = Path(f"{output}{row['suffix']}").read_bytes()
            assert hashlib.sha256(payload).hexdigest() == row["sha256"]

    compile_kit(root / "png.glb", 4)
    single = root / "single.glb"
    write_glb(single, *texture(part(surface(grey=1)), "baseColorTexture", [(128, 128, 128)] * 16,
                               width=4))
    orphan.write_bytes(b"old map")
    unrelated = [root / "reused.lmesh.extra.ktx2", root / "reused.lmesh.01.ktx2",
                 root / "other.lmesh.2.ktx2"]
    for path in unrelated:
        path.write_bytes(b"keep")
    compile_kit(single, 1)
    assert not orphan.exists()
    assert all(not (root / f"reused.lmesh.{i}.ktx2").exists() for i in range(1, 4))
    # Texture-less kits still publish an empty index for the parts library.
    compile_kit(plain, 0)
    assert not (root / "reused.lmesh.0.ktx2").exists()
    assert json.loads(index.read_bytes())["bindings"] == []
    materialless = root / "materialless.glb"
    write_glb(materialless, *part())
    compile_kit(materialless, 0)
    assert all(path.read_bytes() == b"keep" for path in unrelated)


def producer_maps(processor, root, original, direct, basis, process):
    # Distinguish passthrough from a deterministic re-encode of the same PNG.
    supplied = [b.replace(b"luminumbra.payloadSha256", b"unrelated_.payloadSha256")
                for b in direct]
    assert all(a != b for a, b in zip(supplied, direct, strict=True))
    path = root / "producer.glb"
    doc, binary = twin(original, supplied, path, fallback=True, extension=DIRECT)
    assert process("producer", mode="bc") == supplied
    subprocess.run([sys.executable, "-B", Path(__file__).with_name("validate_glb.py"),
                    "--profile", "kit", path],
                   env=dict(os.environ, LUMINUMBRA_ASSET_PROCESSOR=str(processor)),
                   stdout=subprocess.PIPE, check=True)
    assert report_for_path(path, profile="ordinary")[1] == 1
    index = json.loads((root / "producer.lmesh.textures.json").read_bytes())
    for i, row in enumerate(index["maps"]):
        assert row["image"] == doc["textures"][i]["extensions"][DIRECT]["source"]
        assert row["source_bytes"] == row["ktx2_bytes"] == len(supplied[i])
        assert row["sha256"] == hashlib.sha256(supplied[i]).hexdigest()

    # Basis-only fallback and explicit Basis output mode still preserve producer bytes.
    standard = twin(original, basis, root / "standard.glb")
    twin(standard, supplied, root / "portable.glb", fallback=True, extension=DIRECT)
    assert process("portable", mode="basis") == supplied
    # Supplying a good PNG as well cannot hide an unrelated Basis fallback.
    mixed = twin(original, [basis[3], *basis[1:]], root / "mixed.glb", fallback=True)
    twin(mixed, supplied, root / "invalid.glb", fallback=True, extension=DIRECT)
    process("invalid", "round-trip error", mode="bc")

    def refuse(changed, message):
        write_glb(root / "invalid.glb", changed, binary)
        process("invalid", message, mode="bc")

    refuse(dict(doc, extensionsRequired=[DIRECT]), "extensionsRequired")
    refuse(dict(doc, extensionsUsed=[]), "extensionsUsed")
    missing = copy.deepcopy(doc)
    del missing["textures"][0]["source"]
    refuse(missing, "fallback")
    wrong = copy.deepcopy(doc)
    wrong["textures"][0]["extensions"][DIRECT]["source"] = len(doc["images"])
    refuse(wrong, "source")
    unbound = copy.deepcopy(doc)
    unbound["textures"].append(unbound["textures"][0])
    refuse(unbound, "unbound")
    # A second binding of the same map must also match its own fallback.
    shared = copy.deepcopy(doc)
    shared["textures"].append(dict(shared["textures"][1], source=3))
    shared["materials"][0]["occlusionTexture"] = {"index": 4}
    refuse(shared, "round-trip error")

    dfd = struct.unpack_from("<I", supplied[0], 48)[0]
    smallest = struct.unpack_from("<Q", supplied[0], 80 + 24 * 6)[0]
    for blob, message in (
            (supplied[2], "does not match map kind"),
            (supplied[0][:79], "truncated"),
            (supplied[0][:-1], "KTX2"),
            (change(supplied[0], dfd + 14, b"\x01"), "data format descriptor"),
            (change(supplied[0], smallest, b"\0" * 4), "invalid Zstd level"),
            (basis[0], "direct BC payload"),
            (supplied[3], "round-trip error")):
        twin(original, [blob, *supplied[1:]], root / "invalid.glb", fallback=True, extension=DIRECT)
        process("invalid", message, mode="bc")

    # A small colour shift is within budget but crosses the matte luminance floor.
    # Finish validation must sample BC texels even when the core image passes.
    def flat(colour, width=4):
        return texture(part(surface(grey=1)), "baseColorTexture", [colour] * 16, width=width)

    light = flat((52, 52, 52))
    write_glb(root / "light.glb", *light)
    process("light", mode="bc", kinds=("color",), maps=(0,))
    dark, pixels = flat((44, 44, 44))
    view = dark["bufferViews"][dark["images"][0]["bufferView"]]
    image = root / "flat.png"
    image.write_bytes(pixels[view["byteOffset"]:view["byteOffset"] + view["byteLength"]])
    encoded = root / "flat.ktx2"
    subprocess.run([processor, "--encode-ktx2", "color", image, encoded], check=True)
    for fallback, error in ((light, "material.luminance"),
                            (flat((52, 52, 52, 244)), "round-trip error"),
                            (flat((52, 52, 52), width=8), "fallback extent mismatch")):
        twin(fallback, [encoded.read_bytes()], root / "invalid.glb", fallback=True, extension=DIRECT)
        process("invalid", error, mode="bc")


def run_direct(processor, root, original, basis, process):
    """Direct BC payloads: the default processor mode, refusals and HDR."""
    shutil.copyfile(root / "png.glb", root / "bc.glb")
    blobs = process("bc", mode="bc")
    assert blobs == process("bc", mode="bc"), "non-deterministic BC encoder"
    producer_maps(processor, root, original, blobs, basis, process)
    index = json.loads((root / "bc.lmesh.textures.json").read_bytes())
    for i, (kind, blob, row) in enumerate(zip(KINDS, blobs, index["maps"], strict=True)):
        check_direct(blob, kind, WIDTH, HEIGHT)
        assert row["sha256"] == hashlib.sha256(blob).hexdigest() and row["ktx2_bytes"] == len(blob)
        assert row["rgba8_bytes"] == 4 * sum(max(1, WIDTH >> l) * max(1, HEIGHT >> l) for l in range(7))
        assert row["desktop_bytes"] == levels(WIDTH, HEIGHT, 16)
        bound = 10 if kind in ("color", "emissive") else 8
        squared = check_error(decode(processor, root, kind, blob), (root / f"{i}.rgba").read_bytes(),
                              (bound, bound, bound, 4))
        print("BC", kind, "RGBA squared error over", WIDTH * HEIGHT, "texels", squared)
    print("Direct BC bytes", {k: sum(row[k] for row in index["maps"])
                              for k in ("source_bytes", "ktx2_bytes", "rgba8_bytes", "desktop_bytes")})
    # The default mode is direct BC; the processor refuses unknown modes.
    default = subprocess.run([processor, root / "png.glb", root / "default.lmesh", "--kit"], check=True)
    assert default.returncode == 0
    assert (root / "default.lmesh.0.ktx2").read_bytes() == blobs[0]
    for arguments in (["--kit", "--texture-mode", "etc1s"], ["--texture-mode", "bc"],
                      ["--texture-mode", "basis"]):
        result = subprocess.run([processor, root / "png.glb", root / "mode.lmesh", *arguments],
                                capture_output=True, text=True, encoding="utf-8")
        assert result.returncode == 1 and "--texture-mode" in result.stderr, result.stderr
    # The encode command writes the same bytes as the kit path.
    doc, binary = original
    view = doc["bufferViews"][doc["images"][0]["bufferView"]]
    (root / "color.png").write_bytes(binary[view["byteOffset"]:view["byteOffset"] + view["byteLength"]])
    subprocess.run([processor, "--encode-ktx2", "color", root / "color.png", root / "color.ktx2"], check=True)
    assert (root / "color.ktx2").read_bytes() == blobs[0]
    # KHR_texture_basisu carries Basis payloads only.
    twin(original, blobs, root / "bcbasis.glb")
    process("bcbasis", "requires a Basis payload")
    # Damage the container, descriptor, digest and Zstd levels; mismatch kinds.
    color, dfd = blobs[0], struct.unpack_from("<I", blobs[0], 48)[0]
    renamed = color.replace(b"luminumbra.payloadSha256", b"unrelated_.payloadSha256")
    assert decode(processor, root, "color", renamed) == decode(processor, root, "color", color)
    smallest = struct.unpack_from("<Q", color, 80 + 24 * 6)[0]
    for kind, damaged, error in (
            ("color", color[:79], "KTX2: truncated"),
            ("color", color[:-1], "KTX2"),
            ("color", color[:-1] + bytes([color[-1] ^ 1]), "SHA-256"),
            ("color", change(color, 12, struct.pack("<I", 145)), "does not match map kind"),
            ("color", change(color, 40, b"\x06"), "full mip chain"),
            ("color", change(color, 44, b"\x00"), "unsupported supercompression"),
            ("color", change(color, 84, b"\x01"), "64-bit"),
            ("color", change(color, dfd + 14, b"\x01"), "data format descriptor"),
            ("color", change(renamed, smallest, b"\0" * 4), "invalid Zstd level"),
            ("color", blobs[2], "does not match map kind"),
            ("normal", color, "does not match map kind"),
            ("mask", basis[1], "Basis payload does not match map kind"),
            ("hdr", basis[0], "Basis payload does not match map kind")):
        decode(processor, root, kind, damaged, error)
    # An image used only for occlusion becomes a BC4 mask, and stays ORM in Basis mode.
    mask = [(min(255, 80 + 2 * x + y + random.Random(x * HEIGHT + y).randrange(-4, 5)),) * 3
            for y in range(HEIGHT) for x in range(WIDTH)]
    doc, binary = texture(copy.deepcopy(original), "occlusionTexture", mask, width=WIDTH)
    doc["materials"][0]["occlusionTexture"] = doc["materials"][0]["pbrMetallicRoughness"].pop(
        "occlusionTexture")
    write_glb(root / "maskbasis.glb", doc, binary)
    process("maskbasis", kinds=("color", "orm", "normal", "orm", "emissive"), maps=range(5))
    write_glb(root / "mask.glb", doc, binary)
    masked = process("mask", mode="bc", kinds=("color", "orm", "normal", "mask", "emissive"),
                     maps=range(5))
    assert masked[:3] == blobs[:3] and masked[4] == blobs[3]
    twin((doc, binary), [*blobs, masked[3]], root / "producer_mask.glb",
         fallback=True, extension=DIRECT)
    assert process("producer_mask", mode="basis", kinds=("color", "orm", "normal", "mask",
                                                        "emissive"), maps=range(5)) == masked
    check_direct(masked[3], "mask", WIDTH, HEIGHT)
    row = json.loads((root / "mask.lmesh.textures.json").read_bytes())["maps"][3]
    assert row["desktop_bytes"] == levels(WIDTH, HEIGHT, 8)
    decoded = decode(processor, root, "mask", masked[3])
    reference = b"".join(bytes((*pixel, 255)) for pixel in mask)
    print("BC mask squared error", check_error(decoded, reference, (8,)))
    assert decoded[0::4] == decoded[1::4] == decoded[2::4] and set(decoded[3::4]) == {255}
    decode(processor, root, "orm", masked[3], "does not match map kind")
    # Linear HDR through BC6H within 5% of the RGB RMS: a sky gradient with a sun.
    header = b"#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 8 +X 16\n"
    hdr = [rgbe(.02 + x * .5, .1 + y * .8, 3 + (x + y) * 2.5 + (40 if 5 <= x <= 6 and 2 <= y <= 3 else 0))
           for y in range(8) for x in range(16)]
    (root / "sky.hdr").write_bytes(header + b"".join(hdr))
    subprocess.run([processor, "--encode-ktx2", "hdr", root / "sky.hdr", root / "sky.ktx2"], check=True)
    sky = (root / "sky.ktx2").read_bytes()
    check_direct(sky, "hdr", 16, 8)
    halves = struct.unpack("<512e", decode(processor, root, "hdr", sky))
    expected = [math.ldexp(p[c], p[3] - 136) for p in hdr for c in range(3)]
    actual = [h for i, h in enumerate(halves) if i % 4 != 3]
    error = sum((a - b)**2 for a, b in zip(actual, expected, strict=True))
    assert error <= .0025 * sum(b * b for b in expected), error
    # The kit sidecar can bind a linear sky to emission without a glTF HDR extension.
    shutil.copyfile(root / "bc.lmesh", root / "hdr.lmesh")
    emission = index["maps"][3]
    assert emission["kind"] == "emissive"
    emission.update(kind="hdr", source_bytes=(root / "sky.hdr").stat().st_size,
                    sha256=hashlib.sha256(sky).hexdigest(), ktx2_bytes=len(sky),
                    rgba8_bytes=8 * sum(max(1, 16 >> i) * max(1, 8 >> i) for i in range(5)),
                    desktop_bytes=levels(16, 8, 16), levels=5)
    for row, blob in zip(index["maps"], [*blobs[:3], sky], strict=True):
        (root / f"hdr.lmesh{row['suffix']}").write_bytes(blob)
    (root / "hdr.lmesh.textures.json").write_text(json.dumps(index), encoding="utf-8")
    # Per-texel noise in one channel is beyond BC6H endpoints and is refused.
    noise = [rgbe(.02 + x * .5, .1 + y * .8, 3 + x * y % 5 * 10) for y in range(8) for x in range(16)]
    (root / "noise.hdr").write_bytes(header + b"".join(noise))
    result = subprocess.run([processor, "--encode-ktx2", "hdr", root / "noise.hdr", root / "noise.ktx2"],
                            capture_output=True, text=True, encoding="utf-8")
    assert result.returncode == 1 and "exceeds HDR round-trip error budget" in result.stderr, result.stderr
    assert set(halves[3::4]) == {1.0}
    decode(processor, root, "color", sky, "does not match map kind")
    twin(original, [sky, *blobs[1:]], root / "hdr_slot.glb", fallback=True, extension=DIRECT)
    process("hdr_slot", "does not match map kind", mode="bc")
    return blobs


def png_reference(processor, image, doc, binary, index, mode):
    view = doc["bufferViews"][doc["images"][index]["bufferView"]]
    start = view["byteOffset"]
    image.write_bytes(binary[start:start + view["byteLength"]])
    subprocess.run([processor, image, image.with_suffix(".ltex"), mode], check=True)


def normal_fixtures(processor, root, process):
    """Feed the identical embedded PNG to the kit encoder and the RGBA8 reference."""
    def normal(x, y):
        z = math.sqrt(1 - x * x - y * y)
        return tuple(round((c + 1) * 127.5) for c in (x, y, z))

    # The tilted plane rounds to (201, 54, 200), length 0.99397 with no variance.
    # Also exercise a smooth periodic bump spanning many BC blocks and
    # alternating slopes with constant Z and a known derivative on each axis.
    angles = [math.tau * (i + .5) / WIDTH for i in range(WIDTH)]
    for name, pixels in (
            ("flat", [normal(.58, -.58)] * WIDTH**2),
            ("curved", [normal(.32 * math.sin(u) * math.cos(v), .24 * math.cos(u) * math.sin(v))
                        for v in angles for u in angles]),
            ("fine", [normal(.24 if x % 2 else -.24, .18 if y % 2 else -.18)
                      for y in range(WIDTH) for x in range(WIDTH)])):
        doc, binary = texture(part(surface()), "normalTexture", pixels, width=WIDTH)
        material = doc["materials"][0]
        material["normalTexture"] = material["pbrMetallicRoughness"].pop("normalTexture")
        write_glb(root / f"{name}.glb", doc, binary)
        blob, = process(name, mode="bc", kinds=("normal",), maps=(0,))
        check_direct(blob, "normal", WIDTH, WIDTH)
        png_reference(processor, root / f"{name}.png", doc, binary, 0, "--normal-map")


def run(processor, root, render, diligent):
    def process(name, error=None, mode="basis", kinds=KINDS, maps=(0, 1, 2, 1, 3)):
        path = root / f"{name}.glb"
        report, status = report_for_path(path, profile="kit", processor=processor)
        output = root / f"{name}.lmesh"
        native = subprocess.run([processor, path, output, "--kit", "--texture-mode", mode],
                                capture_output=True, text=True, encoding="utf-8")
        assert (status, native.returncode) == ((1, 1) if error else (0, 0)), (report, native.stderr)
        if error:
            assert error in str(report["findings"]) and error in native.stderr, (report, native.stderr)
            return None
        index = json.loads(Path(f"{output}.textures.json").read_bytes())
        assert [row["kind"] for row in index["maps"]] == list(kinds)
        assert [row["map"] for row in index["bindings"]] == list(maps)
        if name == "producer":
            expected = {(b["material"], b["role"], index["maps"][b["map"]]["sha256"])
                        for b in index["bindings"]}
            assert {(r["material"], r["role"], r["sha256"])
                    for r in report["direct_textures"]} == expected
        return [Path(f"{output}{row['suffix']}").read_bytes() for row in index["maps"]]

    original = fixture(root)
    check_recompilation(processor, root)
    blobs = process("png")
    first_mesh = (root / "png.lmesh").read_bytes()
    assert first_mesh[:4] == b"LMS4"
    assert struct.unpack_from("<4sIII", first_mesh, -16) == (b"KTX1", 0, 3, 0)
    first_index = (root / "png.lmesh.textures.json").read_bytes()
    assert blobs == process("png"), "non-deterministic compressor"
    assert first_mesh == (root / "png.lmesh").read_bytes(), "non-deterministic mesh bindings"
    assert first_index == (root / "png.lmesh.textures.json").read_bytes()
    index = json.loads(first_index)
    for i, (kind, blob, row) in enumerate(zip(KINDS, blobs, index["maps"], strict=True)):
        assert blob[:12] == b"\xabKTX 20\xbb\r\n\x1a\n"
        assert struct.unpack_from("<II", blob, 40) == (7, 1 if kind in ("color", "emissive") else 2)
        assert row["ktx2_bytes"] == len(blob)
        assert row["sha256"] == hashlib.sha256(blob).hexdigest()
        dfd = struct.unpack_from("<I", blob, 48)[0]
        assert blob[dfd+13:dfd+15] == (b"\x01\x02" if kind in ("color", "emissive") else b"\x00\x01")
        assert row["rgba8_bytes"] == 4 * sum(max(1, WIDTH >> l) * max(1, HEIGHT >> l) for l in range(7))
        block = 8 if kind in ("color", "emissive") else 16
        assert row["desktop_bytes"] == block * sum(max(1, WIDTH >> (l+2)) * max(1, HEIGHT >> (l+2))
                                                   for l in range(7))
        output = root / "decoded.rgba"
        subprocess.run([processor, "--decode-ktx2", kind, root / f"png.lmesh.{i}.ktx2", output], check=True)
        decoded, reference = output.read_bytes(), (root / f"{i}.rgba").read_bytes()
        assert len(decoded) == len(reference)
        squared = []
        for c in range(4):
            bound = 4 if c == 3 else 10 if kind in ("color", "emissive") else 8
            error = sum((a - b)**2 for a, b in zip(decoded[c::4], reference[c::4]))
            squared.append(error)
            assert error <= WIDTH * HEIGHT * bound**2, (kind, c, error)
        print(kind, "RGBA squared error over", WIDTH * HEIGHT, "texels", squared)
    print("Kit texture bytes", {k: sum(row[k] for row in index["maps"])
                                for k in ("source_bytes", "ktx2_bytes", "rgba8_bytes", "desktop_bytes")})
    twin(original, blobs, root / "basis.glb")
    assert process("basis") == blobs
    subprocess.run([sys.executable, "-B", Path(__file__).with_name("validate_glb.py"),
                    "--profile", "kit", root / "basis.glb"],
                   env=dict(os.environ, LUMINUMBRA_ASSET_PROCESSOR=str(processor)),
                   stdout=subprocess.PIPE, check=True)
    assert (root / "basis.lmesh").read_bytes() == (root / "png.lmesh").read_bytes()
    assert report_for_path(root / "basis.glb", profile="ordinary")[1] == 1
    twin(original, blobs, root / "fallback.glb", fallback=True)
    assert process("fallback") == blobs
    # Third-party Basis writers do not carry the optional Luminumbra key.
    external = [blob.replace(b"luminumbra.payloadSha256", b"unrelated_.payloadSha256") for blob in blobs]
    twin(original, external, root / "external.glb")
    assert process("external") == external
    # Damage both codecs, including fields whose low 32 bits are still valid.
    small_level = struct.unpack_from("<Q", blobs[1], 80 + 24 * 6)[0]
    codebook = struct.unpack_from("<Q", blobs[0], 64)[0]
    for i, damaged in ((0, blobs[0][:79]), (0, blobs[0][:-1]),
                       (0, blobs[0][:-1] + bytes([blobs[0][-1] ^ 1])),
                       (1, change(blobs[1], 80, b"\xff" * 8)),
                       (1, change(blobs[1], 84, b"\x01")),
                       (1, change(blobs[1], 40, b"\x06")),
                       (1, change(blobs[1], small_level, b"\0" * 4)),
                       (0, change(blobs[0], codebook+4, b"\xff" * 4)),
                       (2, blobs[2][:-1]), (3, b"?" + blobs[3][1:]), (1, blobs[0])):
        broken = blobs.copy()
        broken[i] = damaged
        twin(original, broken, root / "broken.glb", fallback=True)
        process("broken", "KTX2")
    # A valid compressed map must still undergo the same finish checks.
    dark = copy.deepcopy(original)
    dark[0]["materials"][0]["pbrMetallicRoughness"]["baseColorFactor"] = [.04, .04, .04, 1]
    twin(dark, blobs, root / "dark.glb")
    process("dark", "material.luminance")
    # Opaque opposing hues in the same block exceed ETC1S's RGB budget.
    colors = [(220, 48, 48) if (x+y) % 2 else (48, 190, 180) for y in range(8) for x in range(8)]
    contrast = texture(part(surface(grey=1)), "baseColorTexture", colors, width=8)
    write_glb(root / "contrast.glb", *contrast)
    subprocess.run([processor, root / "contrast.glb", root / "contrast.lmesh", "--kit",
                    "--texture-mode", "basis"], check=True)
    assert struct.unpack_from("<II", (root / "contrast.lmesh.0.ktx2").read_bytes(), 40) == (4, 2)
    # Straight, nonconstant alpha must survive the color path and select UASTC.
    rgba = [(120, 133, 156, 40 + x * 10) for _ in range(4) for x in range(16)]
    alpha = texture(part(surface(grey=1)), "baseColorTexture", rgba, width=16)
    write_glb(root / "alpha.glb", *alpha)
    subprocess.run([processor, root / "alpha.glb", root / "alpha.lmesh", "--kit",
                    "--texture-mode", "basis"], check=True)
    image = root / "alpha.lmesh.0.ktx2"
    assert struct.unpack_from("<II", image.read_bytes(), 40) == (5, 2)
    subprocess.run([processor, "--decode-ktx2", "color", image, output], check=True)
    assert sum((a - b[3])**2 for a, b in zip(output.read_bytes()[3::4], rgba, strict=True)) <= len(rgba) * 16
    direct = run_direct(processor, root, original, blobs, process)
    if render:
        normal_fixtures(processor, root, process)
        doc, binary = original
        for i, mode in enumerate(("--srgb", "--linear", "--normal-map", "--srgb")):
            png_reference(processor, root / f"{i}.png", doc, binary, i, mode)
        # Keep a valid index with one same-size corrupted payload for runtime readback.
        (root / "damaged.lmesh.textures.json").write_bytes(first_index)
        (root / "damaged.lmesh.0.ktx2").write_bytes(blobs[0][:-1] + bytes([blobs[0][-1] ^ 1]))
        # A colour BC7 payload where the index expects BC5, with a matching digest,
        # and a normal map row relabelled as colour.
        bc_index = json.loads((root / "bc.lmesh.textures.json").read_bytes())
        for name in ("mismatch", "role"):
            index = copy.deepcopy(bc_index)
            for i, blob in enumerate(direct):
                (root / f"{name}.lmesh.{i}.ktx2").write_bytes(blob)
            if name == "mismatch":
                (root / f"{name}.lmesh.2.ktx2").write_bytes(direct[0])
                index["maps"][2].update(sha256=hashlib.sha256(direct[0]).hexdigest(),
                                        ktx2_bytes=len(direct[0]))
            else:
                index["maps"][2]["kind"] = "color"
            (root / f"{name}.lmesh.textures.json").write_text(json.dumps(index), encoding="utf-8")
        subprocess.run([render, root], check=True)
    if diligent:
        for mesh in ("basis.lmesh", "bc.lmesh", "mask.lmesh", "hdr.lmesh"):
            subprocess.run([diligent, "--gtest_filter=RhiDeviceBringupGpu.*DeviceCreatesHeadless",
                            "--gtest_fail_if_no_test_selected"],
                           env=dict(os.environ, LUMINUMBRA_TEST_KIT_MESH=str(root / mesh)), check=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--processor", type=Path, required=True)
    parser.add_argument("--work", type=Path)
    parser.add_argument("--render", type=Path)
    parser.add_argument("--diligent", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        work = args.work or Path(directory)
        work.mkdir(parents=True, exist_ok=True)
        run(args.processor, work, args.render, args.diligent)
