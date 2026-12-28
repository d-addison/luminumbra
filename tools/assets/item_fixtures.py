#!/usr/bin/env python3
"""Author a small rigid-hand demonstration package without a DCC or an asset compiler."""

import hashlib
import json
import math
import struct
from wave import open as open_wave
from pathlib import Path

EXAMPLES = Path(__file__).resolve().parents[2] / "test/fixtures/item_contracts"


def encoded(obj):
    return json.dumps(obj, sort_keys=True, separators=(",", ":")).encode()


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def save(path, obj):
    path.write_bytes(encoded(obj) + b"\n")


def scene_bytes(actor, fault=None, rigid=False, alternate=False):
    blob = bytearray()
    g = dict(asset={"version": "2.0"}, nodes=[], scenes=[{"nodes": []}], scene=0,
             accessors=[], bufferViews=[], meshes=[])

    def numbers(values, width):
        data = struct.pack("<"+"f"*len(values), *values)
        idx = len(g["accessors"])
        g["bufferViews"].append(dict(buffer=0, byteOffset=len(blob), byteLength=len(data)))
        g["accessors"].append(dict(bufferView=idx, count=len(values)//width, componentType=5126,
                                   type={1: "SCALAR", 3: "VEC3", 4: "VEC4"}[width]))
        blob.extend(data)
        return idx

    points = [-.009, -.009, 0, .009, -.009, 0, 0, .009, 0]
    if fault == "decoy":
        points = [v*.001 for v in points]
    if fault == "small_decoy":
        points = [0, 0, 0, .001, 0, 0, 0, .002, 0]
    if fault == "reorder":
        points = points[3:]+points[:3]
    pos = numbers([0]*9 if fault == "no_area" else points, 3)
    g["accessors"][pos].update(min=[-.009, -.009, 0], max=[.009, .009, 0])
    g["meshes"].append({"primitives": [{"attributes": {"POSITION": pos}}]})

    def node(name, parent=None, mesh=True, **attrs):
        index = len(g["nodes"])
        n = dict(name=name, **attrs)
        if mesh:
            n["mesh"] = 0
        if parent is None:
            g["scenes"][0]["nodes"].append(index)
        else:
            g["nodes"][parent].setdefault("children", []).append(index)
        g["nodes"].append(n)
        return index

    root = node("bell", mesh=False) if actor else None
    prefix = "bell." if actor else ""
    handle = node(prefix+"Handle", root)
    if fault == "group":
        g["scenes"][0]["nodes"].remove(handle)
        node("group", mesh=False, children=[handle])
        g["nodes"][handle]["rotation"] = [0, 0, .5, math.sqrt(.75)]
    if fault == "reorder":
        g["nodes"][handle]["rotation"] = [0, 0, 0, -1]
    node(prefix+"grip_r", handle, mesh=False, translation=[.09 if fault == "socket" else 0, 0, 0])
    button = node(prefix+"Pad", root, translation=[.05, 0, 0])
    hinge = node(prefix+"Arm", root, translation=[-.07 if fault == "pivot" else -.05, 0, 0])
    if fault == "remote_arm":
        g["nodes"][hinge].pop("mesh")
        node("Panel", hinge, translation=[1, 0, 0])
    if fault in ("minimum_service", "short_service"):
        valve = node(prefix+"Valve", root)
        angle = math.radians(.025 if fault == "minimum_service" else .03)
        if not actor:
            values = [x for t in (0, angle/2, angle) for x in (0, math.sin(t), 0, math.cos(t))]
            g["animations"] = [dict(name="repair", channels=[dict(sampler=0,
                                    target=dict(node=valve, path="rotation"))],
                                    samplers=[dict(input=numbers([0, .5, 1], 1),
                                                   output=numbers(values, 4))])]
    if fault == "diagonal":
        g["nodes"][hinge]["rotation"] = [math.sqrt(1/3)]*3+[0]
    if fault == "frozen_service":
        g["animations"] = [dict(name="repair", channels=[dict(sampler=0,
                               target=dict(node=button, path="translation"))],
                               samplers=[dict(input=numbers([0, 1], 1),
                                              output=numbers([.05, 0, 0]*2, 3))])]
    if actor:
        body = node("body", mesh=False)
        palm = node("hand_r", body, scale=[-1]*3 if fault == "mirror" else [1]*3)
        grip = node("grip_r", palm, mesh=False)
        if alternate:
            node("other_grip", palm, mesh=False)
        if fault != "detached":
            g["scenes"][0]["nodes"].remove(root)
            g["nodes"][grip]["children"] = [root]
        if fault == "hand":
            g["nodes"][root]["translation"] = [0, 0, .2]
        tip = node("thumb_r", palm, translation=[.05, 0, 0])
        node("hand_l", body, translation=[.05 if fault == "left" else -.05 if fault == "tip" else .3,
                                          0, 0])
        if fault == "helper_tracks":
            prop = node("Bench")
            helper = node("Helper", mesh=False)
        if fault == "prop":
            node("Splint", translation=[.2, 0, 0])
        if fault in ("card", "tiny_scale"):
            node("unlisted", scale=[1, 1, 0] if fault == "card" else [1e-5]*3)
        if fault == "grip_track":
            g["nodes"][grip]["translation"] = [0, 0, 0]
        g["animations"] = []
        times = numbers([0, 4/60, 8/60, 12/60, 20/60], 1)
        g["accessors"][times].update(min=[0], max=[20/60])
        for action in ("draw", "stow", "press", "tap"):
            if rigid and action == "press":
                continue
            for suffix in ("", "_upper", "_alt", "_alt_upper"):
                name = action+suffix
                if fault == "missing_clip" and name == "tap_alt":
                    continue
                a = dict(name=name, channels=[], samplers=[])
                g["animations"].append(a)

                def channel(i, path, values, width=3):
                    a["channels"].append(dict(sampler=len(a["samplers"]),
                                              target={"node": i, "path": path}))
                    a["samplers"].append(dict(input=times, output=numbers(values, width)))

                if fault == "helper_tracks":
                    if action not in ("draw", "stow"):
                        channel(root, "translation", [0, 0, 0]*3 + [.001, 0, 0]*2)
                    for i in (helper, prop):
                        channel(i, "translation", [0, 0, 0]*3 + [.2, 0, 0]*2)
                if fault == "root_flip" and action == "press":
                    channel(root, "rotation", [0, 0, 0, 1]*2 + [0, 0, 1, 0]*3, 4)
                if fault == "root_float" and action == "draw":
                    channel(root, "translation", [0, 0, 5] + [0, 0, 0]*4)
                if fault == "grip_track":
                    channel(grip, "translation", [0, 0, 0]*3 + [.1, 0, 0]*2)
                if action != "press":
                    z = {"draw": [.08, 0, 0, 0, 0], "stow": [0, 0, 0, 0, .08],
                         "tap": [0]*5 if fault == "idle" else [0, .01, .005, 0, 0]}[action]
                    channel(palm, "translation", [v for h in z for v in (0, 0, h)])
                    if action in ("draw", "stow") and fault not in ("root_float", "carried_early"):
                        offset = .2 if fault == "hand" else 0
                        channel(root, "translation", [v for h in z for v in (0, 0, offset-h)])
                    continue
                strokes = {"late": [0, 0, 0, .004, 0], "stuck": [0]*5,
                           "early": [0, .002, .004, .004, 0],
                           "range": [0, 0, .012, .004, 0], "spring": [0, 0, .004, .004, .004]}
                stroke = strokes.get(fault, [0, 0, .004, .004, 0])
                if fault == "overshoot":
                    # The first two keys are at rest. A tangent pushes through the
                    # upper limit and returns between those two recorded frames.
                    channel(button, "translation", [
                        v for i, h in enumerate(stroke)
                        for v in (0, 0, 0, .05, 0, h, 0, 0, 1 if i == 0 else 0)])
                    a["samplers"][-1]["interpolation"] = "CUBICSPLINE"
                else:
                    channel(button, "translation", [v for h in stroke for v in
                                                     (.05, h if fault == "axis" else 0, h)])
                    if fault == "jump":
                        a["samplers"][-1]["interpolation"] = "STEP"
                x = .09 if fault == "finger" else .05
                end = 0 if fault == "release" else .02
                heights = [.08 if fault == "reach" else 0, 0, .004, .004, end]
                channel(tip, "translation", [v for h in heights for v in (x, 0, h)])
                q = math.radians(10)
                channel(hinge, "rotation", [v for angle in (0, 0, q, q, 0)
                                            for v in (0, math.sin(angle), 0, math.cos(angle))], 4)
                if fault == "jump_arm":
                    a["samplers"][-1]["interpolation"] = "STEP"
                if fault == "fixed":
                    channel(handle, "translation", [v for h in [0, 0, .001, 0, 0]
                                                    for v in (0, 0, h)])
    g["buffers"] = [{"byteLength": len(blob)}]
    text = encoded(g)
    text += b" "*(-len(text) % 4)
    return (struct.pack("<4sIIII", b"glTF", 2, 28+len(text)+len(blob), len(text), 0x4e4f534a)
            + text + struct.pack("<I4s", len(blob), b"BIN\0") + blob)


def author(root, broken=False, actor_fault=None, model_fault=None, rigid=False,
           alternate=False):
    root.mkdir(parents=True, exist_ok=True)
    contract = "broken.json" if broken else "bell.json"
    wiring = "broken.bindings.json" if broken else "bell.bindings.json"
    (root/"bell.glb").write_bytes(scene_bytes(False, model_fault))
    if model_fault in ("minimum_service", "short_service"):
        actor_fault = model_fault
    (root/"hand.glb").write_bytes(scene_bytes(True, actor_fault, rigid, alternate))
    (root/"drawing.txt").write_bytes(b"Press the pad to strike the bell. Tap by hand if empty.\n")
    with open_wave(str(root/"ring.wav"), "wb") as stream:
        stream.setparams((1, 2, 8000, 0, "NONE", ""))
        stream.writeframes(struct.pack("<400h", *(int(2000*math.sin(x*.3)) for x in range(400))))
    save(root/"flash.json", {"id": "flash", "kind": "light", "parameters": {"lumens": 2}})
    save(root/"dust.json", {"id": "dust", "kind": "particle", "parameters": {"count": 3}})
    parts = {}
    for key, node, x, axis, motion, limit in [
        ("handle", "Handle", 0, [1, 0, 0], "fixed", 0),
        ("button", "Pad", .05, [0, 0, 1], "slide", 4),
        ("arm", "Arm", -.05, [0, 1, 0], "turn", 20),
    ]:
        parts[key] = dict(node=node, surface=node, parent=None, pivot_m=[x, 0, 0], axis=axis,
                          motion=motion, range=[0, limit], rest=0)
    probes = {k: dict(hand=side, node=k, offset_m=[0, 0, 0])
              for k, side in [("hand_r", "right"), ("hand_l", "left"), ("thumb_r", "right")]}
    probes["hand_l"]["tip"] = True
    timing = dict(contact=2, clear=5, ready=10)
    carry = dict(places=["belt_r"], mount="grip_r", orientation="Mouth down.", stored="stored",
                 draw=timing, stow=timing, tick_rate=30)
    effects = {k: dict(kind=kind, socket="Arm")
               for k, kind in [("flash", "light"), ("ring", "sound"), ("dust", "particle")]}
    inputs = dict(model="bell.glb", actor="hand.glb", actions="hand.actions.json",
                  actions_source="hand.actions_source.json", manifest="hand.body_rig.manifest.json",
                  wiring=wiring)
    c = dict(schema="item_contract.v1", version=1, id="bell",
             source="drawing.txt", licence="MIT",
             actor_sha256=digest(root/"hand.glb"), model_sha256=digest(root/"bell.glb"),
             design=[dict(file="drawing.txt", sha256=digest(root/"drawing.txt"))], inputs=inputs,
             features={"pad": {"control": "pad", "description": "Thumb rings the bell."},
                       "paint": {"description": "Stripe.", "decorative": "Colour only."}},
             model_nodes=["Handle", "grip_r", "Arm", "Pad"], parts=parts, probes=probes,
             controls={"pad": dict(part="button", probe="thumb_r", travel=4, force_n=2,
                                   spring=True, max_mm=2)},
             body_meshes=list(probes), body_clips=[], service_clips=[],
             states=dict(stored=[], ready=[], ringing=["flash", "ring", "dust"]), effects=effects,
             carry=carry, power=dict(powered=["press"], empty=["tap"]),
             failures={"empty": dict(when="Spent cell", response="Tap instead.", action="tap")},
             actions={})
    if model_fault == "remote_arm":
        c["model_nodes"].append("Panel")
        parts["arm"]["surface"] = "Panel"
    if model_fault in ("minimum_service", "short_service"):
        c["model_nodes"].append("Valve")
        parts["valve"] = dict(parts["arm"], node="Valve", surface="Valve", pivot_m=[0, 0, 0],
                              range=[0, .05 if model_fault == "minimum_service" else 360])
    if model_fault in ("frozen_service", "minimum_service", "short_service"):
        c.update(service_clips=["repair"], service_rate=24)
    if rigid:
        for part in parts.values():
            part.update(motion="fixed", range=[0, 0])
        effects.clear()
        c.update(controls={}, failures={}, power=dict(powered=[], empty=[]),
                 states=dict(ready=[], stored=[]),
                 features={"handle": dict(description="Hold the bell", part="handle")})
    rows, bindings, cues = [], {}, {}
    for name in ("draw", "stow", "press", "tap"):
        if rigid and name == "press":
            continue
        grip = "other_grip" if alternate and name == "tap" else "grip_r"
        press = name == "press"
        initial = "stored" if name == "draw" else "ready"
        final = "stored" if name == "stow" else "ready"
        commit = "contact"
        cell = "powered" if press else "empty" if name == "tap" else "either"
        steps = [
            dict(id="reach", kind="reach", window=[0, 4], uses=[]),
            dict(id="contact", kind="contact", window=[4, 10], uses=[], state=final,
                 markers=["link"] if name != "tap" else ["hit"]),
            dict(id="clear", kind="release" if name == "stow" else "hold",
                 window=[10, 20], uses=[]),
        ]
        if rigid:
            cell = "either"
            steps[1]["uses"] = ["handle"]
        pivots = []
        if press:
            commit = "ring"
            steps = [
                dict(id="find", kind="contact", window=[0, 4], uses=["pad"], control="pad"),
                dict(id="depress", kind="travel", window=[4, 8], uses=["pad"], control="pad",
                     moves={"button": [0, 4], "arm": [0, 20]}),
                dict(id="ring", kind="state", window=[8, 12], uses=["pad"], control="pad",
                     state="ringing", start=list(effects), markers=["sound"]),
                dict(id="let_go", kind="release", window=[12, 20], uses=["pad"], control="pad",
                     state="ready", stop=list(effects), moves={"button": [4, 0], "arm": [20, 0]}),
            ]
            pivots = [dict(id="arm", parent=None, axis=[0, 1, 0], point_m=[-.05, 0, 0],
                           keys=[[0, 0], [4, 0], [8, 20], [12, 20], [20, 0]])]
        event = [{"frame": s["window"][0], "kind": k} for s in steps for k in s.get("markers", [])]
        clips = {}
        for style, tag in (("realistic", ""), ("animated", "_alt")):
            clips[style] = {}
            for variant in ("upper", "full"):
                clip = name+tag+("_upper" if variant == "upper" else "")
                clips[style][variant] = clip
                rows.append(dict(item="bell", action=name, style=style, variant=variant, clip=clip,
                                 rate=60, first=0, last=20, grip=grip, contact=grip,
                                 mask={"operator": 1} if variant == "upper" else "full",
                                 markers=event, camera=[], response=[1, 1, 1], pivots=pivots))
        hold = dict(window=[4 if name == "draw" else 0, 10 if name == "stow" else 20],
                    probe="hand_r", part="handle", socket="grip_r", max_mm=3)
        interrupt = dict(before=initial, after=final, commit=commit)
        game = "bell_"+name
        c["actions"][name] = dict(game_action=game, cell=cell, initial=initial, final=final,
                                  interrupt=interrupt, clips=clips, rate=60, grip=grip,
                                  contact=grip, required_hands=["right"], forbidden_hands=["left"],
                                  required_props=[], forbidden_props=[], holds=[hold],
                                  steps=steps)
        if press:
            c["actions"][name]["effect_controls"] = {key: "pad" for key in effects}
        bindings[game] = dict(c["actions"][name], action=name, pose={})
        bindings[game].pop("game_action")
        cues[name] = [dict(step=s["id"], frame=s["window"][0], op=op, effect=k, socket="Arm")
                      for s in steps for op in ("stop", "start") for k in s.get(op, [])]
    save(root/inputs["actions"], dict(schema="actions.v1", entries=rows))
    packed_hand(root, alternate=alternate)
    assets = {k: digest(root/inputs[k]) for k in inputs if k != "wiring"}
    c["manifest_sha256"] = assets["manifest"]
    c["actions_sha256"] = assets["actions"]
    c["actions_source_sha256"] = assets["actions_source"]
    resources = {}
    for key, spec in effects.items():
        file = key+(".wav" if key == "ring" else ".json")
        spec["sha256"] = digest(root/file)
        resources[key] = dict(spec, file=file)
    save(root/contract, c)
    if broken:
        bindings["bell_press"]["steps"].pop()
    save(root/wiring, dict(schema="item_bindings.v1", item="bell", assets=assets,
                           contract_sha256=digest(root/contract), carry=carry, states=c["states"],
                           bindings=bindings, cues=cues, effects=resources,
                           ignition={}, controls=c["controls"], power=c["power"],
                           failures=c["failures"]))



def load(path):
    return json.loads(path.read_bytes())


def canonical_bytes(obj):
    return json.dumps(obj, sort_keys=True, separators=(",", ":"),
                      ensure_ascii=False, allow_nan=False).encode("utf-8")


def assemble_companion(authority, visual, pins):
    authority_sha = hashlib.sha256(canonical_bytes(authority)).hexdigest()
    visual_sha = hashlib.sha256(canonical_bytes({"pins": pins, "visual": visual})).hexdigest()
    doc = {
        "authority": authority,
        "authority_sha256": authority_sha,
        "pins": pins,
        "schema": "luminumbra.body_rig.v1",
        "version": 1,
        "visual": visual,
        "visual_sha256": visual_sha,
    }
    return doc, canonical_bytes(doc)


def refresh_publication(root, manifest=None):
    """Re-pin all affected layers after replacing a generation or its actor."""
    contract = load(root/"bell.json")
    inputs = contract["inputs"]
    if manifest is not None:
        (root/inputs["manifest"]).write_bytes(canonical_bytes(manifest))
    actions = load(root/inputs["actions"])
    actions["manifest_sha256"] = digest(root/inputs["manifest"])
    save(root/inputs["actions"], actions)
    wiring = load(root/inputs["wiring"])
    for role in ("actor", "actions", "actions_source", "manifest"):
        value = digest(root/inputs[role])
        wiring["assets"][role] = value
        contract[role+"_sha256"] = value
    save(root/"bell.json", contract)
    wiring["contract_sha256"] = digest(root/"bell.json")
    save(root/inputs["wiring"], wiring)


def packed_hand(root, drift=0, alternate=False):
    """Synthetic generation for targeted binary and metadata mutations."""
    def listed(name):
        path = root/name
        return {"bytes": path.stat().st_size, "file": name, "sha256": digest(path)}

    def joint_id(name):
        h = 2166136261
        for x in name.encode():
            h = ((h ^ x)*16777619) & 0xffffffff
        return h

    def pack_joint(name, parent, tx, ty, tz):
        inv = [1.0, 0.0, 0.0, 0.0,
               0.0, 1.0, 0.0, 0.0,
               0.0, 0.0, 1.0, 0.0,
               -tx, -ty, -tz, 1.0]
        return struct.pack("<Ii16f3f4f3f", joint_id(name), parent, *inv,
                           tx, ty, tz, 0.0, 0.0, 0.0, 1.0, 1.0, 1.0, 1.0)

    # Read hand_l bind offset from hand.glb so actor_fault variants stay aligned.
    hand_l_x = 0.3
    actor_path = root/"hand.glb"
    if actor_path.is_file():
        raw_glb = actor_path.read_bytes()
        g_size, = struct.unpack_from("<I", raw_glb, 12)
        g_doc = json.loads(raw_glb[20:20+g_size])
        for n in g_doc.get("nodes", []):
            if n.get("name") == "hand_l":
                hand_l_x = float(n.get("translation", [0.3, 0.0, 0.0])[0])
                break

    joints_spec = [
        ("body", -1, 0.0, 0.0, 0.0, "body"),
        ("hand_r", 0, 0.0, 0.0, 0.0, "body/hand_r"),
        ("thumb_r", 1, 0.05, 0.0, 0.0, "body/hand_r/thumb_r"),
        ("hand_l", 0, hand_l_x, 0.0, 0.0, "body/hand_l"),
    ]
    joints_raw = b"".join(pack_joint(name, parent, tx, ty, tz)
                          for name, parent, tx, ty, tz, _ in joints_spec)
    verts = bytearray()
    for j_idx, x in ((1, 0.0), (2, 0.05), (3, hand_l_x)):
        for px, py in ((x - 0.009, -0.009), (x + 0.009, -0.009), (x, 0.009)):
            verts.extend(struct.pack("<3f3f2f4B4B", px, py, 0.0, 0.0, 0.0, 1.0,
                                     0.0, 0.0, j_idx, 0, 0, 0, 255, 0, 0, 0))
    indices = struct.pack("<9I", *range(9))
    cx = (min(0.0, hand_l_x) + max(0.05, hand_l_x)) * 0.5
    radius = max(abs(x - cx) for x in (-0.009, 0.059, hand_l_x - 0.009, hand_l_x + 0.009)) + 0.02
    lmesh = (struct.pack("<4sIIII4f", b"LMS2", 1, 9, 9, len(joints_spec), cx, 0.0, 0.0, radius)
             + bytes(verts) + indices + joints_raw)
    (root/"hand.lmesh").write_bytes(lmesh)

    sockets = [
        {"chain": -1, "id": "grip_r", "kind": "grip",
         "local": [0, 0, 0, 0, 0, 0, 1000000], "occupants": 1, "reach": 0, "role": 1},
    ]
    if alternate:
        sockets.append({"chain": -1, "id": "other_grip", "kind": "grip",
                        "local": [0, 0, 0, 0, 0, 0, 1000000], "occupants": 1, "reach": 0, "role": 1})
    authority = {
        "action_paths": [],
        "capabilities": ["item_use"],
        "chains": [],
        "envelope": [1700000, 300000, 400000],
        "eye_roles": [],
        "filter": [],
        "gait": [],
        "held": [],
        "hurt": [{"dims": [50000, 100000, 0], "kind": "capsule",
                  "local": [0, 0, 0, 0, 0, 0, 1000000], "region": 1, "role": 0, "sensor": False}],
        "plan": "biped",
        "protected": [0, 1],
        "roles": [
            {"id": "root", "importance": 1, "local": [0, 0, 0, 0, 0, 0, 1000000],
             "mass": 500000, "motor": 0, "ordinal": 0, "parent": -1, "side": "none",
             "swing": 0, "twist": 0, "virtual": False},
            {"id": "operator", "importance": 1, "local": [0, 0, 0, 0, 0, 0, 1000000],
             "mass": 500000, "motor": 0, "ordinal": 0, "parent": 0, "side": "none",
             "swing": 0, "twist": 0, "virtual": False},
        ],
        "sockets": sockets,
        "stances": [{"id": "stand", "shapes": [
            {"dims": [50000, 100000, 0], "kind": "capsule",
             "local": [0, 0, 0, 0, 0, 0, 1000000], "region": 0, "role": 0, "sensor": False}]}],
        "view_origin": [0, 0, 0],
    }
    names_text = "".join(f"{i}\t{parent}\t{jpath}\n"
                         for i, (_, parent, _, _, _, jpath) in enumerate(joints_spec))
    pins = {
        "basis_scale_ppm": 1000000,
        "joint_count": len(joints_spec),
        "names_sha256": hashlib.sha256(names_text.encode("utf-8")).hexdigest(),
        "projection_sha256": hashlib.sha256(joints_raw).hexdigest(),
    }
    visual = {
        "bindings": [
            {"hash": joint_id("body"), "joint": 0, "path": "body", "role": 0},
            {"hash": joint_id("hand_r"), "joint": 1, "path": "body/hand_r", "role": 1},
        ],
        "lods": [],
        "mask_version": 1,
        "masks": [],
        "path_version": 1,
    }
    rig_doc, rig_bytes = assemble_companion(authority, visual, pins)
    (root/"hand.body_rig.json").write_bytes(rig_bytes)
    actions = load(root/"hand.actions.json")
    save(root/"hand.actions_source.json",
         dict(schema=actions["schema"], entries=actions["entries"]))
    clips = []
    for row in actions["entries"]:
        job = row["action"]
        tip = job == "press"
        x = .05 + drift if tip else 0
        zs = {"press": [0, 0, .004, .004, .02], "draw": [.08, 0, 0, 0, 0],
              "stow": [0, 0, 0, 0, .08], "tap": [0, .01, .005, 0, 0]}[job]
        data = struct.pack("<4sIIf", b"LANM", 2, 1, 20/60)
        data += struct.pack("<5I", joint_id("thumb_r" if tip else "hand_r"), 0, 5, 3, 2)
        data += struct.pack("<5f", 0, 4/60, 8/60, 12/60, 20/60)
        data += b"".join(struct.pack("<3f", x, 0, z) for z in zs)
        name = "hand."+row["clip"]+".lanim"
        (root/name).write_bytes(data)
        clips.append(listed(name))
    clips.sort(key=lambda e: e["file"])
    companion_entry = listed("hand.body_rig.json")
    companion_entry["authority_sha256"] = rig_doc["authority_sha256"]
    companion_entry["visual_sha256"] = rig_doc["visual_sha256"]
    rig_source_sha = hashlib.sha256(b"hand.body_rig_source.json").hexdigest()
    source_sha = digest(actor_path) if actor_path.is_file() else hashlib.sha256(b"hand.glb").hexdigest()
    manifest_doc = {
        "clips": clips,
        "companion": companion_entry,
        "mesh": listed("hand.lmesh"),
        "rig_source_sha256": rig_source_sha,
        "root_paths": [],
        "schema": "luminumbra.body_rig.manifest.v2",
        "source_sha256": source_sha,
        "version": 2,
    }
    name = "hand.body_rig.manifest.json"
    (root/name).write_bytes(canonical_bytes(manifest_doc))
    actions.update(manifest_sha256=digest(root/name))
    save(root/"hand.actions.json", actions)


def write_glb(path, doc, blob):
    doc["buffers"] = [dict(byteLength=len(blob))]
    text = encoded(doc)
    text += b" "*(-len(text) % 4)
    blob += bytes(-len(blob) % 4)
    path.write_bytes(struct.pack("<4sIIII", b"glTF", 2, 28+len(text)+len(blob),
                                 len(text), 0x4e4f534a) + text +
                     struct.pack("<I4s", len(blob), b"BIN\0") + blob)


def skinned_hand(root, *, publisher_source=None):
    """Author a shared skin with remapped joints, two shape keys and a named weights track."""
    import numpy as np

    actor = root/"hand.glb"
    data = actor.read_bytes()
    size, = struct.unpack_from("<I", data, 12)
    doc = json.loads(data[20:20+size])
    blob = bytearray(data[28+size:])

    def stream(rows, kind="VEC3", dtype="<f4"):
        values = np.asarray(rows, dtype=dtype)
        view = len(doc["bufferViews"])
        doc["bufferViews"].append(dict(buffer=0, byteOffset=len(blob), byteLength=values.nbytes))
        blob.extend(values.tobytes())
        blob.extend(bytes(-len(blob) % 4))
        component = {"<f4": 5126, "u1": 5121, "<u4": 5125}[dtype]
        doc["accessors"].append(dict(bufferView=view, count=len(values), type=kind,
                                     componentType=component))
        return len(doc["accessors"])-1

    nodes = {n["name"]: i for i, n in enumerate(doc["nodes"])}
    joint_order = ["thumb_r", "hand_l", "body", "hand_r"]
    inverse = np.tile(np.eye(4), (4, 1, 1))
    for i, name in enumerate(joint_order):
        joint = doc["nodes"][nodes[name]]
        joint.pop("mesh", None)
        inverse[i, 3, :3] = -np.array(joint.get("translation", [0., 0., 0.]))
    doc["skins"] = [dict(joints=[nodes[n] for n in joint_order],
                         inverseBindMatrices=stream(inverse, "MAT4"))]
    points, joints = [], []
    for name in ("hand_r", "thumb_r", "hand_l"):
        slot = joint_order.index(name)
        x = -inverse[slot, 3, 0]
        points.extend([[x-.009, -.009, 0], [x+.009, -.009, 0], [x, .009, 0]])
        joints.extend([[slot, 0, 0, 0]]*3)
    pos = stream(points)
    doc["accessors"][pos].update(min=[-.009, -.009, 0], max=[.309, .009, 0])
    attrs = dict(POSITION=pos, NORMAL=stream([[0, 0, 1]]*9),
                 TEXCOORD_0=stream([[0, 0], [1, 0], [.5, 1]]*3, "VEC2"),
                 JOINTS_0=stream(joints, "VEC4", "u1"),
                 WEIGHTS_0=stream([[1, 0, 0, 0]]*9, "VEC4"))
    raise_pos = [[0, 0, .001 + .0001*i] for i in range(9)]
    flex_pos = [[.002 + .0001*i, 0, 0] for i in range(9)]
    flex_norm = [[0, .01 + .001*i, 0] for i in range(9)]
    targets = [dict(POSITION=stream(raise_pos)),
               dict(POSITION=stream(flex_pos), NORMAL=stream(flex_norm))]
    prim = dict(attributes=attrs, indices=stream(range(9), "SCALAR", "<u4"), targets=targets)
    mesh = dict(primitives=[prim], extras=dict(targetNames=["raise", "flex"]), weights=[1, 0])
    skin = len(doc["nodes"])
    doc["nodes"].append(dict(name="Skin", mesh=len(doc["meshes"]), skin=0))
    doc["meshes"].append(mesh)
    doc["scenes"][0]["nodes"].append(skin)
    tap = next(a for a in doc["animations"] if a["name"] == "tap")
    times = tap["samplers"][0]["input"]
    tap["channels"].append(dict(sampler=1, target=dict(node=skin, path="weights")))
    tap["samplers"].append(dict(input=times, output=stream([1, 0, .5, .2, 0, 1, .5, .2, 1, 0],
                                                          "SCALAR")))
    write_glb(actor, doc, blob)
    contract = load(root/"bell.json")
    contract["body_meshes"] = ["Skin"]
    save(root/"bell.json", contract)
    if publisher_source is None:
        return

    # Export the body alone. The assembly and pivot tracks stay in the review scene.
    doc["meshes"] = [mesh]
    doc["nodes"][skin]["mesh"] = 0
    for n in doc["nodes"]:
        if n["name"].startswith("bell."):
            n.pop("mesh", None)
    doc["nodes"][nodes["grip_r"]].pop("children")
    selected = {nodes[n] for n in joint_order} | {skin}
    for anim in doc["animations"]:
        anim["channels"] = [ch for ch in anim["channels"] if ch["target"]["node"] in selected]
    # The publisher extracts and strips this root translation before writing the LANM.
    tap["channels"].append(dict(sampler=2, target=dict(node=nodes["body"], path="translation")))
    tap["samplers"].append(dict(input=times, output=stream([[0, 0, z]
                                                          for z in (0, .024, .048, .072, .12)])))
    write_glb(publisher_source/"hand.glb", doc, blob)
    shape = dict(kind="capsule", role="root", dims=[.05, .1, 0])
    rig = dict(schema="luminumbra.body_rig.v1", plan="biped", capabilities=["item_use"],
               roles=[dict(id="root", path="body", mass_ppm=500000),
                      dict(id="operator", parent="root", path="body/hand_r", mass_ppm=500000)],
               sockets=[dict(id="grip_r", kind="grip", role="operator", occupants=["item"],
                             local=dict(t=[0, 0, 0], q=[0, 0, 0, 1]))],
               chains=[], stances=[dict(id="stand", shapes=[shape])], hurt=[dict(shape, region=1)],
               envelope=dict(height=1.7, radius=.3, step=.4), action_paths=[2],
               root_paths=[dict(action_path=2, clip="tap", loop=False,
                                knots=[[0, 0, 0, 0, 0], [10, 0, 0, 120, 0]])])
    save(publisher_source/"hand.body_rig_source.json", rig)


def skin_prop(path, component):
    data = path.read_bytes()
    size, = struct.unpack_from("<I", data, 12)
    g = json.loads(data[20:20+size])
    blob = bytearray(data[28+size:])
    nodes = {n["name"]: i for i, n in enumerate(g["nodes"])}
    g["skins"] = [dict(joints=[nodes["hand_r"], nodes["grip_r"]])]
    g["nodes"][nodes["Splint"]].update(mesh=1, skin=0, weights=[.2, .3])
    attrs = dict(POSITION=0)
    fmt, limit = ("B", 255) if component == 5121 else ("H", 65535)
    for i in range(2):
        for prefix, value in (("JOINTS", i), ("WEIGHTS", limit//2+i)):
            raw = struct.pack("<4"+fmt, value, 0, 0, 0)*3
            attrs[prefix+"_"+str(i)] = len(g["accessors"])
            g["accessors"].append(dict(type="VEC4", componentType=component, count=3,
                                       normalized=prefix == "WEIGHTS",
                                       bufferView=len(g["bufferViews"])))
            g["bufferViews"].append(dict(buffer=0, byteOffset=len(blob), byteLength=len(raw)))
            blob.extend(raw)
    g["meshes"].append(dict(primitives=[dict(attributes=attrs, targets=[dict(POSITION=0)]*2)]))
    write_glb(path, g, blob)


def miniature_texture(layers=1):
    """One mip level of 2 by 2 uncompressed linear RGBA8 pixels per layer."""
    header = b"\xabKTX 20\xbb\r\n\x1a\n"
    header += struct.pack("<13I2Q", 37, 1, 2, 2, 0, layers, 1, 1, 0, 104, 92, 0, 0, 0, 0)
    descriptor = struct.pack("<IIHH4B4xB7x", 92, 0, 2, 88, 1, 1, 1, 0, 4)
    for i, channel in enumerate((0, 1, 2, 15)):
        descriptor += struct.pack("<HBB4xII", i*8, 7, channel, 0, 255)
    pixels = bytes([255, 128, 32, 255])*4*layers
    level = struct.pack("<3Q", 104+len(descriptor), len(pixels), len(pixels))
    return header+level+descriptor+pixels


def flame_burst(root, key):
    """A short flame still needs an emitting sheet and its own texture."""
    image = root/(key+".ktx2")
    image.write_bytes(miniature_texture())
    texture = dict(id="fire", path=image.name, sha256=digest(image), size=[2, 2], layers=1,
                   format="rgba8_linear", channels="emission_rgb_opacity_a")
    book = dict(id="catch", texture="fire", frames=1, fps=24, loop=False, interpolation="nearest")
    modules = [dict(op="spawn", mode="burst", count=1, lifetime_s=[.2, .2]),
               dict(op="render", kind="flame_sheet", flipbook="catch", size_m=[.01, .02],
                    emission_gain=2)]
    emitter = dict(id="wick", space="local", max_particles=1, modules=modules)
    save(root/(key+".json"), dict(schema="particle_system.v1", id=key, parameters={},
                                  textures=[texture], flipbooks=[book], emitters=[emitter],
                                  max_particles=1))


def switch_lamp(root):
    """Publish a small instrumented rig with a spring switch and a wick."""
    author(root)
    design = load(EXAMPLES / "lamp_steps.json")
    particle = load(EXAMPLES / "particles.json")
    c = load(root/"bell.json")
    rows = load(root/"hand.actions.json")["entries"]
    c.update(id="lamp", features=design["features"], controls=design["controls"],
             failures={}, ignition=design["ignition"], states=design["states"],
             power=dict(powered=["light"], empty=[]))
    c["probes"]["palm_r"] = c["probes"].pop("hand_r")
    light = c["actions"]["light"] = design["actions"]["light"]
    light.pop("pose")
    del c["actions"]["press"]
    c["actions"]["draw"].update(final="cold")
    c["actions"]["stow"].update(initial="cold")
    quench = c["actions"]["tap"]
    quench.update(initial="lit", final="cold", cell="either")
    quench["steps"][1].update(stop=["flame", "firelight"], markers=["flame"])
    for name, a in c["actions"].items():
        if name != "light":
            a["game_action"] = "lamp_"+name
            a["holds"][0].update(probe="palm_r", part="wrap")
            a["interrupt"].update(before=a["initial"], after=a["final"])
            a["steps"][1].update(state=a["final"])
    c["parts"] = dict(wrap=c["parts"]["handle"],
                      press=dict(c["parts"]["button"], node="Switch pad", surface="Switch pad",
                                 range=[0, 3]))
    for i, name in enumerate(("cell", "coil", "lead", "guard", "gap", "wick")):
        node = design["parts"][name]["node"]
        c["parts"][name] = dict(c["parts"]["wrap"], node=node, surface=node,
                                pivot_m=[.09+.03*i, 0, 0])
    c["model_nodes"] = [p["node"] for p in c["parts"].values()] + ["grip_r", "Wick tip",
                                                                   "Wick side", "Arm"]
    # Keep the same body palette, re-author the thumb and publish it independently.
    manifest = load(root/"hand.body_rig.manifest.json")
    rename = {}
    for row in rows:
        row["item"] = "lamp"
        if row["action"] != "press":
            if row["action"] == "tap":
                row["markers"] = [dict(frame=4, kind="flame")]
            continue
        old = row["clip"]
        clip = rename[old] = light["clips"][row["style"]][row["variant"]]
        row.update(action="light", clip=clip, last=132, pivots=[],
                   markers=[dict(frame=s["window"][0], kind=k)
                            for s in light["steps"] for k in s.get("markers", [])])
    times = [i/60 for i in (0, 14, 23, 118, 132)]
    thumb = [x for z in (.03, 0, .003, .003, .02) for x in (.05, 0, z)]
    for entry in manifest["clips"]:
        old = entry["file"].split(".")[1]
        if old in rename:
            raw = bytearray((root/entry["file"]).read_bytes())
            struct.pack_into("<f", raw, 12, times[-1])
            struct.pack_into("<20f", raw, 36, *times, *thumb)
            entry["file"] = "hand."+rename[old]+".lanim"
            (root/entry["file"]).write_bytes(raw)
            entry["sha256"] = digest(root/entry["file"])
    manifest["clips"].sort(key=lambda e: e["file"])
    (root/c["inputs"]["manifest"]).write_bytes(canonical_bytes(manifest))
    c["manifest_sha256"] = digest(root/c["inputs"]["manifest"])
    save(root/c["inputs"]["actions_source"], dict(schema="actions.v1", entries=rows))
    c["actions_source_sha256"] = digest(root/c["inputs"]["actions_source"])
    save(root/c["inputs"]["actions"], dict(schema="actions.v1", entries=rows,
                                            manifest_sha256=c["manifest_sha256"]))
    c["actions_sha256"] = digest(root/c["inputs"]["actions"])
    for role in ("model", "actor"):
        path = root/c["inputs"][role]
        raw = path.read_bytes()
        size, = struct.unpack_from("<I", raw, 12)
        g, blob = json.loads(raw[20:20+size]), bytearray(raw[28+size:])
        actor = role == "actor"
        prefix = "lamp." if actor else ""
        for n in g["nodes"]:
            n["name"] = n["name"].replace("bell", "lamp").replace("Pad", "Switch pad")
        for name in ("cell", "coil", "lead", "guard", "gap", "wick"):
            part = c["parts"][name]
            parent = g["nodes"][0] if actor else g["scenes"][0]
            parent["children" if actor else "nodes"].append(len(g["nodes"]))
            n = dict(name=prefix+part["node"], mesh=0, translation=part["pivot_m"])
            g["nodes"].append(n)
            if name == "wick":
                n["children"] = [len(g["nodes"]), len(g["nodes"])+1]
                g["nodes"].extend([dict(name=prefix+"Wick tip"), dict(name=prefix+"Wick side")])
        if actor:
            for anim in g["animations"]:
                if anim["name"] not in rename:
                    continue
                anim["name"] = rename[anim["name"]]
                anim["channels"].pop()
                anim["samplers"].pop()
                for i, sampler in enumerate(anim["samplers"]):
                    values = thumb if i else [x for z in (0, 0, .003, .003, 0)
                                              for x in (.05, 0, z)]
                    for key, data, width in (("input", times, 1), ("output", values, 3)):
                        sampler[key] = len(g["accessors"])
                        g["accessors"].append(dict(bufferView=len(g["bufferViews"]), count=5,
                                                   type="SCALAR" if width == 1 else "VEC3",
                                                   componentType=5126))
                        g["bufferViews"].append(dict(buffer=0, byteOffset=len(blob),
                                                     byteLength=4*len(data)))
                        blob.extend(struct.pack("<"+"f"*len(data), *data))
        write_glb(path, g, blob)
        c[role+"_sha256"] = digest(path)
    for tex in particle["textures"]:
        path = root/tex["path"]
        path.parent.mkdir(exist_ok=True)
        tex["size"] = [2, 2]
        path.write_bytes(miniature_texture(tex["layers"]))
        tex["sha256"] = digest(path)
    save(root/"flame.json", particle)
    c["effects"] = design["effects"]
    c["effects"]["flame"]["profile"] = particle["id"]
    c["effects"]["fire_burn"] = dict(kind="sound", socket="Wick tip", attached_to="flame")
    resources = {}
    for key, spec in c["effects"].items():
        if spec["kind"] == "sound":
            file = "burn.wav" if key == "fire_burn" else "ring.wav"
            if file == "burn.wav":
                (root/file).write_bytes((root/"ring.wav").read_bytes())
        else:
            file = key+".json"
            if spec["kind"] == "particle" and spec.get("flame") and key != "flame":
                flame_burst(root, key)
            elif key != "flame":
                metric = "count" if spec["kind"] == "particle" else "lumens"
                save(root/file, dict(id=key, kind=spec["kind"], parameters={metric: 3}))
        spec["sha256"] = digest(root/file)
        resources[key] = dict(spec, file=file)
    bindings, cues = {}, {}
    for name, a in c["actions"].items():
        binding = dict(a, action=name, pose=a.get("pose", {}))
        bindings[binding.pop("game_action")] = binding
        cues[name] = []
        for step in a["steps"]:
            for op in ("stop", "start"):
                for key in step.get(op, []):
                    event = dict(step=step["id"], frame=step["window"][0], op=op, effect=key,
                                 socket=c["effects"][key]["socket"])
                    if op == "start" and c["effects"][key].get("flame"):
                        event.update(ignite=step["ignite"])
                    cues[name].append(event)
    (root/"drawing.txt").write_bytes(b"Press the red switch. The coil lights the wick.\n")
    c["design"][0]["sha256"] = digest(root/"drawing.txt")
    save(root/"lamp.json", c)
    w = {k: c[k] for k in ("carry", "states", "controls", "ignition", "power", "failures")}
    assets = {k: digest(root/path) for k, path in c["inputs"].items() if k != "wiring"}
    save(root/c["inputs"]["wiring"], dict(w, schema="item_bindings.v1", item="lamp",
         contract_sha256=digest(root/"lamp.json"), assets=assets, effects=resources,
         bindings=bindings, cues=cues))
    return c


if __name__ == "__main__":
    import argparse

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, help="new directory for the synthetic bell")
    destination = parser.parse_args().directory
    destination.mkdir(parents=True)
    author(destination)
    author(destination, broken=True)
