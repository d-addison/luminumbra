"""Resolve small overrides into an ordered path. No JSON Schema dependency.

A path is a graph of steps kept in an order that satisfies every dependency. Definitions of
version 1 keep their original meaning byte for byte, so records made on them still replay.
Version 2 adds tracks (reusable groups of steps), conditions for optional steps, the four
owner stops, a method ladder and a patience limit."""

from copy import deepcopy

from . import programs
from .common import HERE, digest, identifier, note, read, require, save

MEDIA = {"image/png", "audio/wav", "application/json", "application/octet-stream", "receipt"}
ROLES = {"tool", "independent", "owner"}
PART_STEPS = {"target", "build", "judge"}
LEGACY_STEPS = {"gather", "look", "split", "target", "build", "judge", "assemble", "judge_assembly",
                "budgets", "motion", "sound", "wear", "controller", "reaction", "hands", "first_use",
                "integrate", "compare", "accept"}
LEGACY_SKIPS = {"motion", "sound", "wear", "controller", "reaction", "hands"}
SPLITS = {"split": "part", "slices": "slice"}
STOPS = ("direction", "target", "playable", "finished")
GROUPS = {"core", "creative", "engine", "game", "feel", "code"}
RUNGS = ("program", "small", "large")
SAMPLES = {"image/png", "audio/wav", "application/json"}
STEP_KEYS = {"id", "inputs", "outputs", "depends_on", "feedback", "approve", "check"}
OPTIONAL_KEYS = {"scope", "skip", "when", "group", "stop", "ladder", "program", "needs"}
OLD_KEYS = {"version", "id", "sample", "focus", "criteria", "steps", "extends"}
NEW_KEYS = {"tracks", "drop", "add", "patience", "bar", "sizes"}


def definition(folder, name):
    data = read(folder / f"{identifier(name)}.json")
    version = data.get("version")
    require(type(version) is int and version in (1, 2), "invalid path identity or version")
    allowed = OLD_KEYS | (NEW_KEYS if version == 2 else set())
    require(set(data) <= allowed and data["id"] == name, "invalid path identity or version")
    require(isinstance(data["focus"], str) and data["focus"].strip(), "missing focus")
    require(isinstance(data["steps"], list), "expected ordered steps")
    names = [identifier(step["id"]) for step in data["steps"]]
    require(len(set(names)) == len(names), "duplicate step")
    return data


def track(folder, name, seen=()):
    """The steps of a track in order, whole tracks it uses spliced in at their place."""
    require(name not in seen, "tracks may not include themselves")
    data = read(folder / "tracks" / f"{identifier(name)}.json")
    require(set(data) == {"version", "id", "needs", "joins", "steps"} and data["version"] == 2
            and data["id"] == name and isinstance(data["steps"], list) and data["steps"],
            f"invalid track {name}")
    steps = []
    for step in data["steps"]:
        if set(step) == {"use"}:
            last = steps[-1]["id"] if steps else "$in"
            for inner in track(folder, step["use"], seen + (name,))["steps"]:
                inner["depends_on"] = [last if dep == "$in" else dep for dep in inner["depends_on"]]
                steps.append(inner)
        else:
            steps.append(dict(deepcopy(step), group=name))
    names = [step["id"] for step in steps]
    require(len(set(names)) == len(names), f"duplicate step in track {name}")
    return dict(data, steps=steps)


def chain(folder, kind, seen=()):
    """The merged raw definition of a path and the names of every file it was made from."""
    require(kind not in seen, "paths may not extend themselves")
    data = definition(folder, kind)
    parent = data.pop("extends", None)
    if parent is None:
        return data, [kind]
    base, names = chain(folder, parent, seen + (kind,))
    by_id = {step["id"]: step for step in base["steps"]}
    steps = data.pop("steps")
    for patch in steps:
        if patch["id"] in by_id or data["version"] == 1:
            by_id[patch["id"]].update(patch)
        else:
            base.setdefault("late", []).append(patch)
    base.update(data)
    return base, names + [kind]


def sources(folder, kind):
    data, names = chain(folder, kind)
    return names, [name for name in data.get("tracks", [])]


def freeze(kind, folder=HERE / "paths"):
    """Keep every source, so inherited checks can be replayed after an edit."""
    version = load(kind, folder)["hash"]
    archive = folder / "versions" / version
    names, tracks = sources(folder, kind)
    pending = list(tracks)
    while pending:
        data = read(folder / "tracks" / f"{identifier(pending.pop())}.json")
        for step in data["steps"]:
            if set(step) == {"use"} and step["use"] not in tracks:
                tracks.append(step["use"])
                pending.append(step["use"])
    wanted = [(archive / f"{name}.json", definition(folder, name)) for name in names]
    wanted += [(archive / "tracks" / f"{name}.json", read(folder / "tracks" / f"{name}.json"))
               for name in tracks]
    for dest, source in wanted:
        if dest.exists():
            require(read(dest) == source, "immutable path version")
        else:
            save(dest, source)
    return version


def inline(folder, data):
    """Put every track in front of the step it joins and give them their entry step."""
    steps = data["steps"]
    for name in data.pop("tracks", []):
        item = track(folder, name)
        ids = [step["id"] for step in steps]
        require(item["needs"] in ids and item["joins"] in ids
                and ids.index(item["needs"]) < ids.index(item["joins"]),
                f"track {name} does not fit this path")
        new = item["steps"]
        for step in new:
            step["depends_on"] = [item["needs"] if dep == "$in" else dep
                                  for dep in step["depends_on"]]
        join = steps[ids.index(item["joins"])]
        join["depends_on"] = list(dict.fromkeys(join["depends_on"] + [new[-1]["id"]]))
        join["inputs"] = list(dict.fromkeys(join["inputs"] + list(new[-1]["outputs"])))
        steps[ids.index(item["joins"]):ids.index(item["joins"])] = new
    names = [step["id"] for step in steps]
    require(len(set(names)) == len(names), "duplicate step")


def late(data):
    """Patches of steps which only exist once the tracks are in (track steps)."""
    by_id = {step["id"]: step for step in data["steps"]}
    for patch in data.pop("late", []):
        require(patch["id"] in by_id, f"unknown step {patch['id']}")
        by_id[patch["id"]].update(patch)


def insert(data):
    """Variants may add a step on the edge after an existing step."""
    for add in data.pop("add", []):
        step = dict(add)
        after = step.pop("after")
        names = [row["id"] for row in data["steps"]]
        require(after in names and step["id"] not in names, "invalid added step")
        for row in data["steps"]:
            row["depends_on"] = [step["id"] if dep == after else dep for dep in row["depends_on"]]
        step["depends_on"] = [after]
        data["steps"].insert(names.index(after) + 1, step)


def load(kind, folder=HERE / "paths", version=None):
    if version is not None:
        require(isinstance(version, str) and len(version) == 64 and version.isalnum(),
                "invalid version")
        archive = folder / "versions" / version
        if archive.exists():
            folder = archive
    base, _ = chain(folder, kind)
    v2 = base["version"] == 2
    inline(folder, base)
    late(base)
    insert(base)
    dropped = base.pop("drop", {})
    criteria = base["criteria"]
    require(isinstance(criteria, list) and len(criteria) >= 6
            and len(set(map(identifier, criteria))) == len(criteria), "invalid criteria")
    require(base["sample"] in (SAMPLES if v2 else {"image/png", "audio/wav"}),
            "invalid reference medium")
    if v2:
        require(base.get("patience", 2) in (1, 2) and type(base.get("bar", 8)) is int
                and base.get("bar", 8) >= 8, "limits may not be loosened")
    for group in dropped:
        require(group in GROUPS - {"core"}, "cannot drop core steps")
        note(dropped[group])
    seen, available, skips = set(), {"sources"}, {}
    steps = []
    ancestors = {}
    for step in base["steps"]:
        key = step["id"]
        extra = OPTIONAL_KEYS if v2 else {"scope", "skip"}
        require(STEP_KEYS <= set(step) <= STEP_KEYS | extra, f"invalid step {key}")
        scope = step.get("scope")
        if v2:
            require(scope in (None, "part", "slice") and step.get("group", "core") in GROUPS,
                    f"invalid scope for {key}")
            require(("scope" in step) == (scope is not None), f"invalid scope for {key}")
            require(key not in LEGACY_STEPS or scope == ("part" if key in PART_STEPS else None),
                    f"invalid scope for {key}")
        else:
            require(scope == ("part" if key in PART_STEPS else None)
                    and ("scope" not in step or key in PART_STEPS), f"invalid scope for {key}")
        require(step["approve"] in ROLES
                and isinstance(step["check"], str) and step["check"].strip(), "bad check")
        require(step["feedback"] in seen or key == step["feedback"] == "gather",
                f"invalid feedback for {key}")
        for field, choices in (("depends_on", seen), ("inputs", available)):
            ids = step[field]
            require(isinstance(ids, list) and len(ids) == len(set(ids)) and set(ids) <= choices,
                    f"invalid {field} for {key}")
        reach = set()
        for dep in step["depends_on"]:
            reach |= ancestors[dep] | {dep}
        ancestors[key] = reach
        roles = {role for earlier in base["steps"] if earlier["id"] in reach
                 for role in earlier["outputs"]} | {"sources", "context"}
        require(set(step["inputs"]) <= roles or key == "gather",
                f"{key} reads what none of its dependencies makes")
        outputs = step["outputs"]
        require(isinstance(outputs, dict) and outputs and not available.intersection(outputs),
                "invalid or reused output role")
        for role, medium in outputs.items():
            identifier(role)
            if medium == "sample":
                outputs[role] = base["sample"]
            require(outputs[role] in MEDIA, "unknown output medium")
        if v2:
            check_step(step)
        seen.add(key)
        available.update(outputs)
        group = step.get("group", "core")
        if group in dropped and "skip" not in step:
            step["skip"] = dropped[group]
        if "skip" in step:
            require(("when" in step or group in dropped) if v2 else key in LEGACY_SKIPS,
                    "cannot skip a required gate")
            skips[key] = note(step["skip"])
            continue
        steps.append(step)
    omitted = {role for s in base["steps"] if s["id"] in skips for role in s["outputs"]}
    kept = {step["id"] for step in steps}
    by_id = {step["id"]: step for step in base["steps"]}

    def live(deps):
        found = []
        for dep in deps:
            found.extend(live(by_id[dep]["depends_on"]) if dep not in kept else [dep])
        return list(dict.fromkeys(found))

    for step in steps:
        if skips:
            step["inputs"] = [role for role in step["inputs"] if role not in omitted]
            if set(step["depends_on"]) & skips.keys():
                step["depends_on"] = live(step["depends_on"])
                for dep in step["depends_on"]:
                    step["inputs"] = list(dict.fromkeys(step["inputs"] + list(by_id[dep]["outputs"])))
    base.update(steps=steps, skips=skips)
    require(steps and steps[0]["id"] == "gather" and steps[-1]["id"] == "accept",
            "path must run from gather to acceptance")
    for step in steps:
        if step["id"] in {"look", "accept"} and not v2:
            require(step["approve"] == "owner", "owner approval required")
        if step["id"] in {"judge", "judge_assembly"}:
            require(step["approve"] == "independent", "independent review required")
    if v2:
        stops = [step["stop"] for step in steps if step["approve"] == "owner"]
        require("finished" in stops, "the finished result needs an owner stop")
        for scope in {step["scope"] for step in steps if "scope" in step}:
            at = [i for i, step in enumerate(steps) if step.get("scope") == scope]
            split = next((i for i, step in enumerate(steps) if SPLITS.get(step["id"]) == scope),
                         None)
            require(split is not None and split < at[0] and at == list(range(at[0], at[-1] + 1)),
                    f"scope {scope}: its steps must follow their split and stay together")
    base["hash"] = digest(base)
    require(version is None or version == base["hash"], f"missing path version {version}")
    return base


def check_step(step):
    """The rules for the added step fields of version 2."""
    key = step["id"]
    owner = step["approve"] == "owner"
    require(owner == ("stop" in step) and step.get("stop", STOPS[0]) in STOPS,
            f"owner steps carry one of the four stops: {key}")
    if "when" in step:
        note(step["when"])
    if "ladder" in step:
        ladder = step["ladder"]
        require(isinstance(ladder, list) and ladder and len(set(ladder)) == len(ladder)
                and set(ladder) <= set(RUNGS)
                and ladder == [rung for rung in RUNGS if rung in ladder],
                f"invalid ladder for {key}")
    if "program" in step:
        require(step["program"] in programs.REGISTRY, f"unknown program for {key}")
    if "needs" in step:
        needs = step["needs"]
        require(isinstance(needs, dict) and set(needs) <= {"profile", "contracts"}
                and all(isinstance(names, list) and all(isinstance(n, str) for n in names)
                        for names in needs.values()), f"invalid needs for {key}")
