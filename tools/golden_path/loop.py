"""Resolve part and assembly rounds from accepted receipts, without a runner."""

from .common import identifier, require
from .evidence import artifact


def expand(path, parts):
    """Work through each part independently before assembling any of them."""
    group = []
    for step in path["steps"][1:]:
        if step.get("scope") == "part":
            group.append(step)
            continue
        if group:
            if not parts:
                return
            for part in parts:
                for stage in group:
                    yield stage, part
            group.clear()
        yield step, None
    require(not group, "trailing part-scoped step")


def review(task, receipt, maker):
    scores = receipt["scores"]
    require(receipt["actor"] != maker, "a maker cannot judge their own result")
    require(isinstance(scores, dict) and set(scores) == set(task["criteria"])
            and all(type(n) is int and 0 <= n <= 10 for n in scores.values()),
            "supply one integer from 0 to 10 per criterion")
    inputs = task["inputs"]
    return dict(judge=receipt["actor"], target_hash=inputs[0]["sha256"],
                output_hash=inputs[2]["sha256"], scores=scores, met=min(scores.values()) >= 8)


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
    if task["flat"] >= 3:
        require(chosen != task["previous_method"], "change the method after three flat rounds")
        trials = receipt["trials"]
        require(isinstance(trials, dict) and len(trials) == 3 and chosen in trials
                and task["previous_method"] not in trials, "compare three new methods")
        examples = [artifact(root, identifier(key), name, task["sample"])
                    for key, name in trials.items()]
        require(len({entry["sha256"] for entry in examples + task["inputs"]})
                == len(examples) + len(task["inputs"]), "supply three distinct trials")
        result["trials"] = examples
    return result
