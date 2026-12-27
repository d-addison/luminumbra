"""Use the publisher's action reader and validate the extra item bindings."""

import io
import struct
from pathlib import Path
from types import SimpleNamespace

import numpy as np

import action_set
from item_geometry import MAX_KEYS, Pose, decode, displacement, identity, require, rotation, track
from item_limits import relative, sha
from item_profiles import clips, markers, versioned


class Snapshot:
    """Path interface for the publisher's readers, confined to measured bytes."""

    def __init__(self, files, path):
        self.files = files
        self.path = Path(path)

    @property
    def parent(self):
        return Snapshot(self.files, self.path.parent)

    def __truediv__(self, name):
        require(relative(name) and Path(name).name == name, "bad manifest basename")
        return Snapshot(self.files, self.path / name)

    def read_bytes(self):
        return self.files.read(self.path.as_posix())

    def stat(self):
        return SimpleNamespace(st_size=len(self.read_bytes()))

    def open(self, mode):
        require(mode == "rb", "expected read only")
        return io.BytesIO(self.read_bytes())


def decoded_tracks(scene, data):
    require(len(data) >= 16, "truncated LANM header")
    magic, version, count, duration = struct.unpack_from("<4sIIf", data)
    require(magic == b"LANM" and version in (2, 3) and 0 < count <= 2048 and
            np.isfinite(duration) and duration > 0,
            "bad LANM header")
    names = {identity(node): node for node in scene.nodes}
    require(len(names) == len(scene.nodes), "ambiguous joint identity")
    offset = 16
    result = {}
    total = morph_count = 0
    for _ in range(count):
        require(offset+20 <= len(data), "truncated LANM track")
        joint, target, n, size, mode = struct.unpack_from("<5I", data, offset)
        offset += 20
        total += n
        require(mode in (1, 2, 3) and 0 < n <= MAX_KEYS and total <= 500000,
                "LANM key or mode limit")
        if target == 3:
            morph_count += 1
            require(version == 3 and mode != 3 and joint in scene.morphs, "bad weights track")
            node, width = scene.morphs[joint]
            require(size == width, "wrong morph component count")
            key = node, "weights"
        else:
            require(target in (0, 1, 2) and size == (4 if target == 1 else 3),
                    "unsupported LANM track")
            key = names[joint], ("translation", "rotation", "scale")[target]
        require(key not in result, "duplicate LANM track")
        length = n*size*(3 if mode == 3 else 1)
        require(offset + 4*(length+n) <= len(data), "truncated LANM")
        times = np.frombuffer(data, "<f4", n, offset).astype(float)
        offset += 4*n
        values = np.frombuffer(data, "<f4", length, offset).astype(float).reshape(-1, size)
        offset += 4*length
        require(np.isfinite(times).all() and np.isfinite(values).all() and
                times[-1] <= duration+.00001, "invalid LANM keys")
        if target == 3:
            require(values.min() >= 0 and values.max() <= 1, "invalid morph weights")
        result[key] = track(times, values, ("", "STEP", "LINEAR", "CUBICSPLINE")[mode],
                            target == 1)
    require(morph_count == int(version == 3), "wrong weights track count")
    require(offset == len(data), "trailing LANM bytes")
    return result


def body_palette(check, scene, bound):
    # The body publisher extracts joint ancestors and runtime sockets. Props
    # and the item assembly are measured in the source scene separately.
    palette = set()
    roots = scene.body_joints(check.c["body_meshes"], effective=False) | set(bound)
    roots.update(p["node"] for p in check.c["probes"].values())
    for a in check.c["actions"].values():
        roots.update((a["grip"], a["contact"]))
    if "storage_frame" in check.c["carry"]:
        roots.add(check.c["carry"]["storage_frame"])
    for node in roots:
        while node is not None and node not in palette:
            palette.add(node)
            node = scene.parents[node]
    morph_nodes = {n for n, _ in scene.morphs.values() if n in check.c["body_meshes"]}
    return palette, morph_nodes


def compare_tracks(check, scene, pose, packed, palette, morph_nodes):
    """Rebuild the runtime pose with source item, helper and prop tracks intact."""
    combined = {}
    changed = False
    times = pose.frames / pose.rate
    for key in sorted(packed.keys() | pose.tracks.keys()):
        node, path = key
        if key not in packed and node not in palette and not (
                path == "weights" and node in morph_nodes):
            combined[key] = pose.tracks[key]
            continue
        default = scene.trs[node][path]
        other = packed.get(key)
        t = times
        if other is not None:
            combined[key] = other
            keys = other[0]
            t = np.union1d(t, keys[(keys >= t[0]) & (keys <= t[-1])])
            t = np.union1d(t, (t[1:]+t[:-1])/2)
        original = pose.tracks.get(key)
        a = original[1](t) if original else default
        b = other[1](t) if other else default
        diff = np.abs(a-b).max(axis=-1)
        if path == "rotation":
            diff = np.minimum(diff, np.abs(a+b).max(axis=-1))
        error = float(np.max(diff))
        changed |= error > 0 or (other is not None and
                                 (not original or not np.array_equal(other[0], original[0])))
        if error > .0002:
            check.fail("component error <= 0.0002", float(np.max(diff)), field=f"{node}.{path}",
                       part=node, cause="packed "+path, scope=check.c["inputs"]["manifest"])
    if changed:
        return Pose(scene, check.clip, pose.rate, pose.frames[0], pose.frames[-1], tracks=combined)
    return None


def rig_roles(doc):
    require(set(doc) == {"authority", "visual"} and set(doc["visual"]) == {"bindings"},
            "unknown companion field")
    rig = doc["authority"]
    require(set(rig) == {"roles", "chains", "sockets"}, "unexpected authority fields")
    roles = rig["roles"]
    require(0 < len(roles) <= 512, "role count limit")
    parents = []
    for i, role in enumerate(roles):
        require(set(role) <= {"id", "parent", "virtual"} and action_set.identifier(role["id"]),
                "invalid semantic role")
        parent = role["parent"]
        require(type(parent) is int and (parent == -1 if not i else 0 <= parent < i),
                "invalid role hierarchy")
        parents.append(parent)
    require(len(set(r["id"] for r in roles)) == len(roles), "duplicate role")
    bound = set()
    for b in doc["visual"]["bindings"]:
        require(set(b) <= {"role", "node", "joint"} and type(b["role"]) is int and
                0 <= b["role"] < len(roles), "invalid visual binding")
        bound.add(b["role"])
    excluded = {0}
    feet = set()
    for chain in rig["chains"]:
        require(set(chain) <= {"id", "roles", "support"} and type(chain["support"]) is bool
                and all(type(i) is int and 0 <= i < len(roles) for i in chain["roles"]),
                "invalid support chain")
        if chain["support"]:
            require(chain["roles"], "empty support chain")
            for i in chain["roles"]:
                feet.add(i)
                while i >= 0:
                    excluded.add(i)
                    i = parents[i]
    for i, parent in enumerate(parents):
        if parent in feet:
            feet.add(i)
    sockets = {}
    socket_ids = set()
    for socket in rig["sockets"]:
        require(set(socket) <= {"id", "kind", "role", "node", "offset_m", "rotation"} and
                type(socket["role"]) is int and 0 <= socket["role"] < len(roles) and
                socket["id"] not in socket_ids, "invalid socket record")
        socket_ids.add(socket["id"])
        if socket["role"] in bound:
            sockets[socket["id"]] = socket
    return roles, sockets, {roles[i]["id"] for i in bound - excluded - feet}


def socket_rest(scene, key, anchor):
    """Compose the named socket's bind pose up to an explicit parent joint."""
    local = scene.trs[key]
    offset, orientation = local["translation"], local["rotation"]
    parent = scene.parents[key]
    while key != anchor and parent != anchor:
        require(parent is not None, "action socket outside its anchor")
        local = scene.trs[parent]
        q = local["rotation"]
        offset = rotation(q) @ (local["scale"]*offset) + local["translation"]
        # Compose XYZW quaternions in parent-to-child order.
        a, b = q[:3], orientation[:3]
        orientation = np.r_[q[3]*b + orientation[3]*a + np.cross(a, b),
                            q[3]*orientation[3] - a @ b]
        parent = scene.parents[parent]
    return offset, orientation


def companion_nodes(check, doc, scene, sockets, used):
    """Resolve visual targets and check socket-local rest transforms."""
    from item_geometry import vector

    targets = set()
    role_nodes = {}
    for binding in doc["visual"]["bindings"]:
        for field in ("node", "joint"):
            if field not in binding:
                continue
            value = binding[field]
            if type(value) is int:
                if field == "node":
                    value = scene.names[value]
                else:
                    value = next((n for n in scene.nodes if identity(n) == value), None)
            require(value in scene.nodes and not scene.ancestor(value, check.item),
                    "unresolved companion target")
            targets.add(value)
            role_nodes.setdefault(binding["role"], set()).add(value)
    for key, socket in sockets.items():
        check.field = "authority.sockets."+key
        # An unused virtual socket can be an offset on a role or an explicit
        # joint. Its offset is not the joint's own local translation.
        node = socket.get("node", key if key in scene.nodes else None)
        if type(node) is int:
            node = scene.names[node]
        parents = role_nodes.get(socket["role"])
        if "node" in socket or node is not None:
            require(node in scene.nodes and not scene.ancestor(node, check.item),
                    "unresolved socket node")
            require(not parents or any(scene.ancestor(node, n) for n in parents),
                    "socket outside bound role")
            targets.add(node)
        if key in used:
            require(key in scene.nodes and not scene.ancestor(key, check.item),
                    "unresolved body socket")
            targets.add(key)
        rest = socket_rest(scene, key, node) if key in used or node == key else None
        for field, width in (("offset_m", 3), ("rotation", 4)):
            if field in socket:
                expected = vector(socket[field], width)
                if width == 4:
                    require(abs(expected @ expected - 1) <= .001, "non-unit socket rotation")
                if rest is None:
                    continue
                actual = rest[0] if width == 3 else rest[1]
                if width == 4 and expected @ actual < 0:
                    actual = -actual
                if not np.allclose(expected, actual, atol=1e-6, rtol=0):
                    check.fail(expected.tolist(), actual.tolist(), field=check.field+"."+field)
    return targets, role_nodes


def required_mask(c, action, row, roles, role_nodes, scene):
    """An unlisted child inherits the nearest masked role, including a zero default."""
    if row["variant"] != "upper":
        return
    weights = []
    for role in roles:
        parent = role["parent"]
        default = weights[parent] if parent >= 0 else 0
        weights.append(row["mask"].get(role["id"], default))
    bound = {n: i for i, nodes in role_nodes.items() for n in nodes}
    probes = {h["probe"] for h in action["holds"]}
    for step in action["steps"]:
        if "control" in step:
            probes.add(c["controls"][step["control"]]["probe"])
        if "touch" in step:
            probes.add(step["touch"]["probe"])
    for name in sorted(probes):
        node = c["probes"][name]["node"]
        while node is not None and node not in bound:
            node = scene.parents[node]
        require(node is not None and weights[bound[node]] == 1,
                "upper mask must fully drive "+name)


def validate_manifest(check, document):
    c = check.c
    filename = c["inputs"]["manifest"]
    check.focus(filename, "$")
    path = Snapshot(check.files, filename)
    manifest = decode(path.read_bytes())
    require(set(manifest) == {"schema", "mesh", "companion", "clips"} and
            versioned(manifest["schema"], "body_rig.manifest.v2"), "invalid kit manifest")
    require(document["manifest_sha256"] == sha(path.read_bytes()), "stale action generation")
    directory = path.parent
    seen = set()
    require(isinstance(manifest["clips"], list) and 0 < len(manifest["clips"]) <= 512,
            "manifest clip count limit")
    for entry in [manifest["mesh"], manifest["companion"], *manifest["clips"]]:
        require(set(entry) == {"file", "bytes", "sha256"} and type(entry["bytes"]) is int and
                entry["bytes"] > 0 and entry["file"] not in seen, "invalid kit file entry")
        child = directory / entry["file"]
        check.focus(child.path.as_posix(), "sha256", "publication")
        seen.add(entry["file"])
        action_set.listed(directory, entry)
        check.focus(filename, "$")
    companion = directory / manifest["companion"]["file"]
    check.focus(companion.path.as_posix(), "authority")
    doc = decode(companion.read_bytes())
    rig = rig_roles(doc)
    scene = check.scene("actor")
    check.focus(companion.path.as_posix(), "visual.bindings")
    used = {row[k] for row in document["entries"] for k in ("grip", "contact")}
    bound, role_nodes = companion_nodes(check, doc, scene, rig[1], used)
    stem = Path(manifest["mesh"]["file"]).stem + "."
    names = [entry["file"] for entry in manifest["clips"]]
    expected = set(c["body_clips"]) | {clip for _, _, _, clip in clips(c)}
    check.equal(sorted(stem+n+".lanim" for n in expected), sorted(names),
                field="clips", file=filename)
    palette, morphs = body_palette(check, scene, bound)
    packed = {}
    actions = {clip for _, _, _, clip in clips(c)}
    for name in names:
        child = directory / name
        check.focus(child.path.as_posix(), "tracks", "publication")
        tracks = decoded_tracks(scene, child.read_bytes())
        require(all(node in (morphs if path == "weights" else palette)
                    for node, path in tracks), "LANM track outside body palette")
        clip = name[len(stem):-len(".lanim")]
        if clip in actions:
            packed[clip] = tracks
    return directory, stem, rig, role_nodes, packed, palette, morphs


def pivot_frame(check, pose, part, active, frame):
    """Lift to the nearest parent pivot, or to item space for a root pivot."""
    point = np.array(part["pivot_m"], dtype=float)
    axis = np.array(part["axis"], dtype=float)
    axis /= np.linalg.norm(axis)
    prefix = check.item+"."
    pivots = {prefix+check.c["parts"][name]["node"]: name for name in active}
    parent = None
    ancestor = pose.scene.parents[prefix+part["node"]]
    at = np.searchsorted(pose.frames, frame)
    while ancestor != check.item:
        require(ancestor is not None, "detached pivot")
        if ancestor in pivots:
            parent = pivots[ancestor]
            break
        r = rotation(pose.get(ancestor, "rotation")[at])
        point = r @ point + pose.get(ancestor, "translation")[at]
        axis = r @ axis
        ancestor = pose.scene.parents[ancestor]
    return parent, point, axis


def pivots(check, pose, row, a):
    parts = check.c["parts"]
    active = {key for s in a["steps"] for key in s.get("moves", {})
              if parts[key]["motion"] == "turn"}
    for key in sorted(active):
        visited = {key}
        parent = parts[key]["parent"]
        while parent:
            require(parent not in visited, "pivot cycle")
            if parts[parent]["motion"] != "turn":
                break
            visited.add(parent)
            active.add(parent)
            parent = parts[parent]["parent"]
    base = check.field
    check.names(active, [p["id"] for p in row["pivots"]], field=base+".pivots")
    for p in row["pivots"]:
        name = p["id"]
        if name not in parts:
            continue
        part = parts[name]
        field = base+".pivots."+name
        check.focus(check.c["inputs"]["actions"], field, check.action)
        try:
            frame = next((s["window"][0] for s in a["steps"] if name in s.get("moves", {})),
                         a["steps"][0]["window"][0])
            parent, point, axis = pivot_frame(check, pose, part, active, frame)
            check.equal(parent, p["parent"], field=field+".parent")
            require(np.allclose(p["axis"], axis, atol=.00001) and
                    np.allclose(p["point_m"], point, atol=.00005), "wrong pivot geometry")
            require(p["keys"], "missing pivot keys")
            frames, angles = np.transpose(p["keys"])
            lo, hi = part["range"]
            require(angles.min() >= lo-.05 and angles.max() <= hi+.05, "pivot outside limits")
            expected = np.interp(pose.frames, frames, angles)
            initial = a.get("pose", {}).get(name, part["rest"])
            actual = displacement(pose, check.item+"."+part["node"], part, initial)
            diff = float(np.max(abs(actual-expected)))
            if diff > .05:
                check.fail("angle error <= 0.05 deg", diff, field=field+".keys")
        except check.errors as exc:
            check.error(exc)


def legacy(check):
    c = check.c
    if "legacy" not in c["inputs"]:
        return
    d = check.document("legacy")
    check.equal(c["legacy_sha256"], check.files.hashes[c["inputs"]["legacy"]],
                field="legacy_sha256", file=check.name)
    require(set(d) <= {"fps", "frames", "basis", "transition", "camera", "service", "clips"}
            and isinstance(d["clips"], list) and len(d["clips"]) <= 512, "invalid legacy log")
    fields = {"loop", "loose", "lower_body", "lit", "view_lag", "events", "links_to",
              "clip", "profiles", "hands", "frames", "layer", "sound", "link_windows",
              "interrupt_windows", "parts", "unlit", "length_s", "hits", "style"}
    by_clip = {clip: (name, c["actions"][name]) for name, _, _, clip in clips(c)}
    expected_clips = set(c.get("legacy_clips", by_clip))
    require(expected_clips and expected_clips <= by_clip.keys(), "invalid legacy coverage")
    listed = [row["clip"] for row in d["clips"]]
    require(len(set(listed)) == len(listed) and expected_clips <= set(listed),
            "missing or duplicate legacy clips")
    for row in d["clips"]:
        require(set(row) <= fields and all(set(e) <= {"kind", "frame", "cue"}
                for e in row["events"]), "unknown legacy field")
        clip = row["clip"]
        if clip not in by_clip:
            continue
        name, a = by_clip[clip]
        field = "clips."+clip
        check.focus(c["inputs"]["legacy"], field, name)
        check.action, check.clip = name, clip
        hands = a["required_hands"]
        all_hands = {probe["hand"] for probe in c["probes"].values()}
        expected = hands[0] if len(hands) == 1 else hands
        if row["hands"] == "both" and len(hands) == 2 and set(hands) == all_hands:
            expected = "both"  # old two-hand log convention
        check.equal(expected, row["hands"], field=field+".hands")
        if a["cell"] == "powered" and row["parts"].get("cell") in ("removed", "empty"):
            stroke = next((s for s in a["steps"] if "ignite" in s and
                           "control" in c["ignition"][s["ignite"]]), None)
            label = ".ignition.cell" if stroke else ".parts.cell"
            step = name+"."+stroke["id"] if stroke else name
            check.fail("powered", row["parts"]["cell"], field=field+label, step=step)
        events = []
        for s in a["steps"]:
            frame = s["window"][0]
            for kind in s.get("markers", []):
                if kind == "sound":
                    events.extend(dict(frame=frame, kind=kind, cue=e) for e in s["start"]
                                  if c["effects"][e]["kind"] == "sound")
                else:
                    events.append(dict(frame=frame, kind=kind))
        initial = any(c["effects"][e].get("flame") for e in c["states"][a["initial"]])
        actual = []
        for event in row["events"]:
            if event == {"frame": 0, "kind": "lit"} and initial:
                continue
            if event["kind"] in ("lit", "unlit"):
                event = dict(event, kind="flame")
            actual.append(event)
        check.equal(events, actual, field=field+".events")


def action_set_rule(check):
    from item_rules import contacts, holds, motion, props

    c = check.c
    try:
        legacy(check)
    except check.errors as exc:
        check.error(exc)
    check.clip = check.action = ""
    document = check.document("actions")
    require("manifest" in c["inputs"], "compiled manifest required for action admission")
    require(set(document) == {"schema", "entries", "manifest_sha256"} and
            versioned(document["schema"], "actions.v1") and isinstance(document["entries"], list)
            and 0 < len(document["entries"]) <= 256, "invalid action document")
    source = check.document("actions_source")
    if source != {k: v for k, v in document.items() if k != "manifest_sha256"}:
        check.fail("source matches published actions", "action metadata changed", field="entries")
    publication = validate_manifest(check, document)
    directory, stem, (roles, sockets, allowed), role_nodes, packed, palette, morphs = publication
    scene = check.scene("actor")
    families = {}
    rows = {}
    for index, row in enumerate(document["entries"]):
        check.focus(c["inputs"]["actions"], f"entries[{index}]")
        require(set(row) == action_set.FIELDS and action_set.identifier(row["item"])
                and action_set.identifier(row["action"]) and row["style"] in action_set.STYLES
                and row["variant"] in action_set.VARIANTS, "unexpected action fields or family")
        action_set.timeline(row, directory / (stem+row["clip"]+".lanim"))
        action_set.curves(row)
        grip = sockets[row["grip"]]
        require(grip["kind"] == "grip" and row["contact"] in sockets, "invalid action socket")
        if row["variant"] == "upper":
            mask = row["mask"]
            require(isinstance(mask, dict) and set(mask) <= allowed and
                    mask.get(roles[grip["role"]]["id"]) == 1 and
                    all(action_set.scalar(w) and 0 < w <= 1 for w in mask.values()),
                    "invalid role mask")
        else:
            require(row["mask"] == "full", "invalid full mask")
        family = families.setdefault((row["item"], row["action"]), {})
        variant = row["style"], row["variant"]
        require(variant not in family, "duplicate action variant")
        if family:
            first = next(iter(family.values()))
            require(all(row[k] == first[k] for k in ("rate", "first", "last", "markers", "grip",
                                                     "contact", "pivots")), "variant disagreement")
        family[variant] = row
        if row["item"] != check.item:
            require(row["clip"] in c["body_clips"] and row["clip"] in scene.animations,
                    "undeclared foreign action clip")
            continue
        key = row["action"], row["style"], row["variant"]
        require(key not in rows, "duplicate variant")
        rows[key] = row
    for family in families.values():
        require(len(family) == 4 and family["realistic", "upper"]["mask"] ==
                family["animated", "upper"]["mask"], "incomplete or inconsistent action family")
    expected = {(name, style, variant): clip for name, style, variant, clip in clips(c)}
    check.names(expected, rows, field="entries")
    masks, pivot_rows, hits = {}, {}, {}
    for key, clip in expected.items():
        if key not in rows:
            continue
        name, style, variant = key
        check.action, check.clip = name, clip
        a = c["actions"][name]
        field = "entries."+".".join(key)
        check.focus(c["inputs"]["actions"], field, name)
        try:
            row = rows[key]
            first, last = a["steps"][0]["window"][0], a["steps"][-1]["window"][1]
            for k, value in (("clip", clip), ("first", first), ("last", last), ("rate", a["rate"]),
                             ("grip", a["grip"]), ("contact", a["contact"]),
                             ("markers", markers(a))):
                check.equal(value, row[k], field=field+"."+k)
            require(len(row["markers"]) <= 32, "too many markers")
            for socket in (a["grip"], a["contact"]):
                require(socket in scene.nodes, "unbound actor socket")
                require(not scene.ancestor(socket, check.item), "item node used as a body socket")
            mask = row["mask"]
            required_mask(c, a, row, roles, role_nodes, scene)
            check.equal(masks.setdefault((name, variant), mask), mask, field=field+".mask")
            check.equal(pivot_rows.setdefault(name, row["pivots"]), row["pivots"],
                        field=field+".pivots")
            pose = Pose(scene, clip, a["rate"], first, last)
            pivots(check, pose, row, a)
            for m in row["markers"]:
                if m["kind"] == "hit":
                    for socket in (a["grip"], a["contact"]):
                        at_hit = pose.world(socket)[pose.frames == m["frame"]]
                        hit_key = name, variant, m["frame"], socket
                        require(len(at_hit) and np.allclose(
                            hits.setdefault(hit_key, at_hit), at_hit, atol=.0002),
                            "style hit frames disagree")
            path = directory / (stem+clip+".lanim")
            check.focus(path.path.as_posix(), "tracks", name)
            runtime = compare_tracks(check, scene, pose, packed[clip], palette, morphs)
            if runtime is not None:
                for measure in (contacts, holds, motion, props):
                    check.focus(path.path.as_posix(), "tracks", name)
                    measure(check, runtime, a, clip, check.item+".")
        except check.errors as exc:
            check.error(exc)
