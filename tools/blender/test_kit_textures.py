"""Exercise PNG and KHR_texture_basisu twins through both kit admission paths."""

import argparse
import copy
import hashlib
import json
import os
from pathlib import Path
import random
import struct
import subprocess
import sys
import tempfile

from test_part_admission import part, surface, texture, write_glb
from validate_glb import report_for_path

WIDTH, HEIGHT = 64, 32
BASIS = "KHR_texture_basisu"
KINDS = ("color", "orm", "normal", "emissive")
SLOTS = ("baseColorTexture", "metallicRoughnessTexture", "normalTexture", "emissiveTexture")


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


def twin(original, blobs, path, fallback=False):
    doc, binary = copy.deepcopy(original)
    doc["extensionsUsed"] = [BASIS]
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
        tex["extensions"] = {BASIS: {"source": len(doc["images"]) - 1}}
        binary += blob
    write_glb(path, doc, binary)


def run(processor, root, render, diligent):
    def process(name, error=None):
        path = root / f"{name}.glb"
        report, status = report_for_path(path, profile="kit", processor=processor)
        output = root / f"{name}.lmesh"
        native = subprocess.run([processor, path, output, "--kit"], capture_output=True, text=True)
        assert (status, native.returncode) == ((1, 1) if error else (0, 0)), (report, native.stderr)
        if error:
            assert error in str(report["findings"]) and error in native.stderr, (report, native.stderr)
            return None
        index = json.loads(Path(f"{output}.textures.json").read_bytes())
        assert [row["kind"] for row in index["maps"]] == list(KINDS)
        assert [row["map"] for row in index["bindings"]] == [0, 1, 2, 1, 3]
        return [Path(f"{output}{row['suffix']}").read_bytes() for row in index["maps"]]

    original = fixture(root)
    blobs = process("png")
    first_index = (root / "png.lmesh.textures.json").read_bytes()
    assert blobs == process("png"), "non-deterministic compressor"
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
    def change(blob, offset, data):
        return blob[:offset] + data + blob[offset + len(data):]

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
    subprocess.run([processor, root / "contrast.glb", root / "contrast.lmesh", "--kit"], check=True)
    assert struct.unpack_from("<II", (root / "contrast.lmesh.0.ktx2").read_bytes(), 40) == (4, 2)
    # Straight, nonconstant alpha must survive the color path and select UASTC.
    rgba = [(120, 133, 156, 40 + x * 10) for _ in range(4) for x in range(16)]
    alpha = texture(part(surface(grey=1)), "baseColorTexture", rgba, width=16)
    write_glb(root / "alpha.glb", *alpha)
    subprocess.run([processor, root / "alpha.glb", root / "alpha.lmesh", "--kit"], check=True)
    image = root / "alpha.lmesh.0.ktx2"
    assert struct.unpack_from("<II", image.read_bytes(), 40) == (5, 2)
    subprocess.run([processor, "--decode-ktx2", "color", image, output], check=True)
    assert sum((a - b[3])**2 for a, b in zip(output.read_bytes()[3::4], rgba, strict=True)) <= len(rgba) * 16
    if render:
        doc, binary = original
        for i, mode in enumerate(("--srgb", "--linear", "--normal-map", "--srgb")):
            view = doc["bufferViews"][doc["images"][i]["bufferView"]]
            start = view["byteOffset"]
            image = root / f"{i}.png"
            image.write_bytes(binary[start:start+view["byteLength"]])
            subprocess.run([processor, image, image.with_suffix(".ltex"), mode], check=True)
        # Keep a valid index with one same-size corrupted payload for runtime readback.
        (root / "damaged.lmesh.textures.json").write_bytes(first_index)
        (root / "damaged.lmesh.0.ktx2").write_bytes(blobs[0][:-1] + bytes([blobs[0][-1] ^ 1]))
        subprocess.run([render, root], check=True)
    if diligent:
        subprocess.run([diligent, "--gtest_filter=RhiDeviceBringupGpu.*DeviceCreatesHeadless"],
                       env=dict(os.environ, LUMINUMBRA_TEST_KIT_MESH=str(root / "basis.lmesh")), check=True)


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
