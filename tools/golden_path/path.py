"""Resolve small overrides into an ordered path. No JSON Schema dependency."""

from .common import HERE, digest, identifier, note, read, require, save

MEDIA = {"image/png", "audio/wav", "application/json", "application/octet-stream", "receipt"}
ROLES = {"tool", "independent", "owner"}
PART_STEPS = {"target", "build", "judge"}


def definition(folder, name):
    data = read(folder / f"{identifier(name)}.json")
    allowed = {"version", "id", "sample", "focus", "criteria", "steps", "extends"}
    require(set(data) <= allowed and data["id"] == name and type(data["version"]) is int
            and data["version"] == 1, "invalid path identity or version")
    require(isinstance(data["focus"], str) and data["focus"].strip(), "missing focus")
    require(isinstance(data["steps"], list), "expected ordered steps")
    names = [identifier(step["id"]) for step in data["steps"]]
    require(len(set(names)) == len(names), "duplicate step")
    return data


def freeze(kind, folder=HERE / "paths"):
    """Keep both sources, so inherited checks can be replayed after an edit."""
    version = load(kind, folder)["hash"]
    archive = folder / "versions" / version
    for name in {"base", kind}:
        dest = archive / f"{name}.json"
        source = definition(folder, name)
        if dest.exists():
            require(read(dest) == source, "immutable path version")
        else:
            save(dest, source)
    return version


def load(kind, folder=HERE / "paths", version=None):
    if version is not None:
        require(isinstance(version, str) and len(version) == 64 and version.isalnum(),
                "invalid version")
        archive = folder / "versions" / version
        if archive.exists():
            folder = archive
    base = definition(folder, "base")
    if kind != "base":
        variant = definition(folder, kind)
        require(variant.pop("extends") == "base", "bad parent")
        by_id = {step["id"]: step for step in base["steps"]}
        for patch in variant.pop("steps"):
            by_id[patch["id"]].update(patch)
        base.update(variant)
    criteria = base["criteria"]
    require(isinstance(criteria, list) and len(criteria) >= 6
            and len(set(map(identifier, criteria))) == len(criteria), "invalid criteria")
    require(base["sample"] in ("image/png", "audio/wav"), "invalid reference medium")
    seen, available, skips = set(), {"sources"}, {}
    steps = []
    for step in base["steps"]:
        key = step["id"]
        required = {"id", "inputs", "outputs", "depends_on", "feedback", "approve", "check"}
        require(required <= set(step) <= required | {"scope", "skip"}, f"invalid step {key}")
        require(step.get("scope") == ("part" if key in PART_STEPS else None)
                and ("scope" not in step or key in PART_STEPS), f"invalid scope for {key}")
        require(step["approve"] in ROLES
                and isinstance(step["check"], str) and step["check"].strip(), "bad check")
        require(step["feedback"] in seen or key == step["feedback"] == "gather",
                f"invalid feedback for {key}")
        for field, choices in (("depends_on", seen), ("inputs", available)):
            ids = step[field]
            require(isinstance(ids, list) and len(ids) == len(set(ids)) and set(ids) <= choices,
                    f"invalid {field} for {key}")
        outputs = step["outputs"]
        require(isinstance(outputs, dict) and outputs and not available.intersection(outputs),
                "invalid or reused output role")
        for role, medium in outputs.items():
            identifier(role)
            if medium == "sample":
                outputs[role] = base["sample"]
            require(outputs[role] in MEDIA, "unknown output medium")
        seen.add(key)
        available.update(outputs)
        if "skip" in step:
            require(key in {"motion", "sound", "wear", "controller", "reaction", "hands"},
                    "cannot skip a required gate")
            skips[key] = note(step["skip"])
            continue
        if skips:
            omitted = {role for s in base["steps"] if s["id"] in skips for role in s["outputs"]}
            step["inputs"] = [role for role in step["inputs"] if role not in omitted]
            if set(step["depends_on"]) & skips.keys():
                step["depends_on"] = [steps[-1]["id"]]
                step["inputs"] = list(dict.fromkeys(step["inputs"] + list(steps[-1]["outputs"])))
        steps.append(step)
    base.update(steps=steps, skips=skips)
    require(steps and steps[0]["id"] == "gather" and steps[-1]["id"] == "accept",
            "path must run from gather to acceptance")
    for step in steps:
        if step["id"] in {"look", "accept"}:
            require(step["approve"] == "owner", "owner approval required")
        if step["id"] in {"judge", "judge_assembly"}:
            require(step["approve"] == "independent", "independent review required")
    base["hash"] = digest(base)
    require(version is None or version == base["hash"], f"missing path version {version}")
    return base
