"""Semantic joins for luminumbra.prop_rig.v1, shared by both offline importers."""

from __future__ import annotations

from decimal import Decimal
from fractions import Fraction
import math

from kit_contract import (
    canonical, detail_budget, digest, fields, identifier, integer, inventory, number, require,
    valid_deviation,
)
from kit_geometry import IDENTITY, matrix, mul, vector


def keyed(rows, key="id"):
    require(isinstance(rows, list), "rig.rows")
    result = {}
    for row in rows:
        name = identifier(row[key])
        require(name not in result, "rig.duplicate", id=name)
        result[name] = row
    return result


def frame(row):
    fields(row, "translation rotation")
    return matrix(row)


def near(a, b):
    return all(abs(x - y) <= 1e-5 for x, y in zip(a, b, strict=True))


def rigid(m):
    a, b, c = (m[i : i + 3] for i in (0, 4, 8))
    det = sum(a[i] * (b[(i + 1) % 3] * c[(i + 2) % 3] - b[(i + 2) % 3] * c[(i + 1) % 3]) for i in range(3))
    return (
        abs(det - 1) <= 1e-5
        and all(abs(math.hypot(*v) - 1) <= 1e-5 for v in (a, b, c))
        and all(abs(sum(x * y for x, y in zip(u, v))) <= 1e-5 for u, v in ((a, b), (b, c), (a, c)))
    )


def positive(x):
    return number(x) and x > 0


def projection(value, key=""):
    """Normalize measured SI values and ID sets without reordering authored tracks."""
    if isinstance(value, dict):
        return {field: projection(v, field) for field, v in value.items()}
    if isinstance(value, list):
        if key in (
            "pieces",
            "surfaces",
            "proxies",
            "sockets",
            "joints",
            "couplings",
            "paths",
            "contacts",
            "clips",
            "recipes",
            "roles",
        ):
            value = sorted(value, key=lambda item: item["role_id" if key == "roles" else "id"])
        values = [projection(v, key) for v in value]
        if key == "rotation":
            first = next(x for x in (values[3], *values[:3]) if x)
            if first < 0:
                values = [-x for x in values]
        return values
    if type(value) in (int, float) and key not in (
        "revision",
        "mass_g",
        "level",
        "max_deviation_m",
        "faces",
        "direction",
        "numerator",
        "denominator",
        "rate",
        "frames",
        "frame",
        "sample",
    ):
        units = round(Decimal(str(value)) * 1000000)
        require(-(1 << 63) <= units < (1 << 63), "rig.range")
        return units
    return value


def profiles(rig):
    require(isinstance(rig, dict) and rig.get("schema") == "luminumbra.prop_rig.v1", "rig.schema")
    fields(
        rig,
        "schema revision kit_id part_id glbs pieces surfaces mass_g roles proxies sockets "
        "joints couplings paths contacts clips",
        optional=("detail_role", "detail_tier"),
    )
    require(integer(rig["revision"], 1, 1), "rig.revision")
    require(rig.get("detail_role", "placed") in ("placed", "held"), "rig.detail_role")
    require(rig.get("detail_tier", "default") in ("default", "hero"), "rig.detail_tier")
    identifier(rig["kit_id"])
    identifier(rig["part_id"])
    inventory(rig["glbs"])
    jobs = {}
    carriers = 0
    for piece, row in keyed(rig["pieces"]).items():
        profile = row["profile"]
        morph = profile == "static_morph"
        fields(row, "id profile parent_role surface mask lods" + (" recipes" if morph else ""))
        require(profile in ("rigid", "skinned", "static_morph"), "piece.profile", piece=piece)
        carriers += profile == "rigid"
        require(isinstance(row["lods"], list) and len(row["lods"]) == 4, "piece.lods", piece=piece)
        previous = 0
        for level, lod in enumerate(row["lods"]):
            fields(lod, "level glb target_ids" if morph else "level glb", optional=("max_deviation_m",))
            if "max_deviation_m" in lod:
                require(valid_deviation(lod["max_deviation_m"], previous), "piece.max_deviation_m",
                        piece=piece, lod=level)
                previous = lod["max_deviation_m"]
            require(integer(lod["level"], level, level), "piece.level", piece=piece, lod=level)
            path = lod["glb"]
            require(
                path in rig["glbs"] and jobs.setdefault(path, profile) == profile,
                "piece.glb",
                piece=piece,
                lod=level,
            )
            if morph:
                targets = lod["target_ids"]
                require(
                    isinstance(targets, list)
                    and 1 <= len(targets) <= 64
                    and len(set(map(identifier, targets))) == len(targets)
                    and targets == row["lods"][0]["target_ids"],
                    "morph.order",
                    piece=piece,
                    lod=level,
                )
        if morph:
            require(row["mask"] == "texture", "mask.source", piece=piece)
            recipes = keyed(row["recipes"])
            require(1 <= len(recipes) <= 32, "morph.recipe", piece=piece)
            for recipe in recipes.values():
                fields(recipe, "id weights")
                w = recipe["weights"]
                require(
                    vector(w, len(targets)) and all(0 <= x <= 1 for x in w) and sum(x != 0 for x in w) <= 8,
                    "morph.recipe",
                    piece=piece,
                )
    require(carriers == 1, "rig.root")
    require(jobs.keys() == rig["glbs"].keys(), "kit.unused")
    return jobs


def bodies(rig, roles, surfaces):
    require(integer(rig["mass_g"], 1, 10**9) and 1 <= len(roles) <= 8, "rig.mass")
    mass = 0
    for key, role in roles.items():
        fields(role, "role_id parent_role node_by_lod frame swept_bounds mass_g center_m")
        require(integer(role["mass_g"], 1, 10**9), "rig.mass", role=key)
        mass += role["mass_g"]
        lo, hi = role["swept_bounds"]
        require(
            vector(lo, 3)
            and vector(hi, 3)
            and vector(role["center_m"], 3)
            and all(a <= x <= b and a < b for a, x, b in zip(lo, role["center_m"], hi)),
            "rig.bounds",
            role=key,
        )
        seen = set()
        while key is not None:
            require(key in roles and key not in seen, "rig.parent")
            seen.add(key)
            key = roles[key]["parent_role"]
    require(mass == rig["mass_g"], "rig.mass")
    solids, queries, hulls = [], 0, 0
    for proxy in keyed(rig["proxies"]).values():
        fields(proxy, "id role surface frame query shape")
        require(
            proxy["role"] in roles and proxy["surface"] in surfaces and type(proxy["query"]) is bool,
            "proxy.binding",
        )
        frame(proxy["frame"])
        if proxy["query"]:
            queries += 1
        else:
            solids.append(proxy["role"])
        shape = proxy["shape"]
        kind = shape["kind"]
        if kind == "box":
            fields(shape, "kind size_m")
            require(vector(shape["size_m"], 3) and all(map(positive, shape["size_m"])), "proxy.size")
        elif kind in ("capsule", "sphere"):
            fields(shape, "kind radius_m" + (" length_m" if kind == "capsule" else ""))
            require(positive(shape["radius_m"]) and positive(shape.get("length_m", 1)), "proxy.size")
        else:
            require(kind == "hull" and not proxy["query"], "proxy.shape")
            fields(shape, "kind vertices faces")
            hulls += 1
            vertices, faces = shape["vertices"], shape["faces"]
            require(
                4 <= len(vertices) <= 32
                and all(vector(v, 3) for v in vertices)
                and 4 <= len(faces) <= 60
                and all(
                    len(f) == len(set(f)) == 3 and all(integer(i, 0, len(vertices) - 1) for i in f)
                    for f in faces
                ),
                "proxy.hull",
            )
    require(len(solids) <= 8, "proxy.solids", actual=len(solids), limit=8)
    require(queries <= 32 and hulls <= 4 and set(solids) == roles.keys(), "proxy.coverage")


def carriers(asset, level, roles, sockets):
    nodes = {n["index"]: n for n in asset["nodes"]}
    named = {n["name"]: n for n in nodes.values()}
    require(sum(n["parent"] is None for n in nodes.values()) == 1, "rig.root")
    selected = {}
    for key, row in list(roles.items()) + list(sockets.items()):
        names = row["node_by_lod"]
        socket = "role" in row
        require(
            isinstance(names, list) and len(names) == 4 and names[level] in named,
            "rig.socket" if socket else "rig.pivot",
            id=key,
            lod=level,
        )
        n = named[names[level]]
        require(n["mesh"] is None and n["index"] not in selected, "rig.carrier", id=key, lod=level)
        selected[n["index"]] = key
    for index, key in selected.items():
        socket = key in sockets
        row = sockets[key] if socket else roles[key]
        parent = row["role"] if socket else row["parent_role"]
        m = IDENTITY
        while True:
            n = nodes[index]
            require(rigid(n["matrix"]) and all(x > 0 for x in n["scale"]), "rig.basis", id=key, lod=level)
            m = mul(n["matrix"], m)
            index = n["parent"]
            if index is None or index in selected:
                break
        require(
            selected.get(index) == parent and near(m, frame(row["frame"])),
            "rig.socket" if socket else "rig.pivot",
            id=key,
            lod=level,
        )
    attached = set()
    for n in nodes.values():
        if n["mesh"] is None:
            continue
        i = n["parent"]
        while i is not None and i not in selected:
            i = nodes[i]["parent"]
        require(selected.get(i) in roles, "rig.draw", lod=level)
        attached.add(selected[i])
    require(attached == roles.keys(), "rig.draw", lod=level)


def joints_for(rig, roles):
    joints = keyed(rig["joints"])
    require(len(joints) == len(roles) - 1 <= 7, "joint.count")
    driven = set()
    for key, row in joints.items():
        fields(
            row,
            "id parent_role carrier_role pivot_parent pivot_child kind axis min max rest "
            "period drive detents pawl filters",
        )
        carrier = row["carrier_role"]
        require(
            carrier in roles
            and carrier not in driven
            and row["parent_role"] in roles
            and row["parent_role"] == roles[carrier]["parent_role"],
            "joint.carrier",
            id=key,
        )
        driven.add(carrier)
        axis, q = row["axis"], row["rest"]
        require(vector(axis, 3) and abs(math.hypot(*axis) - 1) <= 1e-5, "joint.axis", id=key)
        require(
            row["kind"] in ("revolute", "prismatic")
            and all(number(row[k]) for k in ("min", "max", "rest"))
            and row["min"] <= q <= row["max"]
            and row["min"] < row["max"],
            "joint.limits",
            id=key,
        )
        revolute = row["kind"] == "revolute"
        require(row["period"] is None or (revolute and positive(row["period"])), "joint.period")
        if revolute:
            move = matrix({"rotation": [x * math.sin(q / 2) for x in axis] + [math.cos(q / 2)]})
        else:
            move = matrix({"translation": [x * q for x in axis]})
        require(
            near(
                mul(frame(row["pivot_parent"]), move),
                mul(frame(roles[carrier]["frame"]), frame(row["pivot_child"])),
            ),
            "joint.rest",
            id=key,
        )
        drive = row["drive"]
        fields(drive, "mode stiffness damping effort speed preload")
        require(
            drive["mode"] in ("free", "hold", "return", "powered")
            and number(drive["preload"])
            and all(number(drive[k]) and drive[k] >= 0 for k in ("stiffness", "damping"))
            and positive(drive["effort"])
            and positive(drive["speed"]),
            "joint.drive",
        )
        require(isinstance(row["filters"], list) and all(f in roles for f in row["filters"]), "joint.filter")
        end = -math.inf
        require(isinstance(row["detents"], list), "joint.detent")
        for detent in row["detents"]:
            fields(detent, "q capture release effort click stop")
            require(
                all(positive(detent[k]) for k in ("capture", "release", "effort"))
                and detent["release"] > detent["capture"]
                and number(detent["q"])
                and row["min"] <= detent["q"] <= row["max"]
                and detent["q"] - detent["capture"] > end,
                "joint.detent",
            )
            end = detent["q"] + detent["capture"]
            identifier(detent["click"])
            identifier(detent["stop"])
        if row["pawl"] is not None:
            pawl = row["pawl"]
            fields(pawl, "pitch direction release_port")
            require(
                positive(pawl["pitch"])
                and integer(pawl["direction"], -1, 1)
                and pawl["direction"]
                and drive["speed"] <= 8 * 30 * pawl["pitch"],
                "joint.pawl",
            )
            identifier(pawl["release_port"])
    return joints


def transmission(rig, joints, roles):
    drivers = {}
    for link in keyed(rig["couplings"]).values():
        fields(link, "id driver follower numerator denominator offset phase backlash efficiency policy table")
        a, b = link["driver"], link["follower"]
        require(
            a in joints
            and b in joints
            and b not in drivers
            and integer(link["numerator"], -(1 << 31), (1 << 31) - 1)
            and link["numerator"]
            and integer(link["denominator"], 1)
            and number(link["offset"])
            and number(link["phase"])
            and number(link["backlash"])
            and link["backlash"] >= 0
            and positive(link["efficiency"])
            and link["efficiency"] <= 1
            and link["policy"] in ("stall", "slip"),
            "coupling.binding",
        )
        drivers[b] = a
        seen = set()
        while b in drivers:
            require(b not in seen, "coupling.cycle")
            seen.add(b)
            b = drivers[b]
        table = link["table"]
        require(isinstance(table, list), "coupling.table")
        if table:
            require(
                3 <= len(table) <= 256
                and all(vector(pair, 2) for pair in table)
                and table[0][0] == 0
                and table[-1][0] == 1
                and table[0][1] == table[-1][1]
                and all(x[0] < y[0] for x, y in zip(table, table[1:])),
                "coupling.table",
            )
    paths = keyed(rig["paths"])
    require(len(paths) <= 2, "path.limit")
    for path in paths.values():
        fields(path, "id plane ends guides drum wind_side radius_m length_m slack_m load_n")
        frame(path["plane"])
        require(
            path["drum"] in joints
            and joints[path["drum"]]["kind"] == "revolute"
            and path["wind_side"] in ("left", "right")
            and len(path["ends"]) == 2
            and len(path["guides"]) <= 8
            and all(positive(path[k]) for k in ("radius_m", "length_m", "load_n"))
            and number(path["slack_m"])
            and 0 <= path["slack_m"] < path["length_m"],
            "path.binding",
        )
        points = [path["ends"][0], *path["guides"], path["ends"][1]]
        length = 0
        for i, point in enumerate(points):
            end = i in (0, len(points) - 1)
            fields(point, "role point_m" if end else "role point_m radius_m")
            require(
                point["role"] in roles
                and vector(point["point_m"], 3)
                and abs(point["point_m"][2]) <= 0.001
                and (end or positive(point["radius_m"])),
                "path.plane",
            )
            if i:
                prev = points[i - 1]
                gap = math.dist(point["point_m"], prev["point_m"])
                require(gap > point.get("radius_m", 0) + prev.get("radius_m", 0), "path.tangent")
                length += gap
        require(length <= path["length_m"], "path.length")


def feedback(rig, joints, surfaces):
    contacts, clips = keyed(rig["contacts"]), keyed(rig["clips"])
    covered, bindings = set(), []
    for c in contacts.values():
        fields(c, "id joint role surface point_m q event_id effect_id layer")
        require(
            c["joint"] in joints and c["surface"] in surfaces and vector(c["point_m"], 3), "contact.binding"
        )
        j = joints[c["joint"]]
        require(
            c["role"] == j["carrier_role"] and number(c["q"]) and j["min"] <= c["q"] <= j["max"],
            "contact.binding",
        )
        for field in ("event_id", "effect_id", "layer"):
            identifier(c[field])
    for key, clip in clips.items():
        fields(clip, "id joint rate frames loop q sha256 markers")
        p, q = clip["rate"]
        values = clip["q"]
        require(
            integer(p, 1, 1000000)
            and integer(q, 1, 1000000)
            and p <= 48000 * q
            and integer(clip["frames"], 2, 65536)
            and vector(values, clip["frames"])
            and type(clip["loop"]) is bool
            and clip["joint"] in joints,
            "clip.rate",
            clip=key,
        )
        joint = joints[clip["joint"]]
        require(
            all(joint["min"] <= x <= joint["max"] for x in values)
            and all(abs(a - b) * p <= joint["drive"]["speed"] * q + 1e-8 for a, b in zip(values, values[1:])),
            "clip.travel",
            clip=key,
        )
        require(not clip["loop"] or values[-1] == values[0], "clip.loop", clip=key)
        quantized = projection(values, "q")
        require(
            all(a == b or qa != qb for a, b, qa, qb in zip(values, values[1:], quantized, quantized[1:])),
            "clip.precision",
            clip=key,
        )
        require(
            digest(canonical({k: v for k, v in clip.items() if k not in ("markers", "sha256")}))
            == clip["sha256"],
            "clip.digest",
            clip=key,
        )
        # Derive the contact independently of the marker. An old endpoint
        # contributes nothing, so a stationary tail cannot repeat a click.
        expected = set()
        require(len(contacts) * len(values) <= 1048576, "clip.limit")
        for name, contact in contacts.items():
            if contact["joint"] != clip["joint"]:
                continue
            x = contact["q"]
            for i, (a, b) in enumerate(zip(values, values[1:])):
                if a < x <= b or a > x >= b:
                    require(b == x, "clip.contact_frame", clip=key, frame=i + 1)
                    f = 0 if clip["loop"] and i + 2 == len(values) else i + 1
                    expected.add((name, f, "forward" if b > a else "reverse"))
        markers = keyed(clip["markers"], "marker_id")
        last = (-1, "")
        for name, m in markers.items():
            fields(m, "clip_id marker_id role event_id sample frame contact_id direction layer")
            sample, f = m["sample"], m["frame"]
            require(
                integer(f, 0, len(values) - 1) and integer(sample) and m["clip_id"] == key, "marker.frame"
            )
            require(not clip["loop"] or f < len(values) - 1, "marker.endpoint", clip=key)
            require(sample == round(Fraction(f * 48000 * q, p)), "marker.sync", clip=key, sample=sample)
            require((sample, name) > last, "marker.order", clip=key)
            last = sample, name
            witness = m["contact_id"], f, m["direction"]
            require(witness in expected, "marker.contact", clip=key, sample=sample)
            expected.remove(witness)
            c = contacts[m["contact_id"]]
            require(all(c[k] == m[k] for k in ("role", "event_id", "layer")), "marker.binding")
            covered.add(m["contact_id"])
            bindings.append([key, name, sample, c["role"], c["effect_id"], c["event_id"]])
        require(not expected, "marker.missing", clip=key)
    require(
        contacts.keys() == covered and {c["joint"] for c in contacts.values()} == joints.keys(),
        "feedback.coverage",
    )
    for key, j in joints.items():
        for d in j["detents"]:
            require(
                any(
                    c["joint"] == key
                    and c["q"] == d["q"]
                    and c["event_id"] == d["click"]
                    and c["effect_id"] == d["stop"]
                    for c in contacts.values()
                ),
                "feedback.detent",
            )
    return sorted(bindings, key=lambda event: (event[0], event[2], event[1]))


def validate(rig, assets, resolve_material):
    """Resolve the provisional material ID through a caller-provided lookup."""
    roles = keyed(rig["roles"], "role_id")
    sockets = keyed(rig["sockets"])
    surfaces = keyed(rig["surfaces"])
    for surface in surfaces.values():
        fields(surface, "id material_id")
        require(resolve_material(identifier(surface["material_id"], "material.id")), "material.unresolved")
    bodies(rig, roles, surfaces)
    require(not sockets.keys() & roles.keys(), "rig.duplicate")
    for s in sockets.values():
        fields(s, "id role frame node_by_lod")
        require(s["role"] in roles, "rig.socket")
    root = [key for key, row in roles.items() if row["parent_role"] is None]
    require(len(root) == 1, "rig.root")
    caps, edge = detail_budget(rig)
    totals = [0] * 4
    for piece in rig["pieces"]:
        require(piece["surface"] in surfaces and piece["parent_role"] in roles, "piece.binding")
        for level, lod in enumerate(piece["lods"]):
            asset = assets[lod["glb"]]
            totals[level] += asset["triangles"]
            if edge is not None:
                require(asset.get("texture_edge", 0) <= edge, "piece.texture",
                        piece=piece["id"], lod=level, limit=edge)
            require(
                piece["mask"] in ("plain", "texture", "vertex")
                and all(v == (piece["mask"] == "vertex") for v in asset["vertex_masks"]),
                "mask.source",
            )
            if asset["profile"] == "rigid":
                require(piece["parent_role"] == root[0], "rig.root")
                carriers(asset, level, roles, sockets)
            if asset["profile"] == "static_morph":
                require(len(lod["target_ids"]) == asset["targets"], "morph.orphan", lod=level)
    for level, cap in enumerate(caps[:4]):
        require(
            totals[level] <= cap and (not level or totals[level] <= totals[level - 1]),
            "piece.triangles",
            lod=level,
            actual=totals[level],
            limit=cap,
        )
    joints = joints_for(rig, roles)
    transmission(rig, joints, roles)
    return {"triangles": totals, "markers": feedback(rig, joints, surfaces)}
