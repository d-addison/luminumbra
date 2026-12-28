"""Independent contract checks. Missing prerequisites fail the requesting rule."""

import numpy as np

from item_profiles import action_set_rule, adapter, clips
from item_geometry import (MIN_AREA_MM2, MIN_WIDTH_MM, Invalid, Pose, Scene, clip_poses,
                           displacement, norm, require, rotation, same_mesh, surface_size)


def sources(check):
    for i, pin in enumerate(check.c["design"]):
        path = pin["file"]
        check.focus(path, f"design[{i}].sha256")
        try:
            data = check.files.read(path)
            require(data, "empty design")
            check.equal(pin["sha256"], check.files.hashes[path])
        except check.errors as exc:
            check.error(exc)


def features(check):
    c = check.c
    steps = [(k, a, s) for k, a in c.get("actions", {}).items() for s in a["steps"]]
    used = {f for _, _, s in steps for f in s["uses"]}
    cited = {f for _, _, s in steps for f in s.get("references", [])}
    for name, record in c["features"].items():
        check.focus(check.name, "features."+name)
        links = set(record) - {"description"}
        require(len(links) == 1, "bind feature to one control, part, effect, marker or decoration")
        kind, = links
        target = record[kind]
        if "actions" not in c:
            continue
        if kind == "decorative":
            require(name not in used, "decorative feature used")
            continue
        if name not in used:
            check.fail({kind: target}, "no matching use in any step")
        for action, a, s in steps:
            if name not in s["uses"]:
                continue
            if kind == "control":
                supported = target in c["controls"] and s.get("control") == target
            elif kind == "effect":
                edges = s.get("start", []) + s.get("stop", [])
                supported = target in c["effects"] and target in edges
            elif kind == "marker":
                supported = target in s.get("markers", [])
            else:
                parts = set(s.get("moves", {}))
                if "control" in s:
                    parts.add(c["controls"][s["control"]]["part"])
                if "touch" in s:
                    parts.add(s["touch"]["part"])
                parts.update(h["part"] for h in a["holds"]
                             if h["window"][0] < s["window"][1] and h["window"][1] > s["window"][0])
                if "ignite" in s:
                    cause = c["ignition"][s["ignite"]]
                    parts.update([cause["part"], *cause.get("circuit", []),
                                  *cause.get("mechanism", [])])
                supported = target in c["parts"] and target in parts
            if not supported:
                check.fail({kind: target}, "step does not operate the feature",
                           step=action+"."+s["id"], part=name, cause="unbacked use")
    for name in sorted((used | cited) - c["features"].keys()):
        check.fail("accepted design feature", name, field="features."+name)


def change_effects(c, active, step):
    effects = c["effects"]
    begin, end = step.get("start", []), step.get("stop", [])
    require(set(begin + end) <= effects.keys(), "undeclared effect")
    require(not any("attached_to" in effects[e] for e in begin+end),
            "attached audio is dispatched by its owner")
    require(set(end) <= active, "inactive effect stop")
    active.difference_update(end)
    require(not active.intersection(begin), "duplicate start")
    exclusive(c, active.union(begin))
    active.update(e for e in begin if not effects[e].get("oneshot"))
    markers = step.get("markers", [])
    sound = any(effects[k]["kind"] == "sound" for k in begin)
    flame = any(effects[k].get("flame") for k in begin + end)
    require(sound == ("sound" in markers), "sound marker/start mismatch")
    require(flame == ("flame" in markers), "flame marker/edge mismatch")


def spring_return(c, step):
    if "control" not in step:
        return False
    ctrl = c["controls"][step["control"]]
    key = ctrl["part"]
    move = step.get("moves", {}).get(key)
    return bool(ctrl["spring"] and move is not None and move[1] == c["parts"][key]["rest"])


def driven(c, step):
    """Every control stroke other than a spring returning to rest is driven."""
    if "control" not in step:
        return False
    ctrl = c["controls"][step["control"]]
    key = ctrl["part"]
    move = step.get("moves", {}).get(key)
    return move is not None and not spring_return(c, step)


def control_sequence(c, action):
    """Starts occur at the first frame of a step. Travel completes at its last."""
    pairs = dict(action.get("effect_controls", {}))
    starts = {e for step in action["steps"] for e in step.get("start", [])}
    require(pairs.keys() <= starts and set(pairs.values()) <= c["controls"].keys(),
            "unused or unknown effect control")
    for cause in c.get("ignition", {}).values():
        if "control" in cause and cause["heat"] in starts:
            require(pairs.setdefault(cause["heat"], cause["control"]) == cause["control"],
                    "heat control disagrees with ignition")
    contacted, completed, uncontacted = set(), set(), set()
    for step in action["steps"]:
        key = step.get("control")
        stroke = driven(c, step)
        if stroke:
            require(step["kind"] == "travel",
                    "release motion is only permitted for spring returns")
            completed.discard(key)
            if key not in contacted:
                uncontacted.add(key)
        if step["kind"] == "contact" and key:
            completed.discard(key)
            contacted.add(key)
        for effect in step.get("start", []):
            control = pairs.get(effect, key)
            if control:
                require(key in (None, control) and control in completed,
                        f"{effect} needs contact and completed {control} travel before start")
        if stroke and key in contacted:
            completed.add(key)
        if step["kind"] == "release":
            contacted.discard(key)
    require(not uncontacted, "driven control travel requires prior contact")


def ignition(c, action, step, active, pose, previous):
    flames = [e for e in step.get("start", []) if c["effects"][e].get("flame")]
    if not flames:
        require("ignite" not in step, "ignition without flame start")
        return
    require("ignite" in step, "flame needs a declared ignition cause")
    cause = c["ignition"][step["ignite"]]
    require(cause["part"] in c["parts"] and
            all(c["effects"][e].get("part") == cause["part"] for e in flames),
            "ignition must act on the burning part")
    if "transfer" in cause:
        old = cause["transfer"]
        require(set(cause) == {"part", "transfer"} and old in active and
                old in step.get("stop", []) and c["effects"][old].get("flame") and
                old not in flames, "transfer needs a burning predecessor")
        return
    props = set(action["required_props"])
    for other in action["steps"]:
        props.update(other.get("required_props", []))
    if "prop" in cause:
        near = step.get("near", {})
        require(set(cause) == {"part", "prop"} and props == {cause["prop"]} and
                near.get("prop") == cause["prop"] and
                adapter(c).allow_external(action) and "control" not in step,
                "external ignition needs measured proximity to its sole declared source")
        return
    path = "mechanism" if "mechanism" in cause else "circuit"
    require(set(cause) == {"part", "control", path, "heat"} and not props,
            "internal ignition needs a complete source path and no props")
    key = cause["control"]
    ctrl = c["controls"][key]
    part = ctrl["part"]
    heat = cause["heat"]
    source = c["effects"][heat]
    members = cause[path]
    require(set(members) <= c["parts"].keys() and
            (source["socket"] in {c["parts"][k]["node"] for k in members} or
             source.get("part") in members) and
            not source.get("flame"), "missing heat source on ignition path")
    if path == "circuit":
        adapter(c).circuit(action, source)
    else:
        require(source["kind"] in ("light", "particle"), "expected mechanical spark or heat")
    pressed = [i for i, s in enumerate(previous) if s.get("control") == key and driven(c, s)]
    if path == "circuit":
        require(pressed and step.get("control") == key and
                abs(abs(pose[part]-c["parts"][part]["rest"])-ctrl["travel"]) < .0001 and
                all(s.get("control") == key for s in previous[pressed[-1]:]) and
                heat in active and
                any(heat in s.get("start", []) for s in previous[pressed[-1]+1:]),
                "ignition needs a wired, held stroke and live heat after the stroke")
    else:
        stroke = previous[pressed[-1]:] if pressed else []
        starts = [i for i, s in enumerate(stroke) if heat in s.get("start", [])]
        require(starts and starts[-1] > 0, "mechanical heat must start after a stroke")
        emitted = starts[-1]
        flight = stroke[emitted+1:]
        # The hand drives the mechanism until emission. A transient spark
        # can bridge the release itself, but cannot survive an idle gap.
        release = len(flight) == 1 and flight[0]["kind"] == "release"
        require(all(s.get("control") == key for s in stroke[:emitted]) and
                all(s.get("control", key) == key for s in stroke[emitted:]) and
                (stroke[emitted].get("control") == key or stroke[emitted]["kind"] == "release") and
                (heat in active or (source.get("oneshot") and (not flight or release))),
                "ignition needs an operated mechanism stroke and live heat or sparks")


def sequence(check):
    c = check.c
    actions, states = c["actions"], c["states"]
    check.focus(check.name, "service_rate")
    require(not c["service_clips"] or "service_rate" in c, "service clips need service_rate")
    seen_controls, games = set(), set()
    seen_clips = set()
    seen_states = set()
    for name, style, variant, clip in clips(c):
        check.focus(check.name, f"actions.{name}.clips.{style}.{variant}")
        require(clip.casefold() not in seen_clips, "duplicate clip name")
        seen_clips.add(clip.casefold())
    for name, effects_for_state in states.items():
        check.focus(check.name, "states."+name)
        require(set(effects_for_state) <= c["effects"].keys(), "undeclared state resource")
        require(not any(c["effects"][k].get("oneshot") or "attached_to" in c["effects"][k]
                        for k in effects_for_state),
                "one-shot in persistent state")
        exclusive(c, effects_for_state)
    check.focus(check.name, "effects")
    for key, spec in c["effects"].items():
        check.focus(check.name, "effects."+key)
        require("part" not in spec or spec["part"] in c["parts"], "effect references unknown part")
        require(not spec.get("flame") or (spec["kind"] in ("light", "particle") and
                spec.get("part") in c["parts"]), "flame needs a visual effect on a part")
        if "attached_to" in spec:
            owner = c["effects"][spec["attached_to"]]
            require(spec["kind"] == "sound" and owner["kind"] == "particle" and
                    owner["socket"] == spec["socket"], "invalid attached audio owner")
    adapter(c).conditions(check)
    check.focus(check.name, "failures")
    for k, failure in c["failures"].items():
        if failure.get("action") and failure["action"] not in actions:
            check.fail("defined action", failure["action"], field=f"failures.{k}.action")
    for key, ctrl in c["controls"].items():
        check.focus(check.name, "controls."+key)
        part = c["parts"][ctrl["part"]]
        lo, hi = part["range"]
        require(ctrl["probe"] in c["probes"] and 0 < ctrl["travel"] <= hi-lo+.00001,
                "unknown probe or impossible control travel")
    for name, a in actions.items():
        check.focus(check.name, "actions."+name, name)
        steps = a["steps"]
        control_sequence(c, a)
        first, last = steps[0]["window"][0], steps[-1]["window"][1]
        previous = first
        state = a["initial"]
        active = set(states[state])
        seen = set()
        pose = {k: p["rest"] for k, p in c["parts"].items()}
        pose.update(a.get("pose", {}))
        pending = {key for key, ctrl in c["controls"].items()
                   if ctrl["spring"] and pose[ctrl["part"]] != c["parts"][ctrl["part"]]["rest"]}
        require(a["game_action"] not in games, "duplicate registration")
        games.add(a["game_action"])
        require(first < last <= first + 60*a["rate"], "invalid duration")
        require(state in states and a["final"] in states, "unknown end state")
        seen_states.update((state, a["final"]))
        require(set(pose) == set(c["parts"]), "unknown starting part")
        for key, value in pose.items():
            lo, hi = c["parts"][key]["range"]
            require(lo <= value <= hi, "starting pose outside range")
        for hold in a["holds"]:
            start, end = hold["window"]
            require(first <= start < end <= last and hold["probe"] in c["probes"] and
                    hold["part"] in c["parts"], "unknown or out-of-window hold")
        for index, s in enumerate(steps):
            sid = s["id"]
            check.focus(check.name, f"actions.{name}.steps.{sid}", name+"."+sid)
            start, end = s["window"]
            require(sid not in seen and previous == start < end, "duplicate or unordered step")
            seen.add(sid)
            previous = end
            ignition(c, a, s, active, pose, steps[:index])
            change_effects(c, active, s)
            if "state" in s:
                require(s["state"] in states, "unknown step state")
                state = s["state"]
                seen_states.add(state)
                require(set(states[state]) <= active, "state entered without its effects")
            contacts_at_step = set()
            if "touch" in s:
                require(s["touch"]["part"] in c["parts"], "unknown touch surface")
                contacts_at_step.add(s["touch"]["probe"])
            if "near" in s:
                require(s["near"]["prop"] in a["required_props"] + s.get("required_props", []),
                        "undeclared source of contact")
            if "control" in s:
                contacts_at_step.add(c["controls"][s["control"]]["probe"])
            contacts_at_step.update(h["probe"] for h in a["holds"]
                                    if h["window"][0] < end and h["window"][1] > start)
            hands = {c["probes"][n]["hand"] for n in contacts_at_step}
            require(hands <= set(a["required_hands"]) and
                    not hands.intersection(a["forbidden_hands"]), "wrong hand")
            if "required_hands" in s:
                require(hands == set(s["required_hands"]), "missing step hand")
            require(not hands.intersection(s.get("forbidden_hands", [])),
                    "forbidden step hand")
            if s["kind"] == "state":
                require("state" in s, "missing state transition")
            moves = s.get("moves", {})
            if s["kind"] == "travel":
                require(moves, "travel without motion")
            if "control" in s:
                key = s["control"]
                ctrl = c["controls"][key]
                part = ctrl["part"]
                if s["kind"] in ("travel", "release") and part in moves:
                    begin, finish = moves[part]
                    require(abs(abs(finish-begin) - ctrl["travel"]) < .0001,
                            "stroke disagrees with control travel")
                    seen_controls.add(key)
                    if s["kind"] == "release":
                        require(ctrl["spring"] and finish == c["parts"][part]["rest"] and
                                key in pending, "release motion is only permitted for spring returns")
                        pending.remove(key)
                    elif ctrl["spring"]:
                        if finish == c["parts"][part]["rest"]:
                            require(key in pending, "spring did not return to rest")
                            pending.remove(key)
                        else:
                            pending.add(key)
                elif s["kind"] == "travel" or (s["kind"] == "release" and key in pending):
                    raise Invalid("control stroke missing")
            for part, (begin, finish) in moves.items():
                p = c["parts"][part]
                lo, hi = p["range"]
                require(p["motion"] != "fixed" and lo <= finish <= hi and begin != finish and
                        pose[part] == begin, "discontinuous, stationary or out-of-range travel")
                commands = {k for k, v in c["controls"].items() if v["part"] == part}
                require(not commands or (s.get("control") in commands and
                                         s["kind"] in ("travel", "release")),
                        "unattended control motion")
                pose[part] = finish
        check.focus(check.name, f"actions.{name}.interrupt", name)
        require(not pending, "unreleased spring control")
        check.equal(a["final"], state, field=f"actions.{name}.final")
        interrupt = a["interrupt"]
        check.names(states[a["final"]], active, field=f"actions.{name}.effects")
        require(interrupt["commit"] in seen and interrupt["before"] == a["initial"] and
                interrupt["after"] == a["final"], "inconsistent interruption point or state")
        seen_states.update([interrupt["before"], interrupt["after"]])
    check.names(states, seen_states, field="states.used", step="")
    check.names(c["controls"], seen_controls, field="controls.used", step="")
    check.focus(check.name, "carry")
    carry = c["carry"]
    transfers = carry.get("mode", "transfer") == "transfer"
    if transfers:
        require(not states[carry["stored"]], "stored state has active effects")
    declared = {s["ignite"] for a in actions.values() for s in a["steps"] if "ignite" in s}
    check.names(c.get("ignition", {}), declared, field="ignition")
    seeded = set()
    for _ in range(len(declared)+1):
        for a in actions.values():
            for s in a["steps"]:
                if "ignite" in s:
                    cause = c["ignition"][s["ignite"]]
                    if "transfer" not in cause or cause["transfer"] in seeded:
                        seeded.update(e for e in s["start"] if c["effects"][e].get("flame"))
    check.names([e for e, spec in c["effects"].items() if spec.get("flame")], seeded,
                field="ignition.reachable")
    if not transfers:
        return
    stored = carry["stored"]
    draw_name = carry["draw"].get("action", "draw")
    stow_name = carry["stow"].get("action", "stow")
    require(draw_name != stow_name, "draw and stow must be distinct actions")
    for key in ("draw", "stow"):
        check.focus(check.name, "carry."+key, key)
        t = carry[key]
        a = actions[t.get("action", key)]
        if key == "draw":
            check.equal(stored, a["initial"])
            require(a["final"] != stored, "draw must end in a held state")
        else:
            require(a["initial"] != stored, "stow must start in a held state")
            check.equal(stored, a["final"])
        require(0 < t["contact"] < t["clear"] < t["ready"], "invalid transfer order")
        steps = {s["id"]: s for s in a["steps"]}
        contact, clear = t.get("contact_step", "contact"), t.get("clear_step", "clear")
        require(contact in steps and clear in steps, "invalid transfer contact or clear step")
        require(a["steps"][0]["window"][0] == 0 and a["interrupt"]["commit"] == contact
                and "link" in steps[contact].get("markers", []) and
                steps[contact]["window"][0] < steps[clear]["window"][0], "missing custody link")
        require(sum(s.get("markers", []).count("link") for s in a["steps"]) == 1,
                "transfer needs exactly one link")
        cur = a["initial"]
        for s in a["steps"]:
            if s["id"] == contact:
                if key == "draw":
                    require(cur == stored and "state" in s and s["state"] != stored,
                            "draw ownership link must transfer from stored to held")
                else:
                    require(cur != stored and s.get("state") == stored,
                            "stow ownership link must transfer from held to stored")
                cur = s["state"]
            elif "state" in s:
                cur = s["state"]
                before = s["window"][0] < steps[contact]["window"][0]
                if key == "draw":
                    require((cur == stored) if before else (cur != stored),
                            "draw custody changed outside link")
                else:
                    require((cur != stored) if before else (cur == stored),
                            "stow custody changed outside link")
        frame = steps[contact]["window"][0]
        require(any(h["socket"] == carry["mount"] and h["window"][0] <= frame <= h["window"][1]
                    and c["probes"][h["probe"]]["hand"] in a["required_hands"]
                    for h in a["holds"]), "missing hand hold at transfer")
        ticks = carry["tick_rate"]
        for edge, frame in (("contact", steps[contact]["window"][0]),
                            ("clear", steps[clear]["window"][0]),
                            ("ready", a["steps"][-1]["window"][1])):
            require(2*abs(frame*ticks - t[edge]*a["rate"]) <= ticks,
                    "transfer steps disagree with custody ticks")


def model(check):
    c = check.c
    scene = check.scene("model")
    path = c["inputs"]["model"]
    check.equal(c.get("model_sha256", "approved model digest"), check.files.hashes[path],
                field="model_sha256")
    check.names(c["model_nodes"], scene.nodes, field="nodes")
    levels = c.get("lod_nodes", [])
    indices = [i for i in range(len(scene.doc["scenes"])) if i != scene.index]
    require(len(levels) == len(indices) + scene.lod_count, "undeclared alternate scene")
    seen = set(scene.names)
    for offset, level in enumerate(levels):
        if scene.lod_count:
            other = Scene(check.files.read(path), lod=offset+1)
        else:
            other = Scene(check.files.read(path), indices[offset])
        seen.update(other.names)
        check.names(level, other.nodes, field=f"lod_nodes[{offset}]")
        for name, node in other.nodes.items():
            if "mesh" in node:
                other.triangles(name)
        for clip, animation in other.animations.items():
            if any(ch["target"].get("node") in other.names for ch in animation["channels"]):
                for _ in clip_poses(other, clip, c.get("service_rate", 240)):
                    pass
    require(len(seen) == len(scene.doc["nodes"]), "unlisted model nodes")
    if "model_frame" in c:
        frame = c["model_frame"]
        require(scene.parents[frame] is None and np.allclose(scene.trs[frame]["scale"], 1),
                "invalid model frame")
    parts = c["parts"]
    require(len({p["node"] for p in parts.values()}) == len(parts), "aliased part nodes")
    for key, p in parts.items():
        node, surface = p["node"], p["surface"]
        check.focus(c["inputs"]["model"], f"nodes.{node}")
        try:
            trs = scene.trs[node]
            parent = parts[p["parent"]]["node"] if p["parent"] else c.get("model_frame")
            actual_parent = scene.parents[node]
            while actual_parent is not None and actual_parent != parent:
                require("mesh" not in scene.nodes[actual_parent] and
                        all(v["node"] != actual_parent for v in parts.values()),
                        "unexpected intervening part")
                actual_parent = scene.parents[actual_parent]
            check.equal(parent, actual_parent, field=f"nodes.{node}.parent")
            require(scene.ancestor(surface, node), "surface outside part")
            require("skin" not in scene.nodes[surface], "item contact requires rigid geometry")
            tri = scene.morphed(surface)
            a, b, d = tri.transpose(1, 0, 2)
            tri = tri[norm(np.cross(b-a, d-a)) > 1e-13]
            area, width = surface_size(tri)
            if area < MIN_AREA_MM2 or width < MIN_WIDTH_MM:
                check.fail({"minimum_mm2": MIN_AREA_MM2, "minimum_width_mm": MIN_WIDTH_MM},
                           {"area_mm2": area, "width_mm": width},
                           field=f"nodes.{surface}.area")
            ancestor = surface
            while ancestor is not None:
                scale = scene.trs[ancestor]["scale"]
                if not np.allclose(scale, 1):
                    check.fail([1, 1, 1], scale.tolist(), field=f"nodes.{ancestor}.scale")
                    break
                ancestor = scene.parents[ancestor]
            if len(tri) and ancestor is None and (
                    p["motion"] != "fixed" or "surface_radius_mm" in p):
                points = tri.reshape(-1, 3)
                frame = surface
                while frame != node:
                    local = scene.trs[frame]
                    points = points @ rotation(local["rotation"]).T + local["translation"]
                    frame = scene.parents[frame]
                radius = float(norm(points).max())*1000
                control = any(ctrl["part"] == key for ctrl in c["controls"].values())
                limit = p.get("surface_radius_mm", 150 if control else 300)
                if radius > limit:
                    check.fail({"radius_mm": limit}, {"radius_mm": radius},
                               field=f"nodes.{node}.surface.{surface}")
            if p["motion"] == "bow":
                require(node == surface and node in scene.bends, "missing bend geometry")
            axis, lo, hi = np.array(p["axis"]), *p["range"]
            rest = p["rest"]
            require(abs(norm(axis)-1) < .0001 and lo <= rest <= hi, "invalid axis or rest")
            require((lo == hi == 0) if p["motion"] == "fixed" else lo < hi, "invalid limits")
            axis = axis/norm(axis)
            position = np.array(p["pivot_m"], dtype=float)
            angle = 0
            if p["motion"] == "slide":
                position += axis*rest/1000
            if p["motion"] == "turn":
                angle = np.radians(rest/2)
            q = np.append(axis*np.sin(angle), np.cos(angle))
            if norm(position - trs["translation"]) > .00005:
                check.fail(position.tolist(), trs["translation"].tolist(),
                           field=f"nodes.{node}.translation")
            if p["motion"] == "turn":
                require(abs(float(q @ trs["rotation"])) >= np.cos(np.radians(.025)),
                        "incorrect rest orientation")
        except check.errors as exc:
            check.error(exc)
    sockets = {c["carry"]["mount"]} | {e["socket"] for e in c["effects"].values()}
    for key, effect in c["effects"].items():
        if "part" in effect:
            check.focus(path, f"effects.{key}.socket", key)
            try:
                require(scene.ancestor(effect["socket"], parts[effect["part"]]["node"]),
                        "effect socket outside its part")
            except check.errors as exc:
                check.error(exc)
    for name, action in c["actions"].items():
        sockets.update(h["socket"] for h in action["holds"])
        for step in action["steps"]:
            if "near" in step:
                socket = step["near"]["socket"]
                sockets.add(socket)
                if "ignite" in step:
                    target = c["ignition"][step["ignite"]]["part"]
                    check.focus(path, "nodes."+socket, name+"."+step["id"])
                    try:
                        require(scene.ancestor(socket, parts[target]["node"]),
                                "ignition proximity socket outside burning part")
                    except check.errors as exc:
                        check.error(exc)
    check.focus(path, "nodes")
    for name in sorted(sockets - scene.nodes.keys()):
        check.fail("item socket", "absent", field="nodes."+name)
    for name, node in scene.nodes.items():
        if "mesh" in node:
            check.focus(c["inputs"]["model"], "nodes."+name+".mesh")
            try:
                scene.triangles(name)
            except check.errors as exc:
                check.error(exc)


def bindings(check):
    c = check.c
    source, scene = check.scene("model"), check.scene("actor")
    root = c["id"]
    require(root in scene.nodes, "missing attachment root")
    require(len(scene.doc["scenes"]) == 1 and len(scene.names) == len(scene.doc["nodes"]),
            "actor must use a single complete scene")
    check.equal(c.get("actor_sha256", "approved actor digest"),
                check.files.hashes[c["inputs"]["actor"]], field="actor_sha256")
    mounts = {a["grip"] for a in c["actions"].values()}
    require(scene.parents[root] in mounts and "mesh" not in scene.nodes[root],
            "item must be attached to a declared grip")
    require(all(not scene.ancestor(n, root) for n in mounts), "item cannot own actor grip")
    joints = scene.body_joints(c["body_meshes"])
    for key, p in c["probes"].items():
        check.focus(c["inputs"]["actor"], f"nodes.{p['node']}", key)
        try:
            require(norm(np.asarray(p["offset_m"])) <= .15, "anatomical offset too large")
            require(p["node"] in joints or (p["node"] in c["body_meshes"] and
                    "skin" not in scene.nodes[p["node"]]),
                    "probe needs an effective skin influence or rigid hand")
            require(not scene.ancestor(p["node"], root), "probe mounted on item")
            if p["node"] not in joints:
                scene.triangles(p["node"])
        except check.errors as exc:
            check.error(exc)
    for name in c["body_meshes"]:
        check.focus(c["inputs"]["actor"], "nodes."+name, "body")
        try:
            require("mesh" in scene.nodes[name] and not scene.ancestor(name, root),
                    "invalid body mesh")
        except check.errors as exc:
            check.error(exc)
    for name, original in source.nodes.items():
        node = root+"."+name
        check.focus(c["inputs"]["actor"], "nodes."+node)
        try:
            target = scene.nodes[node]
            parent = source.parents[name]
            check.equal(root if parent is None else root+"."+parent, scene.parents[node])
            require(("mesh" in original) == ("mesh" in target), "missing or extra geometry")
            require(source.trs[name].keys() == scene.trs[node].keys(),
                    "missing or extra attachment transform or morph weights")
            for key, value in source.trs[name].items():
                other = scene.trs[node][key]
                if key == "rotation" and value @ other < 0:
                    other = -other
                if value.shape != other.shape or not np.allclose(
                        value, other, atol=.000001, rtol=0):
                    check.fail(value.tolist(), other.tolist(), field=f"nodes.{node}.{key}")
            if "mesh" in original:
                require(same_mesh(source, scene, name, node), "different attachment geometry")
        except check.errors as exc:
            check.error(exc)
    check.focus(c["inputs"]["actor"], "attachment")
    check.names([root+"."+n for n in source.nodes],
                [n for n in scene.nodes if n != root and scene.ancestor(n, root)],
                field="attachment.children")


def inventory(check):
    c = check.c
    expected = {clip for _, _, _, clip in clips(c)}
    check.focus(check.name, "body_clips")
    require(not expected.intersection(c["body_clips"]), "body/action clip collision")
    for role, names in (("actor", expected.union(c["body_clips"])), ("model", c["service_clips"])):
        try:
            scene = check.scene(role)
        except check.errors as exc:
            check.error(exc)
            continue
        check.names(names, scene.animations, file=c["inputs"][role], field="animations")
        for clip in sorted(scene.animations):
            check.focus(c["inputs"][role], "animations."+clip)
            try:
                rate = c.get("service_rate", 240) if role == "model" else 240
                for _ in clip_poses(scene, clip, rate):
                    pass
            except check.errors as exc:
                check.error(exc)
    if "legacy" in c["inputs"]:
        legacy = check.document("legacy")
        for row in legacy["clips"]:
            name = row["clip"]
            if name.startswith(c["id"]+"_") and name not in expected:
                check.fail("declared clip", name, field="clips."+name)


def mount_drift(pose, root, socket):
    """Measure the attachment point in the parent grip frame, including a sliding bed."""
    rest = np.zeros(3)
    posed = np.zeros((len(pose.frames), 3))
    node = socket
    while True:
        bind = pose.scene.trs[node]
        rest = rotation(bind["rotation"]) @ (bind["scale"]*rest) + bind["translation"]
        r = rotation(pose.get(node, "rotation"))
        posed = (r @ (pose.get(node, "scale")*posed)[:, :, None])[:, :, 0]
        posed += pose.get(node, "translation")
        if node == root:
            return norm(posed-rest)*1000
        node = pose.scene.parents[node]
        require(node is not None, "mount outside attachment")


def grip_station(c, action, pose):
    """Use the action's own held station even when the other hand also holds the mount."""
    socket = action["grip"]
    holds = [h for h in action["holds"] if h["socket"] == socket]
    if not holds:
        socket = c["carry"]["mount"]
        holds = [h for h in action["holds"] if h["socket"] == socket]
    windows = [pose.window(h["window"]) for h in (holds or action["holds"])]
    mask = np.logical_or.reduce(windows) if windows else np.ones(len(pose.frames), bool)
    return socket, holds, mask


def rigid_rotation(r, name):
    require((np.linalg.det(r) > 0).all() and
            np.allclose(r.transpose(0, 2, 1) @ r, np.eye(3), atol=1e-5, rtol=0),
            name+" needs a proper rigid world transform")


def storage_window(pose, c, action):
    carry = c["carry"]
    for mode in ("draw", "stow"):
        transfer = carry.get(mode)
        if transfer and action is c["actions"].get(transfer.get("action", mode)):
            link = transfer.get("contact_step", "contact")
            step = next((s for s in action["steps"] if s["id"] == link), None)
            require(step is not None, f"invalid transfer contact_step {link}")
            frame = step["window"][0]
            return (pose.frames <= frame if mode == "draw" else pose.frames >= frame), frame
    return np.zeros(len(pose.frames), dtype=bool), None


def check_storage(pose, c, action, stored, boundary):
    # Both owners include the link sample, so their transforms must meet there.
    local = pose.world(c["id"])[stored]
    frame = c["carry"].get("storage_frame")
    if frame:
        require(frame in pose.scene.nodes, "unknown storage frame")
        require(not pose.scene.ancestor(frame, c["id"]), "storage frame mounted on item")
        hands = set(action["required_hands"]) | {
            c["probes"][h["probe"]]["hand"] for h in action["holds"]}
        forbidden = {action["grip"], pose.scene.parents[c["id"]]} | {
            p["node"] for p in c["probes"].values() if p["hand"] in hands}
        require(all(not pose.scene.ancestor(frame, node) for node in forbidden if node),
                "storage frame attached to active grip or holding hand")
        storage = pose.world(frame)[stored]
        rigid_rotation(storage[:, :3, :3], "storage frame")
        local = np.linalg.inv(storage) @ local
    link = local[pose.frames[stored] == boundary][0]
    require(norm(local[:, :3, 3]-link[:3, 3]).max() <= .00005 and
            np.max(abs(local[:, :3, :3]-link[:3, :3])) <= .0001,
            "item moved in storage or jumped at transfer")


def grip_angles(delta, action, frames, held):
    if not action.get("grip_roll_deg") and "hit_roll_deg" not in action:
        chord = np.linalg.norm(delta-np.eye(3), axis=(1, 2))
        return 2*np.degrees(np.arcsin(np.clip(chord/np.sqrt(8), 0, 1)))
    axis = np.asarray(action["roll_axis"], dtype=float)
    require(abs(norm(axis)-1) <= .00001, "non-unit roll axis")
    axis /= norm(axis)
    require(norm(delta[held] @ axis-axis).max() <= np.radians(.05), "off-axis grip swing")
    side = np.cross(axis, np.eye(3)[abs(axis).argmin()])
    side /= norm(side)
    projected = delta @ side
    twist = np.degrees(np.arctan2(projected @ np.cross(axis, side), projected @ side))
    hits = [s["window"][0] for s in action["steps"] if "hit" in s.get("markers", [])]
    for frame in hits:
        angles = twist[(frames == frame) & held]
        require(len(angles) == 1 and "hit_roll_deg" in action and
                abs((angles[0]-action["hit_roll_deg"]+180) % 360-180) <= .05,
                "wrong grip roll at impact")
    return abs(twist)


def grip_motion(pose, c, action, prefix):
    root = c["id"]
    slide = mount_drift(pose, root, prefix+c["carry"]["mount"])
    delta = rotation(pose.scene.trs[root]["rotation"]).T @ rotation(pose.get(root, "rotation"))
    stored, boundary = storage_window(pose, c, action)
    held = ~stored | (pose.frames == boundary)
    if boundary is not None:
        check_storage(pose, c, action, stored, boundary)
    if action["grip"] != pose.scene.parents[root]:
        socket, _, mask = grip_station(c, action, pose)
        held &= mask
        edges = np.flatnonzero(np.diff(np.r_[False, held, False]))
        station = pose.point(prefix+socket)
        for first, last in edges.reshape(-1, 2):
            grip = pose.world(action["grip"])[first:last]
            r = grip[:, :3, :3]
            rigid_rotation(r, "alternate grip")
            inverse = r.transpose(0, 2, 1)
            offset = station[first:last] - grip[:, :3, 3]
            local = (inverse @ offset[:, :, None])[:, :, 0]
            slide[first:last] = norm(local-local[0])*1000
            relative = inverse @ pose.world(root)[first:last, :3, :3]
            delta[first:last] = relative[0].T @ relative
    angle = grip_angles(delta, action, pose.frames, held)
    return float(slide[held].max()), float(angle[held].max())


def motion(check, pose, action, label, prefix):
    c = check.c
    parts = c["parts"]
    known = {prefix+p["node"] for p in parts.values()}
    moved = set()
    if prefix:
        require(pose.visible(c["id"]).all(), "item hidden in action")
        require(np.allclose(pose.get(c["id"], "scale"), 1), "scaled item root")
        world = pose.world(c["id"])
        rigid_rotation(world[:, :3, :3], "attachment")
        slide, angle = grip_motion(pose, c, action, prefix)
        limit = action.get("grip_slide_mm", 0)
        if slide > limit+.001:
            check.fail({"max_mm": limit}, {"max_mm": slide}, field=label+".mount.translation")
        limit = min(180, action.get("grip_roll_deg", 0)+.05)
        if angle > limit:
            check.fail({"max_degrees": limit}, {"degrees": angle},
                       field=label+".mount.rotation")
        if "min_motion_mm" in action or (c["carry"].get("mode") != "mounted" and
                                        not any(s.get("moves") for s in action["steps"])):
            grip = pose.world(action["grip"])
            positions = grip[:, :3, 3]
            excursion = norm(positions-positions[0]).max()*1000
            rotation_change = abs(grip[:, :3, :3]-grip[0, :3, :3]).max()
            if "min_motion_mm" in action:
                require(excursion >= action["min_motion_mm"], "insufficient body displacement")
            elif len(action["steps"]) > 1 or any(
                    "hit" in s.get("markers", []) for s in action["steps"]):
                require(excursion >= .1 or rotation_change >= .001, "frozen body action")
    for node, path in sorted(pose.tracks):
        if node in known or (prefix and not node.startswith(prefix)):
            continue
        values, bind = pose.get(node, path), pose.scene.trs[node][path]
        if path == "rotation":
            values = np.where((values @ bind < 0)[:, None], -values, values)
        if not np.allclose(values, bind, atol=1e-6, rtol=0):
            check.fail("fixed auxiliary node", "undeclared motion", field=f"{label}.{node}.{path}",
                       part=node, cause="undeclared "+path)
    for key, p in parts.items():
        node = prefix+p["node"]
        field = label+"."+node
        check.focus(check.file, field, label)
        try:
            initial = action.get("pose", {}).get(key) if action else None
            scale = pose.get(node, "scale")
            if not np.allclose(scale, 1, atol=1e-6):
                check.fail([1, 1, 1], {"min": scale.min(axis=0).tolist(),
                                       "max": scale.max(axis=0).tolist()}, field=field+".scale")
                continue
            values = displacement(pose, node, p, initial)
            require(np.isfinite(values).all(), "non-finite travel")
            lo, hi = p["range"]
            if values.min() < lo-.05 or values.max() > hi+.05:
                check.fail([lo, hi], [float(values.min()), float(values.max())],
                           field=field+".range", part=node, cause="range")
                continue
            span = float(np.ptp(values))
            if span >= .05-1e-6 or (action and any(
                    key in step.get("moves", {}) for step in action["steps"])):
                channel = {"turn": "rotation", "bow": "weights"}.get(p["motion"], "translation")
                require(pose.tracks[node, channel][1].mode != "STEP",
                        "mechanical travel needs continuous interpolation")
            minimum = max(.05, .05*(hi-lo))
            if action is None:
                if span >= minimum-1e-6:
                    inside = (pose.frames > pose.frames[0]) & (pose.frames < pose.frames[-1])
                    frames = values[inside & (pose.frames == np.floor(pose.frames))]
                    phase = (frames-values.min())/np.ptp(values)
                    require(((phase > .01) & (phase < .99)).any(), "service travel teleports")
                    moved.add(key)
                continue
            value = action.get("pose", {}).get(key, p["rest"])
            for s in action["steps"]:
                window = pose.window(s["window"])
                samples = values[window]
                target = s.get("moves", {}).get(key, [value, value])
                start, stop = target
                tol = min(.05, abs(stop-start)*.05) if start != stop else .05
                if start != stop:
                    frames = pose.frames[window]
                    inside = (frames > s["window"][0]) & (frames < s["window"][1])
                    phase = (samples[inside & (frames == np.floor(frames))]-start)/(stop-start)
                    if not ((phase > .01) & (phase < .99)).any():
                        check.fail("visible stroke", "no intermediate pose",
                                   field=field+".stroke", step=label+"."+s["id"],
                                   part=node, cause="invisible stroke")
                        value = stop
                        continue
                if (abs(samples[0]-start) > tol or abs(samples[-1]-stop) > tol or
                        samples.min() < min(target)-tol or samples.max() > max(target)+tol):
                    check.fail(target, {"start": float(samples[0]), "end": float(samples[-1]),
                                        "min": float(samples.min()), "max": float(samples.max())},
                               field=field, step=label+"."+s["id"],
                               part=node, cause="stroke timing")
                elif start != stop and np.ptp(samples) >= minimum-1e-6:
                    moved.add(key)
                value = stop
        except check.errors as exc:
            check.error(exc)
    return moved


def probe(c, pose, name):
    p = c["probes"][name]
    rigid_rotation(pose.world(p["node"])[:, :3, :3], "probe")
    require(pose.visible(p["node"], landmark=True).all(), "invisible probe")
    return pose.point(p["node"], p["offset_m"])


def follow_control(c, pose, step, point, window, prefix):
    """Resolve signed finger and pad travel in the same moving parent frame."""
    ctrl = c["controls"][step["control"]]
    part = c["parts"][ctrl["part"]]
    node = prefix+part["node"]
    parent = pose.world(pose.scene.parents[node])[window]
    basis = parent[:, :3, :3]
    rigid_rotation(basis, "control parent")
    local = np.einsum("nji,nj->ni", basis, point[window]-parent[:, :3, 3])
    axis = np.asarray(part["axis"])
    axis = axis/norm(axis)
    start, stop = step["moves"][ctrl["part"]]
    pad = displacement(pose, node, part)[window]
    if part["motion"] == "turn":
        arm = local-part["pivot_m"]
        radial = arm-(arm @ axis)[:, None]*axis
        require(norm(radial).min() > .0001, "finger on control axis")
        angle = np.arctan2(np.cross(radial[0], radial) @ axis, radial @ radial[0])
        finger = np.degrees(np.unwrap(angle))
    else:
        finger = 1000*((local-local[0]) @ axis)
    travel = stop-start
    require(abs((pad[-1]-pad[0])-travel) <= min(.1, .1*abs(travel)) and
            abs(finger[-1]-travel) <= .05*abs(travel) and
            np.max(abs(finger-(pad-pad[0]))) <= .1*abs(travel),
            "declared probe must drive control to stop")


def contacts(check, pose, a, label, prefix):
    c = check.c
    contacted = set()
    control_parts = {ctrl["part"]: key for key, ctrl in c["controls"].items()}
    for s in a["steps"]:
        check.focus(check.file, "animations."+label, label+"."+s["id"])
        window = pose.window(s["window"])
        for part in s.get("moves", {}):
            if part in control_parts:
                try:
                    require("control" in s and c["controls"][s["control"]]["part"] == part,
                            "unattended control motion")
                except check.errors as exc:
                    check.error(exc)
        if "near" in s:
            n = s["near"]
            check.field = label+".near."+n["socket"]+"."+n["prop"]
            try:
                point = pose.point(prefix+n["socket"])
                visible = pose.window(s["window"], final=s is a["steps"][-1])
                gap = pose.distance(point, n["prop"], visible, prop=True)
                if gap.max() > n["max_mm"]:
                    check.fail(n["max_mm"], float(gap.max()), field=label+".near_mm",
                               part=n["socket"]+"."+n["prop"], cause="source distance")
            except check.errors as exc:
                check.error(exc)
        targets = [s["touch"]] if "touch" in s else []
        if "control" in s:
            targets.append(c["controls"][s["control"]])
        for index, t in enumerate(targets):
            name = t["probe"]
            surface = prefix+c["parts"][t["part"]]["surface"]
            check.field = f"animations.{label}.{index}.{name}.{surface}.mm"
            try:
                point = probe(c, pose, name)
                d = pose.distance(point, surface, window)
                control = "control" in s and t is c["controls"][s["control"]]
                if control and t["part"] in s.get("moves", {}):
                    if s["kind"] == "release":
                        require(spring_return(c, s),
                                "release motion is only permitted for spring returns")
                    if driven(c, s):
                        require(s["kind"] == "travel",
                                "release motion is only permitted for spring returns")
                        require(s["control"] in contacted,
                                "driven control travel requires prior contact")
                        follow_control(c, pose, s, point, window, prefix)
            except check.errors as exc:
                check.error(exc)
                continue
            limit = t["max_mm"]
            if control:
                limit = min(limit, .5)
                if c["parts"][t["part"]]["motion"] == "slide":
                    limit = min(limit, .1*t["travel"])
            target = f"{name}.{surface}"
            if d.min() < t.get("min_mm", 0):
                check.fail({"min_mm": t["min_mm"]}, {"min_mm": float(d.min())},
                           part=target, cause="too close")
            if s["kind"] == "release":
                if d[0] > limit or d[-1] <= t["max_mm"]:
                    check.fail(["touch then separate", limit], [float(d[0]), float(d[-1])],
                               part=target, cause="release")
                if control:
                    contacted.discard(s["control"])
            elif s["kind"] == "contact":
                if d[-1] > limit:
                    check.fail({"arrival_mm": limit}, {"arrival_mm": float(d[-1])},
                               part=target, cause="contact")
                if control:
                    contacted.add(s["control"])
            elif d.max() > limit:
                check.fail({"max_mm": limit}, {"max_mm": float(d.max())},
                           part=target, cause="contact")


def holds(check, pose, a, label, prefix):
    c = check.c
    probes = {h["probe"] for h in a["holds"]}
    for step in a["steps"]:
        if "control" in step:
            probes.add(c["controls"][step["control"]]["probe"])
        if "touch" in step:
            probes.add(step["touch"]["probe"])
    used = {c["probes"][p]["hand"] for p in probes}
    check.names(a["required_hands"], used, field=label+".required_hands")
    require(not used.intersection(a["forbidden_hands"]), "required hand also forbidden")
    for i, h in enumerate(a["holds"]):
        name = h["probe"]
        check.focus(check.file, f"{label}.holds[{i}].{name}.grip_mm", label+".hold")
        try:
            point = probe(c, pose, name)
            mask = pose.window(h["window"])
            surface = prefix+c["parts"][h["part"]]["surface"]
            grip = pose.point(prefix+h["socket"])
            gap = 1000*norm((point-grip)[mask]).max()
            face = pose.distance(point, surface, mask).max()
            for key, value in (("socket", gap), ("surface", face)):
                if value > h["max_mm"]:
                    check.fail(h["max_mm"], float(value), field=check.field+"."+key,
                               part=f"{name}.{surface}.{h['socket']}", cause="lost "+key)
        except check.errors as exc:
            check.error(exc)
    check.focus(check.file, label+".mount."+a["grip"], label+".hold")
    try:
        target_socket, _, mask = grip_station(c, a, pose)
        stored, boundary = storage_window(pose, c, a)
        if boundary is not None:
            mask = ~stored | (pose.frames == boundary)
        mount = pose.point(prefix+target_socket)
        drift = norm((pose.point(a["grip"])-mount)[mask])*1000
        limit = a.get("grip_slide_mm", 0)+.05
        if drift.max() > limit:
            check.fail(limit, float(drift.max()), cause="active grip offset")
    except check.errors as exc:
        check.error(exc)
    blocked = [(hand, np.ones(len(pose.frames), dtype=bool), label)
               for hand in a["forbidden_hands"]]
    for step in a["steps"]:
        for hand in step.get("forbidden_hands", []):
            blocked.append((hand, pose.window(step["window"]), label+"."+step["id"]))
    for hand, mask, phase in blocked:
        check.focus(check.file, f"{label}.forbidden_hands.{hand}", phase)
        others = [k for k, p in c["probes"].items() if p["hand"] == hand]
        if not any(c["probes"][k].get("tip") for k in others):
            check.fail("distal probe for forbidden hand", hand)
        surfaces = {name for name, node in pose.scene.nodes.items()
                    if name.startswith(prefix) and "mesh" in node}
        for name in others:
            check.field = f"{label}.probes.{name}"
            try:
                point = probe(c, pose, name)
            except check.errors as exc:
                check.error(exc)
                continue
            for surface in sorted(surfaces):
                check.field = f"{label}.{name}.{surface}.clearance_mm"
                try:
                    distance = pose.distance(point, surface, mask, 3)
                except check.errors as exc:
                    check.error(exc)
                    continue
                if distance.min() <= 3:
                    check.fail("clear by >3 mm", float(distance.min()),
                               field=f"{label}.{name}.{surface}.clearance_mm", step=phase,
                               part=f"{name}.{surface}", cause="forbidden hand")


def props(check, pose, a, label, prefix):
    c = check.c
    approved = set(c["body_meshes"]) | {prefix+n for n in c["model_nodes"]}
    visible = {}
    for node, record in pose.scene.nodes.items():
        if "mesh" in record and node not in approved:
            check.field = f"animations.{label}.nodes.{node}"
            try:
                visible[node] = pose.visible(node, required=False)
            except check.errors as exc:
                check.error(exc)
    rendered = {}
    for s in a["steps"]:
        step = label+"."+s["id"]
        window = pose.window(s["window"], final=s is a["steps"][-1])
        needed = set(a["required_props"] + s.get("required_props", []))
        banned = set(a["forbidden_props"] + s.get("forbidden_props", []))
        for name in sorted(needed | set(visible)):
            field = f"animations.{label}.nodes.{name}"
            active = visible.get(name)
            if name in needed:
                if active is not None and name not in rendered:
                    check.focus(check.file, field, step)
                    try:
                        rendered[name] = pose.visible(name)
                    except check.errors as exc:
                        check.error(exc)
                if (active is None or not active[window].all() or
                        name not in rendered or not rendered[name][window].all()):
                    check.fail("visible prop", "absent or hidden", step=step, field=field,
                               part=name, cause="missing prop")
            if active is not None and active[window].any():
                if name not in needed or any(t.casefold() in name.casefold() for t in banned):
                    frames = pose.frames[active & window]
                    found = {"visible": name, "parent": pose.scene.parents[name],
                             "by_frame": int(np.ceil(frames[0]))}
                    check.fail(sorted(needed), found, step=step, field=field,
                               part=name, cause="unexpected visible prop")


def sampled(fn):
    def run(check):
        c = check.c
        moved = set()
        if fn is motion:
            try:
                model_scene = check.scene("model")
                for clip in c["service_clips"]:
                    check.focus(c["inputs"]["model"], "animations."+clip, clip)
                    try:
                        pose = Pose(model_scene, clip, c["service_rate"])
                        changed = motion(check, pose, None, clip, "")
                        check.focus(c["inputs"]["model"], "animations."+clip, clip)
                        require(changed, "frozen or insufficient service travel")
                        moved.update(changed)
                    except check.errors as exc:
                        check.error(exc)
            except check.errors as exc:
                check.error(exc)
        scene = check.scene("actor")
        for name, style, variant, clip in clips(c):
            a = c["actions"][name]
            check.action, check.clip = name, clip
            check.focus(c["inputs"]["actor"], "animations."+clip, name)
            try:
                first, last = a["steps"][0]["window"][0], a["steps"][-1]["window"][1]
                pose = Pose(scene, clip, a["rate"], first, last)
                changed = fn(check, pose, a, clip, c["id"]+".")
                if fn is motion:
                    moved.update(changed)
            except check.errors as exc:
                check.error(exc)
        if fn is motion:
            check.action = check.clip = ""
            for key, part in c["parts"].items():
                if part["motion"] != "fixed" and key not in moved:
                    check.fail("visible action or service stroke", "stationary",
                               file=check.name, field="parts."+key, step="coverage")
    return run


def exclusive(c, active):
    active = set(active)
    active.update(k for k, e in c["effects"].items() if e.get("attached_to") in active)
    for pair in c.get("exclusive", []):
        require(set(pair) <= c["effects"].keys() and not set(pair) <= active,
                "unknown or simultaneously active exclusive effects")


def effects(check):
    c = check.c
    w = check.document("wiring")
    path = c["inputs"]["wiring"]
    require(isinstance(w["effects"], dict), "effects must be an object")
    check.names(c["effects"], w["effects"], field="effects")
    model_scene = check.scene("model")
    starts, stops = set(), set()
    cues = {}
    for key, spec in c["effects"].items():
        check.focus(path, "effects."+key)
        try:
            actual = w["effects"][key]
            require(set(actual) == set(spec) | {"file", "sha256"}, "invalid effect binding")
            require("sha256" in spec, "effect needs a reviewed resource digest")
            check.equal(spec, {k: actual[k] for k in spec})
            require(spec["socket"] in model_scene.nodes, "absent effect socket")
            attached = adapter(c).resource(check, key, spec["kind"], actual)
            expected = {k for k, v in c["effects"].items() if v.get("attached_to") == key}
            check.names(expected, attached, field="effects."+key+".attachments", file=path)
        except check.errors as exc:
            check.error(exc)
    for name, action in c["actions"].items():
        check.focus(check.name, "actions."+name+".effect_controls", name)
        control_sequence(c, action)
        active = set(c["states"][action["initial"]])
        events = []
        for s in action["steps"]:
            check.focus(path, "cues."+name+"."+s["id"], name+"."+s["id"])
            begin, end = s.get("start", []), s.get("stop", [])
            change_effects(c, active, s)
            starts.update(begin)
            stops.update(end)
            for op in ("stop", "start"):
                for e in s.get(op, []):
                    events.append({"step": s["id"], "frame": s["window"][0], "op": op,
                                   "effect": e, "socket": c["effects"][e]["socket"]})
                    if op == "start" and c["effects"][e].get("flame"):
                        events[-1]["ignite"] = s["ignite"]
        check.equal(sorted(c["states"][action["final"]]), sorted(active), field="states."+name)
        cues[name] = events
    check.focus(path, "cues")
    direct = {k for k, v in c["effects"].items() if "attached_to" not in v}
    check.names(direct, starts, field="effects.started")
    check.names([k for k in direct if not c["effects"][k].get("oneshot")],
                stops, field="effects.stopped")
    check.names(cues, w["cues"])
    for name, expected in cues.items():
        check.equal(expected, w["cues"].get(name), field="cues."+name, step=name)


def registration(action):
    entry = dict(action, pose=action.get("pose", {}))
    del entry["game_action"]
    return entry


def binding(check):
    c = check.c
    w = check.document("wiring")
    path = c["inputs"]["wiring"]
    required = {"schema", "item", "contract_sha256", "assets", "states", "bindings", "carry",
                "effects", "cues", "failures", "controls", "ignition"}
    extra = adapter(c).registration_fields
    required.update(extra)
    check.names(required, w, field="$")
    require(isinstance(w["effects"], dict), "effects must be an object")
    check.equal("item_bindings.v1", w["schema"], field="schema")
    check.equal(c["id"], w["item"], field="item")
    check.equal(check.files.hashes[check.name], w["contract_sha256"], field="contract_sha256")
    check.equal(c.get("ignition", {}), w["ignition"], field="ignition")
    for k in (*extra, "failures", "controls", "states", "carry"):
        check.equal(c[k], w.get(k), field=k)
    for name, state in c["states"].items():
        if not set(state) <= c["effects"].keys():
            check.fail("declared effects", state, field="states."+name)
    assets = {}
    require("manifest" in c["inputs"], "missing compiled manifest")
    for role in sorted(c["inputs"].keys() - {"wiring"}):
        file = c["inputs"][role]
        check.focus(file, "sha256")
        try:
            require(check.files.read(file), "empty bound asset")
            assets[role] = check.files.hashes[file]
        except check.errors as exc:
            check.error(exc)
    check.focus(path, "assets")
    check.equal(assets, w["assets"])
    pins = ["manifest", "actions"]
    if c.get("profile", "lanm") == "lanm":
        pins.append("actions_source")
    if "legacy" in c["inputs"]:
        pins.append("legacy")
    for role in pins:
        field = role+"_sha256"
        check.equal(c.get(field, f"approved {role} digest"), assets.get(role),
                    field=field, file=check.name)
    for key, spec in c["effects"].items():
        check.focus(path, "effects."+key, key)
        check.equal(spec.get("sha256", "approved resource digest"),
                    w.get("effects", {}).get(key, {}).get("sha256"))
    check.focus(path, "bindings")
    bindings = w["bindings"]
    check.names([a["game_action"] for a in c["actions"].values()], bindings)
    for name, a in c["actions"].items():
        game = a["game_action"]
        check.equal(dict(registration(a), action=name), bindings.get(game),
                    field="bindings."+game, step=name)


METHODS = {
    "design.sources": sources,
    "design.features": features,
    "design.sequence": sequence,
    "model.parts": model,
    "rig.bindings": bindings,
    "animation.clips": inventory,
    "animation.contacts": sampled(contacts),
    "animation.motion": sampled(motion),
    "animation.holds": sampled(holds),
    "animation.props": sampled(props),
    "action.set": action_set_rule,
    "effect.cues": effects,
    "game.binding": binding,
}
