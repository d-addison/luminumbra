"""Budgets for hot paths: a small file of limits that can fail CI, and the evaluation of profile documents against it.

Three kinds of rule, from most to least deterministic:

* `work`   a count the program itself reports (ticks run, items processed). Exact, so it is the kind to prefer in CI.
* `share`  the percentage of sampled CPU time in a function or a system (self or inclusive). Stable only when the
           profile is made the same way each time, so it needs several documents and compares their median.
* `steps`  a number about the slow steps (what share of all step time they take, how many steps are slow).

A rule that cannot be evaluated (no document for its scenario, an unevaluated profile, too few documents, a missing
field) is "unevaluated", never "pass": a gate that silently skips is worse than no gate.
"""

from __future__ import annotations

from typing import Any, Iterable, Sequence

from . import DOCUMENT_SCHEMA, TOOL_VERSION, stats

BUDGET_SCHEMA = 1
KINDS = ("work", "share", "steps")
SHARE_METRICS = ("function_self", "function_inclusive", "system_self", "system_inclusive")
STEP_FIELDS = ("slow_share_of_step_time_pct", "slow_step_pct")
DEFAULT_MIN_DOCUMENTS = 2

PASS, FAIL, UNEVALUATED = "pass", "fail", "unevaluated"


class BudgetError(ValueError):
    pass


def validate(budgets: dict[str, Any]) -> list[dict[str, Any]]:
    """The rules of a budget file, or BudgetError naming the first thing wrong with it."""
    if budgets.get("schema") != BUDGET_SCHEMA:
        raise BudgetError(f"budget file schema must be {BUDGET_SCHEMA}")
    rules = budgets.get("rules")
    if not isinstance(rules, list) or not rules:
        raise BudgetError("budget file has no rules")
    seen: set[str] = set()
    for rule in rules:
        rule_id = rule.get("id")
        if not rule_id or rule_id in seen:
            raise BudgetError(f"rule id missing or repeated: {rule_id!r}")
        seen.add(rule_id)
        if rule.get("kind") not in KINDS:
            raise BudgetError(f"{rule_id}: kind must be one of {', '.join(KINDS)}")
        if not rule.get("scenario"):
            raise BudgetError(f"{rule_id}: needs a scenario")
        if not any(key in rule for key in ("max", "min", "equals")):
            raise BudgetError(f"{rule_id}: needs max, min or equals")
        if rule["kind"] == "share":
            if rule.get("metric") not in SHARE_METRICS:
                raise BudgetError(f"{rule_id}: metric must be one of {', '.join(SHARE_METRICS)}")
            if not rule.get("name"):
                raise BudgetError(f"{rule_id}: share rules need a name")
        if rule["kind"] == "steps" and rule.get("field") not in STEP_FIELDS:
            raise BudgetError(f"{rule_id}: field must be one of {', '.join(STEP_FIELDS)}")
        if rule["kind"] == "work" and not rule.get("path"):
            raise BudgetError(f"{rule_id}: work rules need a path")
    return rules


def _process(document: dict[str, Any], rule: dict[str, Any]) -> dict[str, Any] | None:
    wanted = rule.get("process")
    for process in document.get("processes", []):
        if wanted is None or process.get("name") == wanted:
            return process
    return None


def _profile(process: dict[str, Any]) -> dict[str, Any] | None:
    return process.get("profile") if process else None


def _lookup(root: Any, path: str) -> Any:
    """Dotted path into nested dicts; a trailing `#` is the length of a list."""
    length = path.endswith("#")
    node: Any = root
    for part in path.rstrip("#").split("."):
        if isinstance(node, dict) and part in node:
            node = node[part]
        else:
            return None
    if length:
        return len(node) if isinstance(node, (list, dict)) else None
    return node


def _share(profile: dict[str, Any], rule: dict[str, Any]) -> tuple[float | None, str]:
    table = {"function_self": "functions_self", "function_inclusive": "functions_inclusive",
             "system_self": "systems_self", "system_inclusive": "systems_inclusive"}[rule["metric"]]
    rows = (profile.get("overall") or {}).get(table)
    if rows is None:
        return None, "the profile has no such table"
    for row in rows:
        if row.get("name") == rule["name"]:
            return float(row["pct"]), ""
    if rule.get("must_exist"):
        return None, f"{rule['name']} does not appear in the profile"
    # The tables list only the heaviest rows. A name below the cut-off has a share under the smallest listed row, so a
    # ceiling rule at or above that row is still decided (the share cannot exceed it); anything else is not.
    floor = min((float(row["pct"]) for row in rows), default=0.0)
    if set(rule) & {"min", "equals"} or "max" not in rule or rule["max"] < floor:
        return None, f"{rule['name']} is below the table cut-off ({floor:.2f} %), too small to compare with this limit"
    return 0.0, f"not among the {len(rows)} heaviest rows (each at least {floor:.2f} %); counted as 0 %"


def _steps_value(profile: dict[str, Any], rule: dict[str, Any]) -> tuple[float | None, str]:
    steps = profile.get("steps")
    if not steps:
        return None, "the profile has no step data"
    if steps.get("source") not in ("markers", "frames") and not rule.get("allow_inferred_steps"):
        return None, "steps were inferred from sample gaps, not marked by the engine"
    if rule["field"] == "slow_share_of_step_time_pct":
        value = steps.get("slow_share_of_step_time_pct")
        return (None, "no slow-step share") if value is None else (float(value), "")
    total = steps.get("count") or 0
    slow = (steps.get("slow") or {}).get("count") or 0
    if not total:
        return None, "no steps"
    return 100.0 * slow / total, ""


def _work_value(document: dict[str, Any], process: dict[str, Any] | None, rule: dict[str, Any]) -> Any:
    path = rule["path"]
    if path.startswith("work."):
        return _lookup(document.get("work") or {}, path[len("work."):])
    return _lookup((process or {}).get("artifact") or {}, path)


def _limits(rule: dict[str, Any], value: float) -> str | None:
    """None when the value is inside the rule's limits, else the reason it is not."""
    if "equals" in rule and value != rule["equals"]:
        return f"{value:g} is not {rule['equals']:g}"
    if "max" in rule and value > rule["max"]:
        return f"{value:g} is above the limit {rule['max']:g}"
    if "min" in rule and value < rule["min"]:
        return f"{value:g} is below the limit {rule['min']:g}"
    return None


def _outcome(rule: dict[str, Any], status: str, value: Any, detail: str, documents: int) -> dict[str, Any]:
    return {"id": rule["id"], "kind": rule["kind"], "scenario": rule["scenario"], "status": status, "value": value,
            "limit": {key: rule[key] for key in ("min", "max", "equals") if key in rule}, "detail": detail,
            "documents": documents, "why": rule.get("why", "")}


def evaluate_rule(rule: dict[str, Any], documents: Sequence[dict[str, Any]]) -> dict[str, Any]:
    matching = [doc for doc in documents if ((doc.get("stamp") or {}).get("scenario") or {}).get("name") == rule["scenario"]]
    if not matching:
        return _outcome(rule, UNEVALUATED, None, f"no profile document for scenario {rule['scenario']}", 0)
    usable = [doc for doc in matching if doc.get("status") == "evaluated"]
    if not usable:
        reasons = "; ".join(sorted({r for doc in matching for r in doc.get("reasons", [])})) or "status is not evaluated"
        return _outcome(rule, UNEVALUATED, None, f"every document for {rule['scenario']} is unevaluated ({reasons})", len(matching))
    if rule["kind"] == "work":
        return _evaluate_work(rule, usable)
    needed = 1 if rule.get("single") else int(rule.get("min_documents", DEFAULT_MIN_DOCUMENTS))
    values, notes = [], []
    for doc in usable:
        process = _process(doc, rule)
        profile = _profile(process) if process else None
        if not profile:
            notes.append("a document has no sampled profile for this process")
            continue
        value, note = _share(profile, rule) if rule["kind"] == "share" else _steps_value(profile, rule)
        if value is None:
            notes.append(note)
        else:
            values.append(value)
            if note:
                notes.append(note)
    if len(values) < needed:
        why = f"{len(values)} usable document(s), {needed} needed"
        if notes:
            why += f" ({notes[0]})"
        return _outcome(rule, UNEVALUATED, None, why, len(usable))
    middle = stats.median(values)
    spread = f"median of {len(values)}: {', '.join(f'{v:.1f}' for v in values)}" if len(values) > 1 else "one document"
    breach = _limits(rule, middle)
    detail = breach or "within the limits"
    return _outcome(rule, FAIL if breach else PASS, round(middle, 3), f"{detail} ({spread})" + (f"; {notes[0]}" if notes and not breach else ""), len(values))


def _evaluate_work(rule: dict[str, Any], usable: Sequence[dict[str, Any]]) -> dict[str, Any]:
    values = []
    for doc in usable:
        value = _work_value(doc, _process(doc, rule), rule)
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            return _outcome(rule, UNEVALUATED, None, f"{rule['path']} is missing or not a number in a document", len(usable))
        values.append(float(value))
    if len(set(values)) > 1 and not rule.get("allow_varying"):
        return _outcome(rule, FAIL, values, f"work count differs between documents: {values}; a count should not vary", len(usable))
    breach = _limits(rule, values[0])
    return _outcome(rule, FAIL if breach else PASS, values[0], breach or "within the limits", len(usable))


def evaluate(budgets: dict[str, Any], documents: Iterable[dict[str, Any]]) -> dict[str, Any]:
    rules = validate(budgets)
    documents = [doc for doc in documents if doc.get("schema") == DOCUMENT_SCHEMA and doc.get("kind", "profile") in ("profile", "frames")]
    results = [evaluate_rule(rule, documents) for rule in rules]
    counts = {name: sum(1 for item in results if item["status"] == name) for name in (PASS, FAIL, UNEVALUATED)}
    status = FAIL if counts[FAIL] else UNEVALUATED if counts[UNEVALUATED] else PASS
    return {"schema": DOCUMENT_SCHEMA, "tool_version": TOOL_VERSION, "kind": "check", "status": status, "counts": counts,
            "results": results}


def render_text(result: dict[str, Any]) -> str:
    counts = result["counts"]
    lines = [f"Budget check: {result['status'].upper()} ({counts[PASS]} pass, {counts[FAIL]} fail, {counts[UNEVALUATED]} unevaluated)"]
    marks = {PASS: "PASS         ", FAIL: "FAIL         ", UNEVALUATED: "UNEVALUATED  "}
    for item in result["results"]:
        limit = ", ".join(f"{k} {v:g}" for k, v in item["limit"].items())
        value = "" if item["value"] is None else f" = {item['value']}"
        lines.append(f"  {marks[item['status']]}{item['id']}{value}  (limit: {limit})")
        lines.append(f"               {item['detail']}")
        if item["status"] == FAIL and item["why"]:
            lines.append(f"               why it matters: {item['why']}")
    if counts[UNEVALUATED]:
        lines.append("Unevaluated rules were not checked; they are not passes.")
    return "\n".join(lines) + "\n"


def exit_code(result: dict[str, Any]) -> int:
    return {PASS: 0, FAIL: 1, UNEVALUATED: 3}[result["status"]]
