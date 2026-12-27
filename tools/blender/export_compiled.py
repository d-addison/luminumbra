"""World-space and compiled placement checks for producer qualification."""

from __future__ import annotations

from collections import Counter
import math
from pathlib import Path
import struct
import subprocess
import tempfile

from authoring.service.luminumbra_author.contracts import MAX_OUTPUT, digest, read_bounded
from authoring.service.luminumbra_author.formats import mesh_info
from authoring.service.luminumbra_author.prefab import encode_glb
from export_readback import is_socket
from fixtures.make_fixtures import GlbBuilder
from kit_geometry import IDENTITY, f32, matrix, mul, scene


def close(a, b, abs_tol=1e-6):
    # Allow the final float32 store even at larger world coordinates.
    return all(math.isclose(x, y, abs_tol=abs_tol, rel_tol=2e-7) for x, y in zip(a, b, strict=True))


# A receipt records world transforms the producer composed from Blender's double precision
# matrices. The GLB stores float32 locals, and composing a skeleton 6 to 9 bones deep drifts
# from the claim by up to 1.4e-5 on the delivered rig. Allow 5e-5, about 20 times below the
# 1 mm socket bar. Compiled readbacks compare GLB-derived values and keep the tight bound.
CLAIM_TOLERANCE = 5e-5


def check_placements(document, receipt):
    """Compare world matrices, including the complete ancestry of each socket."""
    parents, world = scene(document)
    nodes = document["nodes"]
    claims = {node["name"]: node for node in receipt["nodes"]}
    names = {node["name"] for node in nodes}
    if len(names) != len(nodes) or len(world) != len(nodes) or names != claims.keys():
        raise ValueError(f"nodes: expected unique selected scene nodes, difference {sorted(names ^ claims.keys())}")
    sockets = {s["name"]: s for s in receipt["sockets"]}
    expected = {name for name in names if is_socket(name)}
    if expected != sockets.keys():
        raise ValueError(f"sockets: name difference {sorted(expected ^ sockets.keys())}")
    for i, node in enumerate(nodes):
        name = node["name"]
        claim = claims[name]
        if not close(matrix(claim), world[i], CLAIM_TOLERANCE):
            raise ValueError(f"nodes.{name}: world translation, rotation or scale differs")
        if name in sockets:
            socket = sockets[name]
            parent = nodes[parents[i]]["name"] if i in parents else None
            if parent != socket["parent"]:
                raise ValueError(f"sockets.{name}.parent: expected {parent}, got {socket['parent']}")
            if not close(matrix(dict(socket, scale=claim["scale"])), world[i], CLAIM_TOLERANCE):
                raise ValueError(f"sockets.{name}: world translation or rotation differs")
    return parents, world


def placement_probe(document):
    """LMSH flattens pivots. Attach an origin and three basis points to each original node.

    Mesh optimization may merge or reorder vertices. UVs carry (node index, point index)
    so that even coincident empty nodes remain independently observable after compiling.
    """
    builder = GlbBuilder()
    position = builder.accessor("f", [0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1], "VEC3", 5126, count=4)
    normal = builder.accessor("f", [0, 0, 1] * 4, "VEC3", 5126, count=4)
    indices = builder.accessor("H", [0, 1, 2, 0, 2, 3], "SCALAR", 5123, count=6)
    nodes, meshes = [], []
    for i, original in enumerate(document["nodes"]):
        node = {k: original[k] for k in ("name", "children", "translation", "rotation", "scale", "matrix")
                if k in original}
        nodes.append(dict(node, mesh=i))
        uv = builder.accessor("f", [i, 0, i, 1, i, 2, i, 3], "VEC2", 5126, count=4)
        attrs = {"POSITION": position, "NORMAL": normal, "TEXCOORD_0": uv}
        meshes.append({"primitives": [{"attributes": attrs, "indices": indices}]})
    probe = {k: document[k] for k in ("scene", "scenes") if k in document}
    probe.update(asset={"version": "2.0"}, nodes=nodes, meshes=meshes,
                 buffers=[{"byteLength": len(builder.binary)}],
                 bufferViews=builder.views, accessors=builder.accessors)
    return encode_glb(probe, bytes(builder.binary))


def check_probe(data, document, receipt):
    info = mesh_info(data)
    nodes = document["nodes"]
    if info["format"] != "LMSH" or info["vertices"] != 4 * len(nodes):
        raise ValueError("compiled placement probe lost nodes")
    points = {}
    for i in range(info["vertices"]):
        x, y, z, node, axis = struct.unpack_from("<3f12x2f", data, 28 + i * 32)
        points[node, axis] = (x, y, z)
    claims = {row["name"]: matrix(row) for row in receipt["nodes"]}
    for index, node in enumerate(nodes):
        m = claims[node["name"]]
        for point in range(4):
            expected = [m[12+r] + (m[(point-1)*4+r] if point else 0) for r in range(3)]
            if (index, point) not in points or not close(points[index, point], expected, CLAIM_TOLERANCE):
                raise ValueError(f"compiled placement differs for {node['name']} at basis point {point}")


def static_world(parent, local):
    # CollectStaticInstances multiplies and accumulates in float. StaticTransform::Apply
    # then evaluates each vertex in double before one final float store.
    result = []
    for col in range(0, 16, 4):
        for row in range(4):
            value = 0.0
            for k in range(4):
                value = f32(value + f32(parent[k * 4 + row] * local[col + k]))
            result.append(value)
    return result


def check_vertices(data, info, validator, parents, order):
    """Match every indexed position, preserving multiplicity across optimizer reorderings."""
    skinned = info["format"] == "LMS2"
    header, stride = (36, 40) if skinned else (28, 32)
    offset = header + info["vertices"] * stride
    indices = memoryview(data)[offset:offset + info["triangles"] * 12]
    actual = Counter(struct.unpack_from("<3f", data, header + i * stride)
                     for i, in struct.iter_unpack("<I", indices))
    doc = validator.document
    worlds = {}
    for i in order:
        node = doc["nodes"][i]
        # LMS2 keeps source-space vertices. Its joint palette carries placement.
        m = IDENTITY if skinned else static_world(worlds.get(parents.get(i), IDENTITY),
                                                 matrix(node, single=True))
        worlds[i] = m
        if "mesh" not in node:
            continue
        for primitive in doc["meshes"][node["mesh"]]["primitives"]:
            vertices = validator.read_accessor(primitive["attributes"]["POSITION"])
            for index, in validator.read_accessor(primitive["indices"]):
                x, y, z = vertices[index]
                position = tuple(f32(m[12+r] + m[r]*x + m[4+r]*y + m[8+r]*z) for r in range(3))
                if actual[position] <= 0:
                    raise ValueError(f"compiled vertex placement differs for {node['name']}")
                actual[position] -= 1
    if any(actual.values()):
        raise ValueError("compiled mesh has unexpected indexed positions")


def joint_hash(name):
    value = 2166136261
    for byte in name.encode("utf-8"):
        value = ((value ^ byte) * 16777619) & 0xffffffff
    return value


def check_joints(data, info, document, parents, world):
    required = {}
    for index in document["skins"][0]["joints"]:
        while index is not None:
            required[joint_hash(document["nodes"][index]["name"])] = index
            index = parents.get(index)
    if sorted(required) != info["joint_ids"]:
        raise ValueError("compiled joint identities differ")
    poses, indices = [], []
    for i in range(info["joints"]):
        key, parent, *trs = struct.unpack_from("<Ii64x10f", data, (i - info["joints"]) * 112)
        node = required[key]
        local = matrix({"translation": trs[:3], "rotation": trs[3:7], "scale": trs[7:]})
        pose = local if parent == -1 else mul(poses[parent], local)
        if (None if parent == -1 else indices[parent]) != parents.get(node) or not close(pose, world[node]):
            raise ValueError(f"compiled joint placement differs for {document['nodes'][node]['name']}")
        indices.append(node)
        poses.append(pose)


def compile_mesh(directory, processor, stem, source):
    glb = directory / f"{stem}.glb"
    mesh = directory / f"{stem}.lmesh"
    glb.write_bytes(source)
    try:
        result = subprocess.run([processor, glb, mesh], capture_output=True, check=False)
    except OSError as error:
        raise ValueError(f"failed to run {processor}: {error}") from error
    if result.returncode:
        detail = result.stderr.decode("utf-8", errors="replace").strip()
        raise ValueError(f"asset_processor {stem} exited {result.returncode}: {detail}")
    return read_bounded(mesh, MAX_OUTPUT)


def compile_lod0(root, processor, data, validator, receipt, parents, world, *, compiled_cache=None):
    doc = validator.document
    with tempfile.TemporaryDirectory(dir=root) as scratch:
        directory = Path(scratch)
        if compiled_cache is not None:
            mesh_key = ("lod0", digest(data))
            mesh = compiled_cache.get(mesh_key)
            if mesh is None:
                mesh = compile_mesh(directory, processor, "lod0", data)
                compiled_cache[mesh_key] = mesh
        else:
            mesh = compile_mesh(directory, processor, "lod0", data)
        info = mesh_info(mesh)
        static_formats = ("LMSH", "LMS3", "LMS4", "LMS5", "LMS6")
        if info["format"] not in (("LMS2",) if receipt["skin"] else static_formats):
            raise ValueError("compiled mesh profile differs")
        if info["triangles"] != receipt["lods"][0]["triangles"]:
            raise ValueError(f"compiled triangle count differs: {info['triangles']}")
        check_vertices(mesh, info, validator, parents, world)
        if receipt["skin"]:
            check_joints(mesh, info, doc, parents, world)
        probe_source = placement_probe(doc)
        if compiled_cache is not None:
            probe_key = ("placements", digest(probe_source))
            probe = compiled_cache.get(probe_key)
            if probe is None:
                probe = compile_mesh(directory, processor, "placements", probe_source)
                compiled_cache[probe_key] = probe
        else:
            probe = compile_mesh(directory, processor, "placements", probe_source)
        check_probe(probe, doc, receipt)
        return {**info, "sha256": digest(mesh), "nodes": len(world), "sockets": len(receipt["sockets"])}
