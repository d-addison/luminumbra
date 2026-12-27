"""Direct GLB playback with arbitrary clip families and named conditions."""

from item_geometry import Pose, decode, require
from item_limits import sha
from item_profiles import clips, markers

registration_fields = ("conditions", "families")


def conditions(check):
    c = check.c
    for name, a in c["actions"].items():
        check.focus(check.name, "actions."+name+".clips", name)
        check.names(c["families"], a["clips"])
        for style, variants in c["families"].items():
            check.names(variants, a["clips"].get(style, {}), field=check.field+"."+style)
        if "condition" in a:
            require(a["condition"] in c["conditions"], "undeclared action condition")
    for mode, names in c["conditions"].items():
        check.focus(check.name, "conditions."+mode)
        check.names([k for k, a in c["actions"].items() if a.get("condition") == mode], names)


def allow_external(action):
    return True


def circuit(action, source):
    require("condition" in action and source["kind"] in ("particle", "light"),
            "declare the supply condition and a visible heat source")


def action_set_rule(check):
    c = check.c
    actor = check.scene("actor")
    manifest = check.document("manifest")
    check.equal({"schema": "item_manifest.v1", "actor": c["inputs"]["actor"],
                 "actor_sha256": check.files.hashes[c["inputs"]["actor"]],
                 "clips": sorted(actor.animations)}, manifest)
    doc = check.document("actions")
    require(set(doc) == {"schema", "manifest_sha256", "entries"} and
            doc["schema"] == "item_actions.v1" and isinstance(doc["entries"], list),
            "invalid direct action document")
    check.equal(check.files.hashes[c["inputs"]["manifest"]], doc["manifest_sha256"],
                field="manifest_sha256")
    rows = {}
    for i, row in enumerate(doc["entries"]):
        check.focus(c["inputs"]["actions"], f"entries[{i}]")
        key = row["action"], row["style"], row["variant"]
        require(key not in rows, "duplicate action variant")
        rows[key] = row
    expected = {(n, s, v): clip for n, s, v, clip in clips(c)}
    check.names(expected, rows, field="entries")
    for (name, style, variant), clip in expected.items():
        check.action, check.clip = name, clip
        check.focus(c["inputs"]["actions"], f"entries.{name}.{style}.{variant}", name)
        a = c["actions"][name]
        first, last = a["steps"][0]["window"][0], a["steps"][-1]["window"][1]
        check.equal(dict(item=c["id"], action=name, style=style, variant=variant, clip=clip,
                         rate=a["rate"], first=first, last=last, grip=a["grip"],
                         contact=a["contact"], markers=markers(a)),
                    rows.get((name, style, variant)))
        check.focus(c["inputs"]["actor"], "animations."+clip, name)
        try:
            Pose(actor, clip, a["rate"], first, last)
            for node in (a["grip"], a["contact"]):
                require(node in actor.nodes and not actor.ancestor(node, c["id"]),
                        "unbound body socket")
        except check.errors as exc:
            check.error(exc)


def resource(check, key, kind, spec):
    """Direct-play light, particle or synthesized tone with no binary kit dependency."""
    path = spec["file"]
    check.focus(path, "effects."+key, key)
    data = check.files.read(path)
    require(0 < len(data) <= 1 << 20 and sha(data) == spec["sha256"], "changed cue resource")
    doc = decode(data)
    require(set(doc) == {"id", "kind", "parameters"} and doc["kind"] == kind and
            doc["id"] == spec.get("profile", key), "invalid cue identity")
    params = doc["parameters"]
    if kind == "sound":
        require(set(params) == {"hz", "duration_ms", "gain"} and
                all(type(v) in (int, float) for v in params.values()) and
                20 <= params["hz"] <= 20000 and 10 <= params["duration_ms"] <= 60000 and
                .001 <= params["gain"] <= 1, "invalid tone")
    elif kind == "particle":
        require(set(params) == {"count", "flame"} and type(params["count"]) is int and
                0 < params["count"] <= 65536 and params["flame"] is spec.get("flame", False),
                "invalid particle count or flame classification")
    else:
        require(set(params) == {"lumens"} and type(params["lumens"]) in (int, float)
                and params["lumens"] > 0, "invalid light")
    return set()
