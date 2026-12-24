"""Reject incompatible changes to the published engine and modding surfaces."""

from __future__ import annotations

import argparse
from collections import Counter
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import public_api_snapshot as api
import ratchet


def version(text, *, engine=False):
    core = r"(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)"
    identifiers = r"[0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*"
    suffix = rf"(?:-({identifiers}))?(?:\+{identifiers})?" if engine else ""
    match = re.fullmatch(core + suffix, text, re.ASCII)
    if not match:
        raise ValueError(f"invalid version {text!r}")
    if engine and match[4] and any(re.fullmatch(r"0\d+", s) for s in match[4].split(".")):
        raise ValueError(f"invalid prerelease {text!r}")
    return tuple(map(int, match.groups()[:3]))


def header_changes(old, new):
    for path, scopes in old.items():
        if path not in new:
            yield f"removed header {path}"
            continue
        for scope, declarations in scopes.items():
            after = new[path].get(scope, [])
            missing = Counter(declarations) - Counter(after)
            if missing:
                yield f"{path} in {scope}: removed or changed {next(iter(missing))}"
            elif re.search(r"\b(struct|class)\b", scope):
                # Reordering aggregate fields can silently redirect positional initializers.
                remaining = iter(after)
                if not all(item in remaining for item in declarations):
                    yield f"{path} in {scope}: changed member order"


def abi_version(contract, prefix):
    parts = []
    for component in ("MAJOR", "MINOR"):
        name = prefix + "_" + component
        definitions = [s for s in contract["symbols"] if s.startswith("# define " + name + " ")]
        if len(definitions) != 1 or not re.fullmatch(
                rf"# define {name} (0|[1-9]\d*)(?: [uU])?", definitions[0]):
            raise ValueError(f"missing or invalid {name}")
        parts.append(int(definitions[0].split()[3]))
    return tuple(parts)


def abi_changes(old, new, major_bump):
    before = abi_version(old[api.ABI_HEADER], "LUM_ABI")
    after = abi_version(new[api.ABI_HEADER], "LUM_ABI")
    if after < before:
        yield "native ABI version regressed"
    if after[0] > before[0]:
        if not major_bump:
            yield "LUM_ABI_MAJOR advanced without an engine major bump"
        return
    for path, contract in old.items():
        if path not in new:
            yield f"removed ABI header {path}"
            continue
        current = new[path]
        if current["guards"] != contract["guards"]:
            yield f"{path}: changed ABI linkage, calling convention or preprocessor guards"
        if path.endswith("/body_feature.h"):
            if abi_version(current, "LUM_BODY_FEATURE_API") < abi_version(
                    contract, "LUM_BODY_FEATURE_API"):
                yield f"{path}: body feature version regressed"
        minor_macros = ("# define LUM_ABI_MINOR ", "# define LUM_BODY_FEATURE_API_MINOR ")
        for symbol in Counter(contract["symbols"]) - Counter(current["symbols"]):
            if not symbol.startswith(minor_macros):
                yield f"{path}: removed or changed ABI symbol {symbol}"
        for name, layout in contract["structs"].items():
            candidate = current["structs"].get(name)
            if candidate == layout:
                continue
            fields = layout["fields"]
            # Extensions cannot consume old tail padding. An embedded record's
            # growth also changes its enclosing record's offsets, checked separately.
            if (candidate and fields[:1] == ["0 uint32_t struct_size"]
                    and candidate["alignment"] == layout["alignment"]
                    and candidate["fields"][:len(fields)] == fields
                    and len(candidate["fields"]) > len(fields)
                    and int(candidate["fields"][len(fields)].split()[0]) >= layout["size"]):
                continue
            yield f"{path}: incompatible layout of {name} requires LUM_ABI_MAJOR"


def schema_changes(old, new, path="mod"):
    """Compare the schema vocabulary used by the mod reader. Unknown constraints fail closed."""
    if not isinstance(old, dict) or not isinstance(new, dict):
        if old != new or type(old) is not type(new):
            yield f"{path}: changed constraint"
        return
    for key in sorted(old.keys() | new.keys()):
        child = f"{path}.{key}"
        if key in {"description", "title", "$comment", "examples"}:
            continue
        if key in {"properties", "$defs"}:
            for name, rule in old.get(key, {}).items():
                if name not in new.get(key, {}):
                    yield f"{child}.{name}: removed"
                else:
                    yield from schema_changes(rule, new[key][name], f"{child}.{name}")
        elif key == "required":
            for name in sorted(set(new.get(key, [])) - set(old.get(key, []))):
                yield f"{path}.{name}: newly required"
        elif key == "enum" and key in old:
            if key in new and any(value not in new[key] for value in old[key]):
                yield f"{child}: removed value"
        elif key in {"items", "additionalProperties"} and key in old and key in new:
            yield from schema_changes(old[key], new[key], child)
        elif key in {"minLength", "minimum", "minItems"} and key in old:
            if key in new and new[key] > old[key]:
                yield f"{child}: tightened lower bound"
        elif key in {"maxLength", "maximum", "maxItems"} and key in old:
            if key in new and new[key] < old[key]:
                yield f"{child}: tightened upper bound"
        elif (old.get(key) != new.get(key) or type(old.get(key)) is not type(new.get(key))
              or key not in old or key not in new):
            yield f"{child}: changed constraint"


def bindings(manifest):
    result = {}
    for entry in manifest["entries"]:
        key = entry["module"], entry["name"]
        if key in result or not key[1] or not entry["kind"] or not entry["signature"]:
            raise ValueError(f"duplicate or malformed Lua binding {key}")
        if "internal" in ".".join(key).lower().split("."):
            raise ValueError(f"internal Lua binding {key}")
        if any(field in entry for field in api.NOTICE):
            if not all(entry.get(field, "").strip() for field in api.NOTICE):
                raise ValueError(f"incomplete deprecation notice for {key}")
            since = version(entry["deprecated_since"])
            target = version(entry["removal_version"])
            if since > version(manifest["manifest_version"]) or target[0] <= since[0]:
                raise ValueError(f"invalid deprecation window for {key}")
        result[key] = entry
    if list(result) != sorted(result):
        raise ValueError("Lua bindings must be sorted by module and name")
    return result


def lua_changes(old, new, major_bump):
    before, after = version(old["manifest_version"]), version(new["manifest_version"])
    previous, current = bindings(old), bindings(new)
    breaking_allowed = major_bump and after[0] > before[0]
    if after < before:
        yield "Lua manifest version regressed"
    if after[0] > before[0] and not major_bump:
        yield "Lua manifest major advanced without an engine major bump"
    if not breaking_allowed:
        for field in ("schema", "deterministic_order"):
            if old[field] != new[field]:
                yield f"Lua manifest changed {field}"
    for key, entry in current.items():
        if ("deprecated_since" in entry and "deprecated_since" not in previous.get(key, {})
                and version(entry["deprecated_since"]) != after):
            yield f"Lua {key}: backdated deprecation notice"
    for key, prior in previous.items():
        item = ".".join(filter(None, key))
        entry = current.get(key)
        if entry and all(prior[k] == entry[k] for k in ("kind", "signature")):
            if ("deprecated_since" in prior
                    and any(prior[field] != entry.get(field) for field in api.NOTICE)):
                yield f"Lua {item}: published deprecation notice changed"
            continue
        if not breaking_allowed:
            reason = "changed kind or signature" if entry else "removal"
            yield f"Lua {item}: {reason} requires engine and manifest major bumps"
        # Only an announcement present before this change counts. A major
        # transition itself does not prove a full intervening minor shipped.
        if "deprecated_since" not in prior:
            yield f"Lua {item}: no prior deprecation notice"
        else:
            since = version(prior["deprecated_since"])
            if before[:2] <= since[:2] or after < version(prior["removal_version"]):
                yield (f"Lua {item}: deprecated since {prior['deprecated_since']}, use "
                       f"{prior['replacement']}, removal {prior['removal_version']} requires "
                       "one full intervening minor")


def changes(old, new):
    previous = version(old["version"], engine=True)
    current = version(new["version"], engine=True)
    if current < previous:
        yield "engine version regressed"
    major_bump = current[0] > previous[0]
    if not major_bump:
        yield from header_changes(old["headers"], new["headers"])
        yield from schema_changes(old["mod"], new["mod"])
        if "script_package" in old:
            if "script_package" in new:
                yield from schema_changes(
                    old["script_package"], new["script_package"], "script_package")
            else:
                yield f"removed schema {api.SCRIPT_SCHEMA}"
    yield from abi_changes(old["abi"], new["abi"], major_bump)
    yield from lua_changes(old["lua"], new["lua"], major_bump)


def check(tree, base=None):
    candidate = api.snapshot(tree)
    errors = list(changes(tree.json(api.BASELINE), candidate))
    # Compare live sources too. This protects additions since the last snapshot
    # and prevents a simultaneous snapshot rewrite from hiding a removal.
    if base is not None and api.BASELINE in base.paths:
        errors.extend(changes(api.snapshot(base), candidate))
    return sorted(set(errors))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base-ref", help="integration base commit")
    args = parser.parse_args(argv)
    try:
        base = None
        if args.base_ref and args.base_ref != "0" * 40:
            base = ratchet.Tree(api.ROOT, args.base_ref)
        errors = check(ratchet.Tree(api.ROOT), base)
    except (OSError, ValueError, TypeError, KeyError) as exc:
        errors = [f"unable to read API contracts: {exc}"]
    for error in errors:
        print(f"public API: {error}", file=sys.stderr)
    return int(bool(errors))


if __name__ == "__main__":
    sys.exit(main())
