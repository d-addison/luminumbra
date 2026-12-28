"""Resolve part and assembly rounds from accepted receipts, without a runner."""

from .common import identifier, require
from .evidence import artifact


WORDS = {2: "two", 3: "three"}


def expand(path, parts, slices=()):
    """Work through each part (or slice) independently before the step which joins them."""
    units = {"part": parts, "slice": slices}
    group = []
    for step in path["steps"][1:]:
        if step.get("scope") is not None and (not group or group[0].get("scope") == step["scope"]):
            group.append(step)
            continue
        if group:
            if not units[group[0]["scope"]]:
                return
            for unit in units[group[0]["scope"]]:
                for stage in group:
                    yield stage, unit
            group.clear()
        if step.get("scope") is not None:
            group.append(step)
            continue
        yield step, None
    require(not group, "trailing part-scoped step")


def patience(path):
    """Flat rounds allowed before the method must change: three on version 1 paths."""
    return path.get("patience", 3 if path["version"] == 1 else 2)


def rung(ladder, flat, limit):
    """Which method answers next: the program first, then a small model, then a large one.
    A rung is left after `limit` flat rounds; the goal never changes. None = ladder exhausted."""
    index = flat // limit
    return ladder[index] if index < len(ladder) else None


def review(task, receipt, maker):
    scores = receipt["scores"]
    require(receipt["actor"] != maker, "a maker cannot judge their own result")
    require(isinstance(scores, dict) and set(scores) == set(task["criteria"])
            and all(type(n) is int and 0 <= n <= 10 for n in scores.values()),
            "supply one integer from 0 to 10 per criterion")
    inputs = task["inputs"]
    return dict(judge=receipt["actor"], target_hash=inputs[0]["sha256"],
                output_hash=inputs[2]["sha256"], scores=scores, met=min(scores.values()) >= task.get("bar", 8))


def flat_rounds(rounds):
    best, flat = -1, 0
    for result in rounds:
        total = sum(result["scores"].values())
        if total > best:
            best, flat = total, 0
        else:
            flat += 1
    return flat


def method(root, task, receipt):
    chosen = identifier(receipt["method"])
    result = {"method": chosen}
    limit = task.get("patience", 3)
    if task["flat"] >= limit:
        require(chosen != task["previous_method"],
                f"change the method after {WORDS[limit]} flat rounds")
        trials = receipt["trials"]
        require(isinstance(trials, dict) and len(trials) == 3 and chosen in trials
                and task["previous_method"] not in trials, "compare three new methods")
        examples = [artifact(root, identifier(key), name, task["sample"])
                    for key, name in trials.items()]
        require(len({entry["sha256"] for entry in examples + task["inputs"]})
                == len(examples) + len(task["inputs"]), "supply three distinct trials")
        result["trials"] = examples
    return result
