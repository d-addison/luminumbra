"""Compare two builds of one scenario with alternating runs and a stated confidence.

Each run is a plain run of the scenario (no sampler), so the sampler's own cost does not enter the
comparison. The runs alternate A B, B A, A B ... so a slow minute on a shared machine hits both
builds. The measure is CPU time per step (from the step markers) or CPU time per work unit, never
the wall clock, unless the load meter says the machine was quiet.

The verdict is one of:
  real              the difference is outside what the run-to-run spread explains
  noise             no difference was seen, and the data is good enough to rule out one above
                    `min_effect` (the smallest difference this run could have seen is stated)
  not-enough-data   no difference was seen, but the spread is too wide to rule out a difference
                    of interest: run more pairs or on a quieter machine
"""

from __future__ import annotations

import math
import statistics
from pathlib import Path
from typing import Any, Callable, Sequence

from . import DOCUMENT_SCHEMA, TOOL_VERSION, environment, scenarios, stats

COMPARE_KIND = "compare"
MIN_PAIRS = 6
Z_ALPHA = 1.96      # two-sided 5 % significance
Z_POWER = 0.84      # 80 % power
DEFAULT_MIN_EFFECT = 0.05


def run_measures(document: dict[str, Any], process: str | None = None) -> dict[str, Any]:
    """Pull the comparable numbers out of one (plain) run document.

    Returns CPU seconds of the process, the step CPU mean when step markers exist, the work
    counts, and the primary measure with its name.
    """
    processes = document.get("processes") or []
    chosen = None
    for entry in processes:
        if process is None or entry.get("name") == process:
            chosen = entry
            break
    if chosen is None:
        return {"primary": None, "primary_name": None, "reasons": ["no such process in the run"]}
    usage = chosen.get("rusage") or {}
    cpu_s = (usage.get("user_s") or 0.0) + (usage.get("system_s") or 0.0)
    work = document.get("work") or {}
    profile = chosen.get("profile") or chosen
    steps = profile.get("steps") or {}
    cpu_ms = steps.get("cpu_ms") or {}
    out: dict[str, Any] = {"cpu_s": round(cpu_s, 4), "work": work, "returncode": chosen.get("returncode"),
                           "step_cpu_mean_ms": None, "primary": None, "primary_name": None, "reasons": []}
    out["marker_lines_refused"] = profile.get("marker_lines_refused",
                                             steps.get("marker_lines_refused", 0))
    if cpu_ms.get("count"):
        out["step_cpu_mean_ms"] = cpu_ms["mean"]
        out["step_count"] = cpu_ms["count"]
        out["primary"] = cpu_ms["mean"]
        out["primary_name"] = "step CPU time (ms per step)"
    counted = work.get("steps_counted") or work.get("steps") or work.get("ticks")
    if counted:
        out["cpu_s_per_work_ms"] = round(1000.0 * cpu_s / counted, 6)
        if out["primary"] is None:
            out["primary"] = out["cpu_s_per_work_ms"]
            out["primary_name"] = "process CPU time (ms per step, includes start-up)"
    if out["primary"] is None and cpu_s:
        out["primary"] = cpu_s
        out["primary_name"] = "process CPU time (s)"
        out["reasons"].append("no step or work count: CPU time of the whole run is compared")
    if chosen.get("returncode") not in (0, None):
        out["reasons"].append(f"exit code {chosen.get('returncode')}")
    return out


# Two-sided 95 % Student t critical values by degrees of freedom (stdlib has no t distribution).
_T95 = {1: 12.706, 2: 4.303, 3: 3.182, 4: 2.776, 5: 2.571, 6: 2.447, 7: 2.365, 8: 2.306, 9: 2.262,
        10: 2.228, 11: 2.201, 12: 2.179, 13: 2.160, 14: 2.145, 15: 2.131, 16: 2.120, 17: 2.110,
        18: 2.101, 19: 2.093, 20: 2.086, 25: 2.060, 30: 2.042, 40: 2.021, 60: 2.000}


def t_interval(values: Sequence[float]) -> tuple[float, float]:
    """95 % interval of the mean. Used instead of a bootstrap, which is too narrow for few pairs."""
    n = len(values)
    if n < 2:
        return (-math.inf, math.inf)
    degrees = n - 1
    key = max((k for k in _T95 if k <= degrees), default=1)
    critical = _T95[key] if degrees <= 60 else 1.96
    half = critical * statistics.stdev(values) / math.sqrt(n)
    mean = statistics.fmean(values)
    return (mean - half, mean + half)


def minimum_detectable(log_ratios: Sequence[float]) -> float:
    """Smallest relative change (a fraction) this many pairs at this spread would show, 80 % power."""
    n = len(log_ratios)
    if n < 2:
        return math.inf
    spread = statistics.stdev(log_ratios)
    return math.expm1((Z_ALPHA + Z_POWER) * spread / math.sqrt(n))


def summarise(first: Sequence[float], second: Sequence[float], *, min_effect: float = DEFAULT_MIN_EFFECT,
              seed: int = 1) -> dict[str, Any]:
    """Paired comparison of two lists of the same measure (lower is better). `second` vs `first`."""
    pairs = [(a, b) for a, b in zip(first, second) if a and b and a > 0 and b > 0]
    n = len(pairs)
    result: dict[str, Any] = {"pairs": n, "min_effect_pct": round(100 * min_effect, 2)}
    if n == 0:
        result.update(verdict="not-enough-data", sentence="No usable pair of runs.", change_pct=None)
        return result
    logs = [math.log(b / a) for a, b in pairs]
    centre = statistics.fmean(logs)
    low, high = t_interval(logs)
    positive = sum(1 for value in logs if value > 0)
    negative = sum(1 for value in logs if value < 0)
    p_sign = stats.sign_test_p(positive, negative)
    mde = minimum_detectable(logs)
    change = math.expm1(centre)
    result.update(
        change_pct=round(100 * change, 2),
        interval_pct=[round(100 * math.expm1(max(low, -20.0)), 2), round(100 * math.expm1(min(high, 20.0)), 2)],
        first_median=round(stats.median([a for a, _ in pairs]), 6),
        second_median=round(stats.median([b for _, b in pairs]), 6),
        second_slower_in=positive, second_faster_in=negative, sign_test_p=round(p_sign, 4),
        spread_pct=round(100 * (math.expm1(statistics.stdev(logs)) if n > 1 else math.inf), 2),
        smallest_detectable_pct=None if math.isinf(mde) else round(100 * mde, 2),
    )
    excludes_zero = low > 0 or high < 0
    if n < MIN_PAIRS:
        verdict = "not-enough-data"
        sentence = f"Only {n} pairs; at least {MIN_PAIRS} are needed before a verdict."
    elif excludes_zero and p_sign <= 0.05:
        verdict = "real"
        word = "slower" if change > 0 else "faster"
        sentence = (f"The second build is {abs(result['change_pct']):.1f} % {word} "
                    f"(95 % interval {result['interval_pct'][0]:+.1f} % to {result['interval_pct'][1]:+.1f} %; "
                    f"{max(positive, negative)} of {n} pairs agree).")
    elif mde <= min_effect:
        verdict = "noise"
        sentence = (f"No reliable difference was seen (mean {result['change_pct']:+.1f} %, interval "
                    f"{result['interval_pct'][0]:+.1f} % to {result['interval_pct'][1]:+.1f} %). "
                    f"These {n} pairs could have shown a difference of {100 * mde:.1f} % or more, "
                    f"so the builds are equal within that.")
    else:
        verdict = "not-enough-data"
        sentence = (f"No difference was seen, but these {n} pairs could only have shown a difference of "
                    f"{100 * mde:.1f} % or more (wanted {100 * min_effect:.0f} %). "
                    f"Run more pairs or wait for a quieter machine.")
    result.update(verdict=verdict, sentence=sentence)
    return result


def run_pairs(pairs: int, run_one: Callable[[str, int], dict[str, Any]],
              process: str | None = None) -> dict[str, Any]:
    """Run `pairs` alternating pairs. `run_one(label, index)` returns a run document for build A or B."""
    runs: dict[str, list[dict[str, Any]]] = {"A": [], "B": []}
    order: list[str] = []
    for index in range(pairs):
        labels = ("A", "B") if index % 2 == 0 else ("B", "A")
        for label in labels:
            order.append(label)
            runs[label].append(run_one(label, index))
    measures = {label: [run_measures(doc, process) for doc in docs] for label, docs in runs.items()}
    return {"order": order, "runs": runs, "measures": measures}


def build_document(*, scenario: str, builds: dict[str, dict[str, Any]], measures: dict[str, list[dict[str, Any]]],
                   order: Sequence[str], min_effect: float, load: dict[str, Any], stamp: dict[str, Any],
                   work_equal: bool | None) -> dict[str, Any]:
    names = {m.get("primary_name") for label in measures for m in measures[label] if m.get("primary_name")}
    primary = [[m.get("primary") for m in measures[label]] for label in ("A", "B")]
    summary = summarise([v or 0 for v in primary[0]], [v or 0 for v in primary[1]], min_effect=min_effect)
    secondary = None
    cpu = [[m.get("cpu_s") for m in measures[label]] for label in ("A", "B")]
    if any(cpu[0]) and any(cpu[1]):
        secondary = summarise([v or 0 for v in cpu[0]], [v or 0 for v in cpu[1]], min_effect=min_effect)
    status = "evaluated"
    reasons: list[str] = []
    warnings = []
    for label in ("A", "B"):
        refused = sum(m.get("marker_lines_refused", 0) for m in measures[label])
        if refused:
            warnings.append(f"Build {label} had damaged step-marker data ({refused} refused). "
                            "Missing steps can bias the comparison.")
    if summary["pairs"] == 0:
        status = "unevaluated"
        reasons.append("no run produced a measure")
    if work_equal is False:
        reasons.append("the two builds ran different step counts; compare per-step numbers only")
    if not load.get("quiet"):
        reasons.append("machine not quiet: CPU time only, wall time was not compared")
    return {
        "schema": DOCUMENT_SCHEMA, "tool_version": TOOL_VERSION, "kind": COMPARE_KIND, "status": status,
        "reasons": reasons, "warnings": warnings, "stamp": stamp, "scenario": scenario,
        "builds": builds, "load": load,
        "run_order": list(order), "measure": sorted(names)[0] if len(names) == 1 else sorted(names),
        "result": summary, "process_cpu_result": secondary,
        "runs": {label: [{"primary": m.get("primary"), "cpu_s": m.get("cpu_s"),
                          "marker_lines_refused": m.get("marker_lines_refused", 0),
                          "work": m.get("work")} for m in measures[label]] for label in ("A", "B")},
    }


def render_text(document: dict[str, Any]) -> str:
    result = document.get("result") or {}
    lines = [f"Compare: {document.get('scenario')}  (A = {document['builds']['A'].get('label')}, "
             f"B = {document['builds']['B'].get('label')})",
             f"Measure: {document.get('measure')}, lower is better; {result.get('pairs')} alternating pairs.",
             f"Verdict: {str(result.get('verdict', 'unevaluated')).upper()}", result.get("sentence", "")]
    if result.get("smallest_detectable_pct") is not None:
        lines.append(f"Smallest difference this run could detect at the current load: "
                     f"{result['smallest_detectable_pct']:.1f} % (spread of pairs {result.get('spread_pct')} %).")
    secondary = document.get("process_cpu_result")
    if secondary and secondary.get("change_pct") is not None:
        lines.append(f"Whole-process CPU time agrees: {secondary['verdict']} ({secondary['change_pct']:+.1f} %)."
                     if secondary["verdict"] == result.get("verdict") else
                     f"Whole-process CPU time says: {secondary['verdict']} ({secondary['change_pct']:+.1f} %).")
    load = document.get("load") or {}
    lines.append(f"Machine: {load.get('machine_busy_pct')} % busy, load {load.get('loadavg1_start')}"
                 f"-{load.get('loadavg1_end')} on {load.get('cpus')} CPUs; "
                 + ("quiet." if load.get("quiet") else "not quiet, so CPU time was used, not wall time."))
    for reason in document.get("reasons", []):
        lines.append(f"Note: {reason}")
    for warning in document.get("warnings", []):
        lines.append(f"WARNING: {warning}")
    return "\n".join(line for line in lines if line) + "\n"


def compare_binaries(scenario: str, binary_a: Path, binary_b: Path, *, out_dir: Path, source: Path, pairs: int,
                     overrides_a: dict[str, str], overrides_b: dict[str, str], min_effect: float,
                     label_a: str, label_b: str, build_type: str | None, compiler: str | None,
                     process: str | None = None, timeout_s: int | None = None) -> dict[str, Any]:
    """Run the scenario `pairs` times per build, alternating, and return the compare document.

    `overrides_*` are scenario parameters per build (the self-test uses them to plant a slowdown in B).
    """
    from . import record as recorder   # late: record pulls in the whole sampler stack

    kind = scenarios.load()["scenarios"][scenario]["binary"]
    meter = environment.LoadMeter()
    out_dir.mkdir(parents=True, exist_ok=True)
    binaries = {"A": binary_a, "B": binary_b}
    overrides = {"A": overrides_a, "B": overrides_b}

    def run_one(label: str, index: int) -> dict[str, Any]:
        run_dir = out_dir / f"run-{index:02d}-{label}"
        return recorder.record(scenario, out_dir=run_dir, binaries={kind: binaries[label]}, source=source,
                               overrides=overrides[label], perf_path=None, keep_raw=False, build_type=build_type,
                               compiler=compiler, profile=False, timeout_s=timeout_s)

    outcome = run_pairs(pairs, run_one, process)
    load = meter.finish()
    first = outcome["runs"]["A"][0] if outcome["runs"]["A"] else {}
    second = outcome["runs"]["B"][0] if outcome["runs"]["B"] else {}
    work_equal = None
    if first.get("work") and second.get("work"):
        keys = [k for k in ("steps", "ticks", "steps_counted") if k in first["work"] and k in second["work"]]
        work_equal = all(first["work"][k] == second["work"][k] for k in keys)
    builds = {}
    for label, binary, text in (("A", binary_a, label_a), ("B", binary_b, label_b)):
        builds[label] = {"label": text, **environment.binary_stamp(binary, build_type, compiler),
                         "params": overrides[label]}
    stamp = {"repo": environment.git_stamp(), "machine": environment.machine_stamp()}
    return build_document(scenario=scenario, builds=builds, measures=outcome["measures"], order=outcome["order"],
                          min_effect=min_effect, load=load, stamp=stamp, work_equal=work_equal)
