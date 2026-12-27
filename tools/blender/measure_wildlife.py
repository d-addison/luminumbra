"""Measure a mixed herd in a fresh background Blender process on Linux.

Share mesh data and armature data. Give each animal a separate pose. Report
process resident memory, which includes Blender and its dependency graph.
"""
import json
from pathlib import Path
import resource
import struct
import sys

import bpy

ROOT = Path(__file__).resolve().parents[2]
CREATURES = ROOT / "data/common/creatures"


def resident_kib():
    status = Path("/proc/self/status").read_text(encoding="utf-8").splitlines()
    return int(next(line for line in status if line.startswith("VmRSS:")).split()[1])


def load_model(row):
    path = ROOT / row["mesh"]
    with path.open("rb") as stream:
        _, _, vertices, indices, joints = struct.unpack("<5I", stream.read(20))
    textures = {}
    for key in ("albedo", "normal", "orm"):
        if key in row:
            with (ROOT / row[key]).open("rb") as stream:
                _, _, _, w, h, channels = struct.unpack("<4sHHIIB", stream.read(17))
                textures[key] = [w, h, channels]
    before = set(bpy.data.objects)
    bpy.ops.import_scene.gltf(filepath=str(path.with_suffix(".gltf")))
    objects = set(bpy.data.objects) - before
    rig, = (obj for obj in objects if obj.type == "ARMATURE")
    meshes = [obj for obj in objects if obj.type == "MESH"]
    return (rig, meshes), dict(vertices=vertices, triangles=indices // 3, joints=joints,
                                textures=textures, bones=[bone.name for bone in rig.data.bones])


def instance(source, index, row, pose):
    original, meshes = source
    link = bpy.context.collection.objects.link
    rig = original.copy()
    link(rig)
    rig.location = (4 * (index % 6), 4 * (index // 6), 0)
    x, y, z = row["scale"]
    size = pose["size"] / 1000
    rig.scale = (x * size, z * size * pose["trunk"] / 1000, y * size)
    for bone in rig.pose.bones:
        build = row.get("joints", {}).get(bone.name, {})
        width, length, depth = build.get("scale", [1, 1, 1])
        if bone.name == "head":
            head = pose["head"] / 1000
            width, length, depth = width * head, length * head, depth * head
        if bone.name.startswith("leg_"):
            width *= pose["legs"] / 1000
            depth *= pose["legs"] / 1000
        bone.scale = (width, length, depth)
    for mesh in meshes:
        copy = mesh.copy()
        link(copy)
        copy.parent = rig
        for modifier in copy.modifiers:
            if modifier.type == "ARMATURE":
                modifier.object = rig


def main(output):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    table = json.loads((CREATURES / "presentation.json").read_text(encoding="utf-8"))
    result = {"blender": bpy.app.version_string, "empty_rss_kib": resident_kib(), "models": {}}
    sources = {}
    for name, row in table["models"].items():
        sources[name], result["models"][name] = load_model(row)
    bpy.context.view_layer.update()
    result["loaded_rss_kib"] = resident_kib()
    herd = []
    for name, row in sorted(table["species"].items()):
        growth = json.loads((CREATURES / "species" / (name + ".json")).read_text(encoding="utf-8"))["growth"]
        for stage in ("young", "adult", "old"):
            instance(sources[row["model"]], len(herd), row, growth[stage])
            herd.append([name, stage, row["model"]])
    for frame in range(1, 31):
        bpy.context.scene.frame_set(frame)
        bpy.context.view_layer.update()
    result.update(herd=herd, frames=30, herd_rss_kib=resident_kib(),
                  peak_kib=resource.getrusage(resource.RUSAGE_SELF).ru_maxrss)
    output.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print("animals", len(herd), {k: v for k, v in result.items() if k != "herd"})


if __name__ == "__main__":
    main(Path(sys.argv[sys.argv.index("--") + 1]))
