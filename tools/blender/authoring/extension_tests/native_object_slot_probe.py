"""Qualify the single empty evaluated material slot through the static prefab worker."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys


HERE = Path(__file__).resolve().parent
EXTENSION = HERE.parent / "extension"
MATERIAL = "ObjectSlotLeaf"
MATERIAL_ID = "fixture.material.object_slot"


def check_binding(document):
    """A single subdivided quad must bind the object material on every triangle."""
    triangles = 0
    for mesh in document["meshes"]:
        for primitive in mesh["primitives"]:
            index = primitive.get("material")
            if type(index) is not int or not 0 <= index < len(document["materials"]):
                raise ValueError("missing primitive material")
            material = document["materials"][index]
            if (material.get("name") != MATERIAL or
                    material.get("extras", {}).get("luminumbra.material_id") != MATERIAL_ID):
                raise ValueError("wrong object-slot material")
            indices = primitive.get("indices")
            if type(indices) is not int or not 0 <= indices < len(document["accessors"]):
                raise ValueError("missing triangle indices")
            count = document["accessors"][indices]["count"]
            if primitive.get("mode", 4) != 4 or type(count) is not int or count <= 0 or count % 3:
                raise ValueError("expected indexed triangles")
            triangles += count // 3
    if triangles != 8:
        raise ValueError("expected eight triangles after subdivision")
    return triangles


def inspect_slot(bpy, asset, collection):
    obj, = collection.all_objects
    slot, = obj.material_slots
    if (slot.link != "OBJECT" or not slot.material or slot.material.name != MATERIAL or
            slot.material.get("luminumbra.material_id") != MATERIAL_ID or
            tuple(obj.data.materials) != (None,) or not obj.modifiers):
        raise ValueError("expected a modified mesh with only an object-linked material")
    with asset.static_mesh(obj, bpy.context.evaluated_depsgraph_get()) as (mesh, resolved):
        if tuple(mesh.materials) != (None,) or resolved != (slot.material,):
            raise ValueError("expected exactly one empty evaluated slot and object fallback")
    if asset.evaluated_static_materials(collection) != {slot.material}:
        raise ValueError("evaluated faces did not resolve the object material")
    return {"evaluated_materials": [None], "resolved": slot.material.name}


def export(bpy, project, request):
    from logic import atomic_json, read_json
    from native_evaluated_asset_probe import digest, glb

    snapshot = project / request["snapshot"]
    directory = snapshot.parent
    config = directory / "export-request.json"
    atomic_json(config, {**request, "project": str(project), "snapshot": str(snapshot)})
    env = os.environ.copy()
    for kind in ("RESOURCES", "CONFIG", "SCRIPTS", "DATAFILES", "EXTENSIONS"):
        path = directory / "user" / kind.lower()
        path.mkdir(parents=True)
        env["BLENDER_USER_" + kind] = str(path)
    temp = directory / "temp"
    temp.mkdir()
    env.update(TMPDIR=str(temp), TEMP=str(temp), TMP=str(temp), OMP_NUM_THREADS="2")
    # Blender executes scripts in order. Inspect the worker's loaded collection
    # immediately after the unmodified worker returns, in the same process.
    command = [bpy.app.binary_path, "--background", "--factory-startup", "--disable-autoexec",
               "--threads", "2", "--python-exit-code", "23", "--python",
               str(EXTENSION / "export_worker.py"), "--python", str(Path(__file__).resolve()),
               "--", str(config), "--inspect-loaded"]
    with (project / "worker.log").open("wb") as log:
        subprocess.run(command, env=env, stdout=log, stderr=subprocess.STDOUT,
                       timeout=180, check=True)
    receipt = read_json(directory / "export-receipt.json")
    output = directory / "asset.glb"
    if (receipt["asset_id"] != request["asset_id"] or not receipt["settings"]["export_apply"]
            or receipt["glb_sha256"] != digest(output)):
        raise ValueError("worker receipt does not match the applied asset")
    document, _ = glb(output)
    return {"worker": receipt, "loaded": read_json(directory / "loaded-slot.json"),
            "snapshot": request["snapshot"], "snapshot_sha256": digest(snapshot),
            "triangles": check_binding(document), "material_id": MATERIAL_ID}


def main():
    import bpy

    sys.path.insert(0, str(EXTENSION))
    sys.path.insert(0, str(HERE))
    import blender_asset as asset
    from logic import atomic_json
    from native_evaluated_asset_probe import digest, source_inputs

    argv = sys.argv[sys.argv.index("--") + 1:]
    if argv[-1:] == ["--inspect-loaded"]:
        import io_scene_gltf2

        facts = inspect_slot(bpy, asset, bpy.context.collection)
        exporter = Path(io_scene_gltf2.__file__).resolve().parent
        facts["exporter_files"] = len(list(exporter.rglob("*.py")))
        if facts["exporter_files"] != 126:
            raise RuntimeError("unexpected glTF exporter source count")
        atomic_json(Path(argv[0]).parent / "loaded-slot.json", facts)
        return
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, type=Path)
    project = parser.parse_args(argv).output.resolve()
    project.mkdir(parents=True, exist_ok=False)
    report = {"passed": False, "engine_rendered": False, "blender": bpy.app.version_string,
              "blender_build": bpy.app.build_hash.decode(), "platform": sys.platform}
    try:
        if bpy.app.version != (5, 2, 5) or bpy.app.build_hash != b"5f2fd03c4701":
            raise RuntimeError("expected the pinned Blender 5.2.5 LTS build")
        inputs = source_inputs()
        report.update(inputs=inputs, probe_sha256=digest(__file__),
                      blender_executable=bpy.app.binary_path)
        scene = bpy.context.scene
        collection = bpy.data.collections.new("ObjectSlot")
        collection["luminumbra.asset_id"] = "fixture.object_slot"
        scene.collection.children.link(collection)
        bpy.context.view_layer.active_layer_collection = next(
            layer for layer in bpy.context.view_layer.layer_collection.children
            if layer.collection == collection)
        bpy.ops.mesh.primitive_plane_add(size=1)
        obj = bpy.context.object
        obj["luminumbra.object_id"] = "fixture.object_slot.plane"
        bpy.ops.object.material_slot_add()
        material = bpy.data.materials.new(MATERIAL)
        material.use_nodes = True
        material["luminumbra.material_id"] = MATERIAL_ID
        obj.material_slots[0].link = "OBJECT"
        obj.material_slots[0].material = material
        modifier = obj.modifiers.new("Subdivide", "SUBSURF")
        modifier.levels = modifier.render_levels = 1
        bpy.context.view_layer.update()
        report["authored"] = inspect_slot(bpy, asset, collection)
        guard = project / "scene.json"
        atomic_json(guard, {"asset_id": collection["luminumbra.asset_id"], "revision": 1})
        request = asset.capture(scene, collection, project, 1, guard.name, digest(guard),
                                prefab=True)
        report.update(export(bpy, project, request))
        if inputs != source_inputs() or report["probe_sha256"] != digest(__file__):
            raise RuntimeError("probe inputs changed during export")
        report["passed"] = True
    except Exception as error:
        report["error"] = str(error)
        raise
    finally:
        (project / "receipt.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
