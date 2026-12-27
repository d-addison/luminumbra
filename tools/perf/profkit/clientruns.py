"""Command lines for the client runs that need the graphics card, printed and never run.

The card is booked by its owner, so this tool prepares the exact commands and reads the files they produce (`profile.py frames`). The recipes are data
in profile_scenarios.json (`client_runs`): adding one is a few lines, like a scenario. Every recipe passes `--hidden-window`; there is no way to ask for a
visible one, and the client is never started with `--help` (it boots the game).
"""

from __future__ import annotations

import re
from typing import Any

from .scenarios import ScenarioError

_PLACEHOLDER = re.compile(r"\{([a-z_]+)\}")
SHIPPING = "luminumbra_client_app.exe"
QA = "luminumbra_client_qa_app.exe"


def recipes(catalogue: dict[str, Any]) -> dict[str, Any]:
    return catalogue.get("client_runs") or {}


def _fill(text: str, values: dict[str, str], recipe: str) -> str:
    def replace(match: "re.Match[str]") -> str:
        key = match.group(1)
        if key not in values:
            raise ScenarioError(f"client run {recipe}: no value for {{{key}}}")
        return values[key]
    return _PLACEHOLDER.sub(replace, text)


def command_args(catalogue: dict[str, Any], name: str, overrides: dict[str, str]) -> tuple[list[str], dict[str, str], dict[str, Any]]:
    found = recipes(catalogue)
    if name not in found:
        raise ScenarioError(f"unknown client run {name!r}; known: {', '.join(sorted(found)) or 'none'}")
    recipe = found[name]
    values = {key: str(value) for key, value in recipe.get("params", {}).items()}
    for key in overrides:
        if key not in values:
            raise ScenarioError(f"client run {name} has no parameter {key!r}; it has: {', '.join(sorted(values)) or 'none'}")
    values.update(overrides)
    values.update({"root": "$Root", "out": "$Out"})
    args = [_fill(arg, values, name) for arg in recipe["args"]]
    if "--hidden-window" not in args:
        raise ScenarioError(f"client run {name} must pass --hidden-window")
    if "--help" in args:
        raise ScenarioError(f"client run {name} must not pass --help (it boots the game)")
    return args, values, recipe


def _quote(arg: str) -> str:
    return arg if arg.startswith("$") or re.fullmatch(r"[A-Za-z0-9_.,:=\\/-]+", arg) else "'" + arg.replace("'", "''") + "'"


def _grouped(args: list[str]) -> list[str]:
    """One entry per option, with its value on the same line."""
    grouped: list[str] = []
    for arg in args:
        if arg.startswith("--") or not grouped:
            grouped.append(arg)
        else:
            grouped[-1] += " " + arg
    return grouped


def powershell(catalogue: dict[str, Any], name: str, overrides: dict[str, str]) -> str:
    """PowerShell for the Windows host with the card."""
    args, values, recipe = command_args(catalogue, name, overrides)
    flying = any(arg.partition("=")[0] == "--profile-fly" for arg in args)
    executable = QA if flying else SHIPPING
    # PowerShell reads `$Out\\saves` in a double-quoted string, so path arguments built from variables are quoted that way.
    shown = _grouped([f'"{arg}"' if "$" in arg else _quote(arg) for arg in args])
    lines = [
        f"# {name}: {recipe['description']}",
        "# One client at a time, on the booked quiet window. Nothing here opens a visible window.",
        "$Root = 'C:\\path\\to\\luminumbra'        # the tree that holds bin\\" + executable + " (and tools\\ if a fixture is used)",
        f"$Out  = Join-Path $Root 'profile-out\\{name}'",
        "New-Item -ItemType Directory -Force $Out | Out-Null",
        "Set-Location $Root                        # the client writes logs\\ under its working directory",
        "if (Get-Process luminumbra_client_qa_app,luminumbra_client_app -ErrorAction SilentlyContinue) { throw 'a client is already running' }",
        "$Busy = (Get-Counter '\\Processor(_Total)\\% Processor Time' -SampleInterval 1 -MaxSamples 5 |",
        "         ForEach-Object { $_.CounterSamples.CookedValue } | Measure-Object -Average).Average",
        "\"machine busy before the run: $Busy %\" | Tee-Object \"$Out\\load.txt\"",
        "nvidia-smi --query-gpu=name,driver_version,clocks.sm,utilization.gpu,temperature.gpu --format=csv > \"$Out\\nvidia-smi-before.txt\"",
        f"& \"$Root\\bin\\{executable}\" `",
    ]
    stale = ", ".join(f'"$Root\\{item.replace("/", chr(92))}"' for item in recipe.get("collect", []))
    if stale:
        lines.insert(lines.index("$Busy = (Get-Counter '\\Processor(_Total)\\% Processor Time' -SampleInterval 1 -MaxSamples 5 |"),
                     f"Remove-Item {stale} -ErrorAction SilentlyContinue   # so a failed run cannot leave an older run's files behind")
    lines += [f"    {arg} `" for arg in shown[:-1]] + [f"    {shown[-1]} *> \"$Out\\run.log\""]
    lines.append("\"exit code: $LASTEXITCODE\" | Tee-Object -Append \"$Out\\load.txt\"")
    lines.append("nvidia-smi --query-gpu=name,driver_version,clocks.sm,utilization.gpu,temperature.gpu --format=csv > \"$Out\\nvidia-smi-after.txt\"")
    for item in recipe.get("collect", []):
        lines.append(f"Copy-Item \"$Root\\{item.replace('/', chr(92))}\" $Out")
    lines.append("# Read it anywhere (WSL or Linux) with the tool, passing what the lines above recorded:")
    read = _fill(recipe["read"], {"out": "<the copied profile-out folder>"}, name)
    lines.append(f"#   python3 tools/perf/profile.py {read} --name {name} --load-busy-pct <$Busy> [--quiet] --commit <sha> --build-type Release")
    return "\n".join(lines) + "\n"
