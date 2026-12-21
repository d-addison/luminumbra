"""Compile small textured kit triangles with the production processor."""

from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/blender"))
from test_part_admission import part, surface, texture, write_glb


def compile_part(directory, processor, name, fixture, *args):
    source = directory / f"{name}.glb"
    write_glb(source, *fixture)
    subprocess.run([processor, source, source.with_suffix(".lmesh"), "--kit",
                    "--texture-mode", "bc", *args], check=True)


def make(directory, processor):
    directory.mkdir(parents=True, exist_ok=True)
    extension = "KHR_materials_emissive_strength"
    lamp = dict(surface(), name="lamp", emissiveFactor=[1, .5, 1],
                extensions={extension: {"emissiveStrength": 6}})
    doc, binary = texture(part(lamp), "emissiveTexture", [(255, 128, 0)] * 16, width=4)
    lamp["emissiveTexture"] = lamp["pbrMetallicRoughness"].pop("emissiveTexture")
    doc["extensionsUsed"] = [extension]
    # Source material indices need not start at the first used slot.
    doc["materials"].insert(0, surface())
    doc["meshes"][0]["primitives"][0]["material"] = 1
    compile_part(directory, processor, "lamp", (doc, binary), "--emit-lods")

    mask = dict(surface(), alphaMode="MASK", alphaCutoff=.75)
    mask["pbrMetallicRoughness"]["baseColorFactor"][3] = .625
    compile_part(directory, processor, "mask", part(mask))

    glass = dict(surface("glass"), name="glass_panel", alphaMode="BLEND",
                 emissiveFactor=[0, .125, .125])
    glass["extras"]["luminumbra_emission"] = {"intensity": 4}
    glass["pbrMetallicRoughness"]["baseColorFactor"] = [0, 1, 1, .5]
    panel = texture(part(glass), "baseColorTexture", [(255, 255, 255, 128)] * 16, width=4)
    panel = texture(panel, "emissiveTexture", [(0, 255, 0)] * 16, width=4)
    glass["emissiveTexture"] = glass["pbrMetallicRoughness"].pop("emissiveTexture")
    compile_part(directory, processor, "glass", panel)


if __name__ == "__main__":
    make(Path(sys.argv[1]), sys.argv[2])
