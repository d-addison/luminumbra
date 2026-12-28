"""Scenario files: which processes to start, with which arguments, and which to profile."""

from __future__ import annotations

import json
import re
from pathlib import Path
from typing import Any

SCENARIO_FILE = Path(__file__).resolve().parent.parent / "profile_scenarios.json"
_PLACEHOLDER = re.compile(r"\{([a-z_]+)\}")


class ScenarioError(ValueError):
    pass


def load(path: Path | None = None) -> dict[str, Any]:
    document = json.loads((path or SCENARIO_FILE).read_text(encoding="utf-8"))
    if document.get("schema") != 1:
        raise ScenarioError("unsupported scenario file schema")
    return document


def parse_params(values: list[str] | None) -> dict[str, str]:
    params = {}
    for value in values or []:
        name, separator, text = value.partition("=")
        if not separator or not name:
            raise ScenarioError(f"--param expects name=value, got {value!r}")
        params[name] = text
    return params


def expand(document: dict[str, Any], name: str, overrides: dict[str, str],
           context: dict[str, str]) -> dict[str, Any]:
    """The scenario with every placeholder filled. A placeholder with no value is an error."""
    scenarios = document["scenarios"]
    if name not in scenarios:
        raise ScenarioError(f"unknown scenario {name!r}; known: {', '.join(sorted(scenarios))}")
    scenario = scenarios[name]
    values = {key: str(value) for key, value in scenario.get("params", {}).items()}
    for key in overrides:
        if key not in values:
            raise ScenarioError(f"scenario {name} has no parameter {key!r}; it has: "
                                f"{', '.join(sorted(values)) or 'none'}")
    values.update(overrides)
    processes = []
    for process in scenario["processes"]:
        local = dict(values)
        local.update(context)
        local["root"] = context.get(f"root:{process['name']}", "")
        local["artifact"] = context.get(f"artifact:{process['name']}", "")
        args = []
        for argument in process["args"]:
            def fill(match: re.Match) -> str:
                if match.group(1) not in local:
                    raise ScenarioError(f"scenario {name}: no value for {{{match.group(1)}}}")
                return local[match.group(1)]
            args.append(_PLACEHOLDER.sub(fill, argument))
        processes.append({**process, "args": args})
    return {"name": name, "description": scenario.get("description", ""),
            "binary": scenario["binary"], "params": values, "work": scenario.get("work", {}),
            "processes": processes,
            "frequency_hz": scenario.get("frequency_hz", document["defaults"]["frequency_hz"]),
            "timeout_s": scenario.get("timeout_s", document["defaults"]["timeout_s"])}
