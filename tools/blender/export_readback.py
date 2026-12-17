"""Derive the v1 receipt projection from a profile-validated GLB."""

from __future__ import annotations

import math
from pathlib import Path

from authoring.service.luminumbra_author.contracts import canonical, digest, parse_json
from validate_glb import GlbError, Validator, parse_glb_bytes


# Producer sockets are named socket_<name> or, in the parts library, socket/<asset>/<name>.
SOCKET_PREFIXES = ("socket_", "socket/")


def is_socket(name):
    return name.lower().startswith(SOCKET_PREFIXES)


def lod_skin(skin, level):
    """Narrow a receipt skin to one LOD's weights digest, the form a single GLB readback yields.

    The receipt carries one weights digest per LOD output, in increasing LOD order, because
    decimated LODs have different vertices and weights. Joint count and max influences are shared.
    """
    if not skin:
        return skin
    digests = skin["weights_sha256"]
    one = digests[level] if type(level) is int and 0 <= level < len(digests) else None
    return {**skin, "weights_sha256": one}


def _index(index, rows, label):
    if type(index) is not int or not 0 <= index < len(rows):
        raise GlbError(f"invalid {label} index {index}")
    return index


def _nodes(document):
    raw = document["nodes"]
    parents = {}
    nodes = []
    for i, node in enumerate(raw):
        if "matrix" in node:
            raise GlbError(f"nodes[{i}]: v1 requires local TRS")
        for child in node.get("children", []):
            _index(child, raw, "child")
            if child in parents or child == i:
                raise GlbError(f"nodes[{child}]: invalid parent")
            parents[child] = i
        nodes.append({"name": node["name"], "translation": node.get("translation", [0, 0, 0]),
                      "rotation": node.get("rotation", [0, 0, 0, 1]), "scale": node.get("scale", [1, 1, 1])})
    def ancestors(index):
        chain = []
        seen = {index}
        while index in parents:
            index = parents[index]
            if index in seen:
                raise GlbError("cycle in node hierarchy")
            seen.add(index)
            chain.append(nodes[index])
        return chain

    sockets, frames = [], []
    for i, node in enumerate(nodes):
        if is_socket(node["name"]):
            chain = ancestors(i)
            sockets.append({"name": node["name"], "parent": chain[0]["name"] if chain else None,
                            "translation": node["translation"], "rotation": node["rotation"]})
            frames.append({"ancestors": chain, "scale": node["scale"]})
    return nodes, sockets, frames, parents


def _skin(validator):
    skins = validator.document.get("skins")
    if not skins:
        return None
    weights = []
    maximum = 0
    for _, _, primitive in validator.mesh_primitives:
        attributes = primitive["attributes"]
        joints = validator.read_accessor(attributes["JOINTS_0"])
        lanes = validator.read_accessor(attributes["WEIGHTS_0"])
        weights.append(list(zip(joints, lanes, strict=True)))
        for row in lanes:
            maximum = max(maximum, sum(value > 0 for value in row))
    return {"joints": len(skins[0]["joints"]), "max_influences": maximum,
            "weights_sha256": digest(canonical(weights))}


def _samples(validator, index, kind):
    rows = validator.read_accessor(index)
    accessor = validator.document["accessors"][index]
    if (not rows or accessor["type"] != kind or accessor["componentType"] != 5126
            or accessor.get("normalized") or any(not math.isfinite(v) for row in rows for v in row)):
        raise GlbError(f"clips: expected finite float {kind} samples at accessor {index}")
    return rows


def _clip(validator, animation):
    nodes = validator.document["nodes"]
    samplers = animation["samplers"]
    channels = []
    timeline = set()
    for channel in animation["channels"]:
        target = channel["target"]
        node = nodes[_index(target["node"], nodes, "target")]
        path = target["path"]
        sampler = samplers[_index(channel["sampler"], samplers, "sampler")]
        interpolation = sampler.get("interpolation", "LINEAR")
        times = [t for t, in _samples(validator, sampler["input"], "SCALAR")]
        keys = _samples(validator, sampler["output"], "VEC4" if path == "rotation" else "VEC3")
        if (interpolation not in ("STEP", "LINEAR", "CUBICSPLINE")
                or len(keys) != len(times) * (3 if interpolation == "CUBICSPLINE" else 1)
                or times[0] < 0 or any(a >= b for a, b in zip(times, times[1:]))):
            raise GlbError(f"clips: invalid sampler for {node['name']}.{path}")
        channels.append([node["name"], path, interpolation, times, keys])
        timeline.update(times)

    # glTF carries seconds, not source FPS. Require a recoverable baked frame grid.
    frames = sorted(timeline)
    if len(frames) < 2:
        raise GlbError(f"clips: cannot establish fps for {animation['name']}")
    fps = (len(frames) - 1) / (frames[-1] - frames[0])
    if any(not math.isclose(t, frames[0] + i / fps, rel_tol=1e-6, abs_tol=1e-7)
           for i, t in enumerate(frames)):
        raise GlbError(f"clips: nonuniform baked frames for {animation['name']}")
    return {"name": animation["name"], "frames": len(frames), "fps": fps,
            "channels_sha256": digest(canonical(channels))}


def readback(path: Path, data: bytes) -> tuple[dict, dict]:
    """Return receipt fields and the bindings needed to interpret them across builds."""
    document, binary = parse_glb_bytes(data, json_loader=parse_json)
    validator = Validator(path, document, binary)
    validator.validate()
    if validator.findings:
        first = validator.findings[0]
        raise GlbError(f"{first['rule_id']}: {first['message']}")
    nodes, sockets, frames, parents = _nodes(document)
    summary, materials = mesh_summary(validator)
    bindings = {"sockets": frames, "materials": materials}
    if document.get("skins"):
        skin = document["skins"][0]
        inverse = skin.get("inverseBindMatrices")
        bindings["skin"] = {
            "joints": [dict(nodes[i], parent=nodes[parents[i]]["name"] if i in parents else None)
                       for i in skin["joints"]],
            "inverse_bind_sha256": (digest(canonical(validator.read_accessor(inverse)))
                                    if inverse is not None else None),
        }
    return {"nodes": nodes, "sockets": sockets, **summary}, bindings


def mesh_summary(validator: Validator, *, instances=None) -> tuple[dict, list]:
    """Decode shared receipt fields independently of the transform convention."""
    document = validator.document
    materials = document.get("materials", [])
    bindings = []
    triangles = 0
    for mesh, _, primitive in validator.mesh_primitives:
        material = None
        if "material" in primitive:
            material = materials[_index(primitive["material"], materials, "material")]["name"]
        bindings.append(material)
        count = len(validator.read_accessor(primitive["indices"]))
        if count == 0 or count % 3:
            raise GlbError("expected a positive multiple of three indices")
        triangles += (count // 3) * (1 if instances is None else instances[mesh])
    names = [m["name"] for m in materials]
    if set(names) != set(bindings) - {None}:
        raise GlbError("materials: unbound material")
    clips = [_clip(validator, animation) for animation in document.get("animations", [])]
    return {"materials": names, "triangles": triangles,
            "skin": _skin(validator), "clips": clips or None}, bindings
