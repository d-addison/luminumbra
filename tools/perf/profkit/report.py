"""Plain-text summary and flame graphs from a profile document."""

from __future__ import annotations

from pathlib import Path
from typing import Any

from . import flame, frames
from . import steps as steps_module

MAX_PATH = 16


def _pct(value: float) -> str:
    return f"{value:5.1f} %"


def _rows(title: str, rows: list[dict[str, Any]], limit: int) -> list[str]:
    lines = [f"  {title}"]
    for row in rows[:limit]:
        label = row["name"]
        system = f"  [{row['system']}]" if row.get("system") else ""
        lines.append(f"    {_pct(row['pct'])}  {row['ms']:>10.1f} ms  {label}{system}")
    return lines


def dominant_path(folded: list[list[Any]], floor_pct: float = 20.0, step_pct: float = 1.0) -> list[tuple[str, float]]:
    """The chain of calls holding the most CPU, from the program entry down, as (name, % of all CPU).

    Follows the heaviest callee while it still holds `floor_pct` of everything. A short chain is printed whole; a long one drops the frames whose share is
    within `step_pct` of the one printed before, so it shows where the cost is decided.
    """
    root = flame.build_tree(folded)
    if not root.total:
        return []
    chain: list[tuple[str, float]] = []
    node = root
    while node.children:
        child = max(node.children.values(), key=lambda item: item.total)
        share = 100.0 * child.total / root.total
        if share < floor_pct:
            break
        chain.append((child.name, share))
        node = child
    deduped: list[tuple[str, float]] = []
    for name, share in chain:
        if not deduped or deduped[-1][0] != name:
            deduped.append((name, share))
    chain = deduped
    if len(chain) <= MAX_PATH:
        return chain
    kept: list[tuple[str, float]] = []
    for index, (name, share) in enumerate(chain):
        last = index == len(chain) - 1
        if not kept or abs(kept[-1][1] - share) >= step_pct or last:
            kept.append((name, share))
    return kept


def _path_lines(profile: dict[str, Any]) -> list[str]:
    path = dominant_path((profile.get("folded") or {}).get("all") or [])
    if len(path) < 2:
        return []
    lines = ["  Heaviest call path (share of all CPU time at each step down):"]
    for depth, (name, share) in enumerate(path):
        lines.append(f"    {share:5.1f} %  {'  ' * min(depth, 8)}{name}")
    return lines


def _hitch_sentence(steps: dict[str, Any]) -> list[str]:
    slow = steps.get("slow", {})
    count = slow.get("count", 0)
    total = steps.get("count", 0)
    metric = "CPU time" if steps.get("slow_metric") == "cpu" else "wall time"
    lines = []
    if not count or not total:
        lines.append(f"  No hitches: every step cost about the same {metric}.")
    else:
        typical = steps["typical"]
        centre = typical["cpu_ms"]["p50"] if steps.get("slow_metric") == "cpu" else typical["wall_ms"]["p50"]
        line = (f"  HITCH: {count} of {total} steps ({100.0 * count / total:.1f} %) are slow (over "
                f"{steps['slow_threshold_ms']:.1f} ms of {metric}; a typical step takes {centre:.2f} ms). "
                f"They make up {steps['slow_share_of_step_time_pct']:.0f} % of all step {metric}")
        pattern = steps.get("slow_pattern")
        if pattern and "every" in pattern:
            line += " and " + steps_module.describe_pattern(pattern, "steps")
        elif pattern and "every_ms" in pattern:
            line += f" and recur about every {pattern['every_ms']:.0f} ms"
        lines.append(line + ".")
    moderate = steps.get("moderate_slow")
    if moderate:
        line = (f"  {moderate['count']} more steps were moderately slow ({moderate['cost_ms_p50']:.1f} ms of "
                f"{metric}, up to {moderate['cost_ms_max']:.1f} ms; {moderate['share_of_step_time_pct']:.1f} % of "
                f"all step {metric})")
        if moderate.get("pattern") and "every" in moderate["pattern"]:
            line += f", recurring every {moderate['pattern']['every']} steps"
        lines.append(line + ".")
    waited = steps.get("waiting_only_slow_steps")
    if waited:
        lines.append(f"  {waited} more steps were slow only on the clock (over {steps['wall_slow_threshold_ms']:.1f} ms "
                     "of wall time without the CPU time): the thread waited or was not scheduled.")
    return lines


def render_process(process: dict[str, Any]) -> list[str]:
    lines = [f"== {process['name']} =="]
    wall = process.get("wall_s", 0.0)
    usage = process.get("rusage") or {}
    cpu = usage.get("user_s", 0.0) + usage.get("system_s", 0.0)
    state = "" if process.get("returncode") in (0, None) else f" (exit code {process['returncode']})"
    if process.get("timed_out"):
        state += " (stopped at the time limit)"
    lines.append(f"  Ran {wall:.1f} s of wall time and used {cpu:.1f} s of CPU{state}.")
    profile = process.get("profile")
    if not profile:
        for reason in process.get("reasons", []):
            lines.append(f"  UNEVALUATED: {reason}")
        steps = process.get("steps")
        if steps and steps.get("count"):
            lines.extend(_steps_lines(steps))
        for warning in process.get("warnings", []):
            lines.append(f"  WARNING: {warning}")
        return lines
    overall = profile["overall"]
    if overall["functions_self"]:
        top = overall["functions_self"][0]
        lines.append(f"  Biggest cost: {top['name']} takes {top['pct']:.1f} % of the sampled CPU time.")
    steps = profile.get("steps", {})
    if steps.get("count"):
        lines.extend(_steps_lines(steps))
    lines.extend(_rows("Where the time goes, by function (self time):", overall["functions_self"], 10))
    lines.extend(_rows("... by function including everything it calls:", overall["functions_inclusive"], 8))
    lines.extend(_path_lines(profile))
    lines.extend(_rows("... by system (self):", overall["systems_self"], 6))
    lines.extend(_rows("... by system (including callees):", overall["systems_inclusive"], 6))
    if steps.get("slow_vs_typical"):
        lines.append("  Slow steps versus typical steps (per step, same function):")
        for row in steps["slow_vs_typical"][:6]:
            lines.append(f"    {row['slow_ms_per_step']:>9.2f} ms in a slow step vs "
                         f"{row['typical_ms_per_step']:>7.2f} ms in a typical step  {row['name']}")
    typical = (steps.get("typical") or {}).get("profile")
    if typical and typical.get("functions_self"):
        lines.extend(_rows(f"An ordinary step ({steps['typical']['count']} steps, step thread only) spends its time in:",
                           typical["functions_self"], 8))
    if steps.get("slowest"):
        lines.append("  Slowest steps:")
        for row in steps["slowest"][:3]:
            top = ", ".join(f"{item['name']} {item['pct']:.0f} %" for item in row["top"][:2]) or "no samples"
            lines.append(f"    step {row['index']}: {row['wall_ms']:.1f} ms wall -> {top}")
    lines.append("  Threads (CPU time against wall time; the rest is waiting):")
    for thread in profile["threads"][:8]:
        if "running_pct" in thread:
            lines.append(f"    {thread['tid']:>7} {thread['name'][:18]:<18} running {thread['running_pct']:5.1f} %"
                         f"  waiting {thread['waiting_pct']:5.1f} %  ({thread['cpu_s']:.2f} s CPU)")
        else:
            lines.append(f"    {thread['tid']:>7} {thread['name'][:18]:<18} sampled CPU {thread['sampled_cpu_s']:.2f} s")
    lines.append(f"  Samples: {profile['samples']} kept, {profile['lost_samples']} lost "
                 f"({100 * profile['lost_fraction']:.0f} %).")
    for warning in profile.get("warnings", []):
        lines.append(f"  WARNING: {warning}")
    return lines


def _steps_lines(steps: dict[str, Any]) -> list[str]:
    wall = steps["wall_ms"]
    lines = [f"  Steps: {steps['count']} (found by {steps['source']}). Wall time per step: median "
             f"{wall['p50']:.2f} ms, p95 {wall['p95']:.2f} ms, p99 {wall['p99']:.2f} ms, slowest {wall['max']:.2f} ms."]
    if "cpu_ms" in steps:
        lines.append(f"  The step thread used a median {steps['cpu_ms']['p50']:.2f} ms of CPU per step and waited "
                     f"{steps['waiting_pct_of_wall']:.0f} % of the step time.")
    lines.extend(_hitch_sentence(steps) if "slow" in steps else [])
    return lines


def render_text(document: dict[str, Any]) -> str:
    if document.get("kind") == "frames":
        return frames.render_text(document)
    stamp = document["stamp"]
    repo = stamp["repo"]
    binary = stamp.get("binary") or {}
    load = stamp["load"]
    lines = [f"Profile of scenario '{stamp['scenario']['name']}': {document['status'].upper()}"]
    for reason in document.get("reasons", []):
        lines.append(f"  - {reason}")
    lines.append(f"Source commit {repo['commit'][:10]}{' (modified)' if repo.get('dirty') else ''}; binary "
                 f"{binary.get('build_type', '?')} built with {binary.get('compiler', '?')}; "
                 f"seed {stamp['scenario']['params'].get('seed', '?')}.")
    busy = load.get("machine_busy_pct")
    quiet = "quiet: wall times are usable" if load.get("quiet") else \
        "NOT quiet: wall times are unreliable, so CPU time and counts are used"
    lines.append(f"Machine: {stamp['machine']['cpu']}, {load['cpus']} CPUs, "
                 f"{'?' if busy is None else format(busy, '.0f')} % busy during the run, {quiet}.")
    lines.append("")
    for process in document["processes"]:
        lines.extend(render_process(process))
        lines.append("")
    work = document.get("work") or {}
    if work:
        lines.append("Work counts: " + ", ".join(f"{key} = {value}" for key, value in work.items()))
    return "\n".join(lines).rstrip() + "\n"


def write_flames(document: dict[str, Any], directory: Path) -> list[Path]:
    written = []
    for process in document["processes"]:
        profile = process.get("profile")
        if not profile or not profile.get("folded", {}).get("all"):
            continue
        for kind, title in (("all", "all sampled time"), ("slow", "slow steps only"), ("gpu", "GPU time per pass")):
            folded = profile["folded"].get(kind)
            if not folded:
                continue
            suffix = "" if kind == "all" else f".{kind}"
            path = directory / f"{process['name']}.flame{suffix}.svg"
            name = document["stamp"]["scenario"]["name"]
            path.write_text(flame.render(folded, f"{name} / {process['name']} / {title}"),
                            encoding="utf-8")
            written.append(path)
    return written
