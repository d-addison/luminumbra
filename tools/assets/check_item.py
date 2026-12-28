#!/usr/bin/env python3
"""Headless admission of an item. See docs/item-contracts.md for the evidence profile."""

import argparse
import json
import os
import re
import resource
import struct
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.dont_write_bytecode = True
sys.path.insert(0, str(HERE))
from item_limits import Expired, Files, deadline, relative, sha

VERSION = "1.1.0"
RESULT = "item_check"
RULES = {
    "contract.approval": ("design", "Independently approved contract digest and declared rights"),
    "contract.schema": ("design", "Required fields, types, identifiers and units"),
    "design.sources": ("design", "Nonempty original design files match their pins"),
    "design.features": ("design", "Every accepted feature has a use or decorative reason"),
    "design.sequence": ("design", "Ordered steps, control strokes, power and custody"),
    "model.parts": ("model", "Model hierarchy, geometry, pivots and sockets"),
    "rig.bindings": ("model", "Actor landmarks and identical attached item"),
    "animation.clips": ("animation", "Closed inventory of sampled actor and service clips"),
    "animation.motion": ("animation", "Axis, range, rest, travel windows and returns"),
    "animation.contacts": ("animation", "Finger contact, hold and release on real surfaces"),
    "animation.holds": ("animation", "Palm grip, hand allocation and forbidden contact"),
    "animation.props": ("animation", "Visible props match the allowlist at each step"),
    "action.set": ("game action", "Engine action families, markers, pivots and clip generation"),
    "effect.cues": ("effect", "Resource bytes, socket, start, stop and active state"),
    "game.binding": ("game action", "Pinned registration, states and step dispatch"),
}


def canonical(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), allow_nan=False)


def violations(doc, schema, root, field="$"):
    """Interpreter for the keywords in our bundled, closed JSON Schema."""
    if schema is True:
        return
    for condition in schema.get("allOf", []):
        branch = "else" if any(violations(doc, condition["if"], root, field)) else "then"
        if branch in condition:
            yield from violations(doc, condition[branch], root, field)
    if "$ref" in schema:
        schema = root["$defs"][schema["$ref"].split("/")[-1]]
    if "anyOf" in schema:
        if all(list(violations(doc, s, root, field)) for s in schema["anyOf"]):
            yield field, "identifier or null", doc
        return
    if "const" in schema and canonical(doc) != canonical(schema["const"]):
        yield field, schema["const"], doc
    if "enum" in schema and doc not in schema["enum"]:
        yield field, schema["enum"], doc
    kind = schema.get("type")
    valid = {"integer": (int,), "number": (float, int), "string": (str,), "object": (dict,),
             "boolean": (bool,), "null": (type(None),), "array": (list,)}
    if kind and type(doc) not in valid[kind]:
        yield field, kind, type(doc).__name__
        return
    if kind == "object":
        if len(doc) < schema.get("minProperties", 0):
            yield field, "nonempty map", "empty"
        if len(doc) > schema.get("maxProperties", 4096):
            yield field, "object within count limit", len(doc)
            return
        props = schema.get("properties", {})
        for key in sorted(set(schema.get("required", [])) - doc.keys()):
            yield field+"."+key, "required", "absent"
        for key, value in sorted(doc.items()):
            where = field+"."+key
            if "propertyNames" in schema:
                yield from violations(key, schema["propertyNames"], root, where)
            child = props.get(key, schema["additionalProperties"])
            if child is False:
                yield where, "declared property", "unknown"
            else:
                yield from violations(value, child, root, where)
    if kind == "array":
        if not schema.get("minItems", 0) <= len(doc) <= schema.get("maxItems", len(doc)):
            yield field, "valid array length", len(doc)
            return
        if schema.get("uniqueItems") and len(set(map(canonical, doc))) != len(doc):
            yield field, "unique entries", "duplicate"
        for i, value in enumerate(doc):
            yield from violations(value, schema["items"], root, f"{field}[{i}]")
    if kind == "string":
        if len(doc) > schema.get("maxLength", 2048) or not doc.isprintable():
            yield field, "printable bounded text", doc
        elif "pattern" in schema and not re.search(schema["pattern"], doc):
            yield field, schema["pattern"], doc
        elif schema is root["$defs"]["path"] and not relative(doc):
            yield field, "canonical relative path", doc
    if kind in ("integer", "number"):
        for k, invalid in (("minimum", lambda v: doc < v),
                           ("maximum", lambda v: doc > v),
                           ("exclusiveMinimum", lambda v: doc <= v)):
            if k in schema and invalid(schema[k]):
                yield field, [k, schema[k]], doc


DATA_ERRORS = (OSError, ValueError, LookupError, TypeError, AttributeError, ArithmeticError,
               RecursionError, struct.error, EOFError, BufferError, RuntimeError, MemoryError)


def draft_schema(schema, selected):
    """Before the rig exists the owner can pin the sketch and start the feature list."""
    if not set(selected) <= {"design.sources", "design.features"}:
        return schema
    fields = ["schema", "version", "id", "source", "licence"]
    if "design.sources" in selected:
        fields.append("design")
    if "design.features" in selected:
        fields.append("features")
    return dict(schema, required=fields, allOf=[])


class Check:
    errors = DATA_ERRORS

    def __init__(self, root, name, selected, approved=None):
        self.files = Files(root)
        self.name = name
        self.selected = selected
        self.findings = {}
        self.report_bytes = 0
        self.scenes = {}
        self.item, self.version = Path(name).stem or name, None
        self.approved = approved
        self.failed = set()
        self.clip = self.action = ""
        self.rule = self.step = ""
        self.file, self.field = name, "$"

    def focus(self, file, field, step=""):
        self.file = file if relative(file) else self.name
        self.field, self.step = field, step

    def fail(self, expected, found, *, field=None, step=None, file=None, part=None,
             cause=None, scope=None):
        where = file or self.file
        path, phase = field or self.field, self.step if step is None else step
        phase = phase or self.rule.split(".")[0]
        self.failed.add(self.rule)
        def logical(value):
            if self.clip and (value == self.clip or value.startswith(self.clip+".")):
                return self.action + value[len(self.clip):]
            if self.clip and value.startswith(("animations.", "clips.")):
                section, rest = value.split(".", 1)
                if rest == self.clip or rest.startswith(self.clip+"."):
                    return section+"."+self.action+rest[len(self.clip):]
            return value

        location = logical(path)
        part = part or location
        # Only identical measurements at the same action, step and field can
        # share a finding. Retain the actual clip locations for every variant.
        key = canonical([self.item, self.rule, scope or where, self.action, logical(phase),
                         location, part, cause or location, expected, found])
        finding = self.rule+"."+sha(key.encode())[:24]
        observation = {"file": where, "field": path, "step": phase, "clip": self.clip}
        self.report_bytes += len(canonical(observation))
        if finding not in self.findings:
            self.report_bytes += len(key)
        if self.report_bytes > 16 << 20 or len(self.findings) >= 16384:
            raise Expired("finding count or byte limit")
        if finding in self.findings:
            group = self.findings[finding]
            group["count"] += 1
            group["observations"].append(observation)
            return
        self.findings[finding] = {
            "id": finding, "rule_id": self.rule, "severity": "error",
            "asset_id": self.item, "stage": RULES[self.rule][0], "step": phase,
            "action": self.action, "part": str(part), "count": 1, "expected": expected,
            "found": found, "file": where, "field": path, "observations": [observation],
        }

    def equal(self, expected, found, **kw):
        if canonical(expected) != canonical(found):
            self.fail(expected, found, **kw)

    def names(self, expected, found, **kw):
        wanted, actual = set(expected), set(found)
        if wanted != actual:
            self.fail({"count": len(wanted), "missing": [], "extra": []},
                      {"count": len(actual), "missing": sorted(wanted-actual),
                       "extra": sorted(actual-wanted)}, **kw)

    def error(self, exc):
        if isinstance(exc, OSError):
            self.fail("readable, unaliased input", "missing or inaccessible",
                      part=self.file, cause="read")
        elif isinstance(exc, KeyError):
            missing = str(exc.args[0])
            if self.clip and self.clip == missing:
                self.fail("recorded action clip", missing, part=self.action, cause="missing clip")
            else:
                self.fail(missing, "missing reference", part=missing, cause="missing reference")
        elif isinstance(exc, ValueError):
            self.fail("valid measurable evidence", str(exc), cause=str(exc))
        else:
            self.fail("well-formed measurable input", type(exc).__name__)

    def scene(self, role):
        from item_geometry import Scene

        path = self.c["inputs"][role]
        self.focus(path, "scene")
        if role not in self.scenes:
            self.scenes[role] = Scene(self.files.read(path))
        return self.scenes[role]

    def document(self, role):
        from item_geometry import decode

        path = self.c["inputs"][role]
        self.focus(path, "$")
        return decode(self.files.read(path))

    def run(self, schema, methods, schema_sha):
        done = set()
        incomplete = {}
        self.rule = "contract.schema"
        try:
            with deadline(90):
                self.evaluate(schema, methods, done)
                if not self.failed and done == RULES.keys():
                    self.rule = "contract.schema"
                    for path, value in self.files.hashes.items():
                        if value is None:
                            self.fail("readable input", "missing", file=path, part=path,
                                      cause="read", step="inventory", field="$")
        except Expired as exc:
            self.failed.add(self.rule)
            incomplete = {"incomplete": {"rule": self.rule, "file": self.file,
                                         "field": self.field, "reason": str(exc)}}
        rows = {key: ("fail" if key in self.failed else "pass" if key in done
                      else "not_checked") for key in RULES}
        omitted = sorted(k for k, v in rows.items() if v == "not_checked")
        status = "fail" if self.failed else "not_checked" if omitted else "pass"
        return {
            **incomplete, "schema": RESULT, "version": 1, "checker_version": VERSION,
            "schema_sha256": schema_sha, "expected_contract_sha256": self.approved,
            "contract": {"id": self.item, "version": self.version,
                         "sha256": self.files.hashes.get(self.name)},
            "status": status, "requested": self.selected, "omitted": omitted, "rules": rows,
            "inputs": [{"path": p, "sha256": h} for p, h in sorted(self.files.hashes.items())],
            "findings": sorted(self.findings.values(), key=lambda f: (f["rule_id"], f["id"])),
        }

    def evaluate(self, schema, methods, done):
        from item_geometry import decode

        try:
            self.c = decode(self.files.read(self.name))
            if isinstance(self.c, dict):
                item = self.c.get("id")
                if isinstance(item, str) and re.fullmatch("[a-z0-9_]{1,32}", item):
                    self.item = item
                version = self.c.get("version")
                if type(version) is int:
                    self.version = version
            errors = violations(self.c, draft_schema(schema, self.selected), schema)
            for field, expected, found in errors:
                self.fail(expected, found, field=field, cause=canonical(expected))
            if self.failed:
                return
            self.files.collect(self.c, decode)
        except DATA_ERRORS as exc:
            self.error(exc)
            return
        for rule in self.selected:
            self.rule = rule
            self.clip = self.action = ""
            self.focus(self.name, "$")
            try:
                if rule == "contract.approval":
                    if self.approved is None:
                        continue
                    self.equal(self.approved, self.files.hashes[self.name], field="sha256")
                    if self.c["licence"].strip().casefold() in ("noassertion", "none", "tbd"):
                        self.fail("reviewed licence", self.c["licence"], field="licence")
                elif rule != "contract.schema":
                    methods[rule](self)
                done.add(rule)
            except DATA_ERRORS as exc:
                self.error(exc)


def check_snapshot(root, contract, raw_schema, rules=None, approved=None):
    """Evaluate one generation. The CLI sets process limits before importing NumPy."""
    import numpy as np
    from item_rules import METHODS

    selected = set(rules or RULES)
    if approved:
        selected.add("contract.approval")
    with np.errstate(over="raise", divide="raise", invalid="raise"):
        check = Check(root, contract, sorted(selected), approved)
        return check.run(json.loads(raw_schema), METHODS, sha(raw_schema))


def render(result):
    item = canonical(result["contract"]["id"])
    print(f"{RESULT} v1 checker {VERSION} {item} {result['status']}")
    for key, state in sorted(result["rules"].items()):
        print(key, state)
    if "incomplete" in result:
        print("INCOMPLETE", canonical(result["incomplete"]))
    for f in result["findings"]:
        print(item, canonical(f["step"]), f["id"], canonical(f["file"]), canonical(f["field"]),
              "count", f["count"], "expected", canonical(f["expected"]),
              "found", canonical(f["found"]))
        for observation in f["observations"][1:]:
            print("  also", canonical(observation))
    for entry in result["inputs"]:
        print(entry["sha256"] or "missing", canonical(entry["path"]))


class Parser(argparse.ArgumentParser):
    def error(self, message):
        raise Usage(message)


class Usage(Exception):
    pass


def main(argv):
    parser = Parser(description=__doc__, allow_abbrev=False, add_help=False)
    parser.add_argument("-h", "--help", action="store_true")
    parser.add_argument("--expected-contract-sha256")
    parser.add_argument("command", choices=["check", "describe"])
    parser.add_argument("contract", nargs="?")
    parser.add_argument("--root", default=".", type=Path)
    parser.add_argument("--rule", action="append", choices=sorted(RULES))
    parser.add_argument("--json", action="store_true")
    try:
        if "--help" in argv or "-h" in argv:
            raise Usage(parser.format_help())
        args = parser.parse_intermixed_args(argv)
        approved = args.expected_contract_sha256
        if approved is not None and not re.fullmatch("[a-f0-9]{64}", approved):
            raise Usage("expected a lower-case SHA-256 digest")
        with deadline(5):
            raw = Files(HERE).read("item_contract.schema.json")
        if args.command == "describe":
            schema = json.loads(raw)
            if args.contract or args.rule or approved:
                raise Usage("describe takes no contract or rules")
            rules = [{"id": k, "stage": v[0], "description": v[1]}
                     for k, v in sorted(RULES.items())]
            if args.json:
                print(canonical({"schema": "item_description", "version": 1,
                                 "checker_version": VERSION, "contract_schema": schema,
                                 "rules": rules}))
            else:
                print(VERSION, schema["$id"])
                for row in rules:
                    print(row["id"], row["stage"], row["description"])
                print(json.dumps(schema, indent=2))
            return 0
        if not args.contract or not relative(args.contract) or not args.root.is_dir():
            raise Usage("supply an existing --root and a relative contract path")
        for variable in ("OPENBLAS_NUM_THREADS", "OMP_NUM_THREADS", "MKL_NUM_THREADS",
                         "BLIS_NUM_THREADS", "VECLIB_MAXIMUM_THREADS", "NUMEXPR_NUM_THREADS"):
            os.environ[variable] = "1"
        soft, hard = resource.getrlimit(resource.RLIMIT_AS)
        ceiling = 2 << 30
        if soft == resource.RLIM_INFINITY or soft > ceiling:
            resource.setrlimit(resource.RLIMIT_AS, (ceiling, hard))
        result = check_snapshot(args.root, args.contract, raw, args.rule, approved)
        if args.json:
            print(canonical(result))
        else:
            render(result)
        return {"pass": 0, "fail": 1, "not_checked": 2}[result["status"]]
    except Exception as exc:
        reason = "usage" if isinstance(exc, Usage) else "checker unavailable"
        print(str(exc) if isinstance(exc, Usage) else type(exc).__name__, file=sys.stderr)
        if "--json" in argv:
            print(canonical({"schema": RESULT, "version": 1, "checker_version": VERSION,
                             "status": "error", "error": reason,
                             "schema_sha256": None, "expected_contract_sha256": None,
                             "contract": {"id": None, "version": None, "sha256": None},
                             "requested": [], "omitted": sorted(RULES), "inputs": [],
                             "rules": dict.fromkeys(RULES, "not_checked"), "findings": []}))
        return 3


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
