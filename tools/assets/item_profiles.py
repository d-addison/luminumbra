"""Fixed publication adapters. Contract data never supplies executable code."""

import re

from item_geometry import require


def adapter(c):
    if c.get("profile", "lanm") == "lanm":
        import profile_lanm as selected
    else:
        import profile_glb as selected
    return selected


def versioned(value, suffix):
    pattern = r"(?:[a-z][a-z0-9_]*\.)?" + re.escape(suffix)
    return isinstance(value, str) and re.fullmatch(pattern, value)


def clips(c):
    for name, action in sorted(c["actions"].items()):
        for style, variants in action["clips"].items():
            for variant, clip in variants.items():
                yield name, style, variant, clip


def markers(action):
    return [{"frame": s["window"][0], "kind": k}
            for s in action["steps"] for k in s.get("markers", [])]


def action_set_rule(check):
    require("manifest" in check.c["inputs"], "publication manifest required")
    adapter(check.c).action_set_rule(check)
