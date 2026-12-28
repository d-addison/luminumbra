"""Record a scenario and build the profile document."""

from __future__ import annotations

import json
import os
import re
import time
from pathlib import Path
from typing import Any

from . import (DOCUMENT_SCHEMA, TOOL_VERSION, analysis, environment, names, perfscript, runner,
               scenarios, steps)


def _dig(value: Any, path: str) -> Any:
    for part in path.split("."):
        if isinstance(value, dict) and part in value:
            value = value[part]
        else:
            return None
    return value


def analyze_files(script: Path | None, marker_file: Path | None, threads: list[dict], wall_s: float,
                  pid: int | None, period_hint_ns: int, systems: dict,
                  exclude: tuple[str, ...] = ()) -> dict[str, Any]:
    """Build the analysis from a perf-script text file and/or a marker file (either may be missing)."""
    marks, marker_lines_refused = (steps.read_marker_file_checked(marker_file)
                                   if marker_file and marker_file.is_file() else ([], 0))
    dropped = 0
    if not script:
        # Step timing alone is still evidence; build it without a function profile.
        main = steps.main_steps(marks, pid)
        block = analysis._step_block(main, "markers") if main else {"source": "none", "count": 0}
        block["marker_lines_refused"] = marker_lines_refused
        if main:
            metric = analysis.step_metric(main)
            typical, slow, threshold = analysis.classify_steps(main, metric)
            block["slow_metric"] = metric
            block["slow_threshold_ms"] = analysis.ms(threshold)
            block["typical"] = analysis._step_block(typical, "markers")
            block["slow"] = analysis._step_block(slow, "markers")
            total = sum(analysis._step_cost(step, metric) for step in main)
            block["slow_share_of_step_time_pct"] = round(
                100.0 * sum(analysis._step_cost(step, metric) for step in slow) / total, 1) if total else 0.0
            if slow:
                block["slow_pattern"] = steps.period_of([step.index for step in slow])
        result: dict[str, Any] = {"steps": block}
    else:
        parsed = perfscript.parse_file(script, period_hint_ns)
        if exclude:
            parsed, dropped = perfscript.without(parsed, exclude)
        result = analysis.analyze(parsed, marks, threads, wall_s, systems, pid)
        result["marker_lines_refused"] = marker_lines_refused
    if marker_lines_refused:
        result.setdefault("warnings", []).append(
            "Incomplete or implausible step-marker lines were left out "
            f"({marker_lines_refused} refused, {len(marks)} kept)")
    if script and exclude:
        result.setdefault("warnings", []).append(
            f"filtered view: {dropped} samples whose stack contains {', '.join(exclude)} were "
            "left out, so the shares below are shares of the remaining time")
        result["excluded"] = list(exclude)
    return result


def user_data_isolation(directory: Path) -> dict[str, str]:
    """Environment entries that point a child's per-user data and settings at `directory`.

    The server resolves its save folder from these variables and not from --root, so without them
    a recorded run reads and writes the real user's saves."""
    data, config = directory / "data", directory / "config"
    for path in (data, config):
        path.mkdir(parents=True, exist_ok=True)
    return {"XDG_DATA_HOME": str(data), "XDG_CONFIG_HOME": str(config),
            "LOCALAPPDATA": str(data), "APPDATA": str(config)}


def _binary_version(log: Path) -> str | None:
    try:
        with open(log, "r", encoding="utf-8", errors="replace") as handle:
            for _, line in zip(range(40), handle):
                match = re.search(r"Luminumbra headless server (\S+)", line)
                if match:
                    return match.group(1)
    except OSError:
        pass
    return None


def _log_tail(log: Path, count: int = 6) -> list[str]:
    try:
        lines = log.read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return []
    return [line[:240] for line in lines[-count:]]


def record(scenario_name: str, *, out_dir: Path, binaries: dict[str, Path], source: Path,
           overrides: dict[str, str], perf_path: str | None, keep_raw: bool, build_type: str | None,
           compiler: str | None, profile: bool = True, scenario_file: Path | None = None,
           frequency: int | None = None, timeout_s: int | None = None) -> dict[str, Any]:
    out_dir.mkdir(parents=True, exist_ok=True)
    catalogue = scenarios.load(scenario_file)
    port = runner.free_port()
    context = {"port": str(port), "source": str(source)}
    probe = scenarios.expand(catalogue, scenario_name, overrides, {"port": str(port), "source": str(source)})
    for process in probe["processes"]:
        context[f"root:{process['name']}"] = str(out_dir / f"{process['name']}-root")
        context[f"artifact:{process['name']}"] = str(out_dir / f"{process['name']}.artifact.json")
    scenario = scenarios.expand(catalogue, scenario_name, overrides, context)
    binary = binaries.get(scenario["binary"])
    reasons: list[str] = []
    if binary is None or not binary.is_file():
        raise scenarios.ScenarioError(
            f"scenario {scenario_name} needs the {scenario['binary']!r} binary; pass --{scenario['binary']} PATH")
    perf = environment.find_perf(perf_path) if profile else {"path": None, "tried": []}
    if profile and not perf["path"]:
        tried = "; ".join(f"{item['path']}: {item['detail']}" for item in perf["tried"]) or "no perf binary found"
        reasons.append(f"profiler unavailable ({tried}); step timing is reported, function profiles are not")
    frequency = frequency or scenario["frequency_hz"]
    timeout_s = timeout_s or scenario["timeout_s"]
    meter = environment.LoadMeter()
    started = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
    children: list[runner.Child] = []
    try:
        for index, process in enumerate(scenario["processes"]):
            name = process["name"]
            if process.get("needs_root", True):
                root = runner.make_root(Path(context[f"root:{name}"]), source)
            else:
                root = out_dir
            env = dict(os.environ)
            env.update(user_data_isolation(out_dir / f"{name}-user"))
            env["LUMINUMBRA_STEP_MARKERS"] = str(out_dir / f"{name}.steps.tsv")
            (out_dir / f"{name}.steps.tsv").unlink(missing_ok=True)
            argv = [str(binary), *process["args"]]
            profiled = bool(process.get("profile")) and bool(perf["path"])
            if profiled:
                argv = runner.perf_command(perf["path"], out_dir / f"{name}.perf.data", frequency, argv)
            children.append(runner.start(name, argv, env, root, out_dir / f"{name}.log", profiled))
            if index + 1 < len(scenario["processes"]):
                time.sleep(0.5)
        deadline = time.monotonic() + timeout_s
        for child in children:
            if not runner.reap(child, deadline):
                reasons.append(f"{child.name} reached the {timeout_s} s limit and was interrupted")
                for other in children:
                    runner.stop(other)
                break
    finally:
        for child in children:
            runner.stop(child)
    load = meter.finish()
    systems = names.load_systems()
    processes = []
    work: dict[str, Any] = {}
    version = None
    status = "evaluated"
    for child, process in zip(children, scenario["processes"]):
        name = child.name
        threads = child.watcher.finish() if child.watcher else []
        artifact = runner.read_artifact(out_dir / f"{name}.artifact.json")
        script = None
        entry: dict[str, Any] = {
            "name": name, "argv": child.argv, "returncode": child.returncode,
            "wall_s": round(child.wall_s, 3), "rusage": runner.usage_dict(child.rusage),
            "timed_out": child.timed_out, "artifact": artifact, "reasons": [],
        }
        if child.returncode not in (0, None) and not child.timed_out:
            status = "failed"
            entry["reasons"].append(f"exited with code {child.returncode}")
            entry["log_tail"] = _log_tail(child.log)
        version = version or _binary_version(child.log)
        if child.profiled:
            data = out_dir / f"{name}.perf.data"
            script = out_dir / f"{name}.script.txt"
            if not data.is_file() or runner.perf_script(perf["path"], data, script,
                                                        out_dir / f"{name}.script.err") != 0:
                entry["reasons"].append("perf produced no readable data")
                script = None
        period_ns = int(1e9 / frequency)
        analysed = analyze_files(script, out_dir / f"{name}.steps.tsv", threads, child.wall_s,
                                 child.target_pid, period_ns, systems)
        if "overall" in analysed:
            entry["profile"] = analysed
        else:
            entry.update(analysed)
            entry["threads"] = threads
            if process.get("profile") and perf["path"] is None:
                entry["reasons"].append("function profile unevaluated: no usable profiler")
        if script and not keep_raw:
            script.unlink(missing_ok=True)
            (out_dir / f"{name}.perf.data").unlink(missing_ok=True)
        processes.append(entry)
        if artifact and process.get("profile") and not work:
            for key, path in scenario["work"].items():
                value = _dig(artifact, path)
                if value is not None:
                    work[key] = value
        main = (entry.get("profile") or entry).get("steps")
        if main and main.get("count") and "steps_counted" not in work:
            work["steps_counted"] = main["count"]
    if reasons and status == "evaluated":
        status = "unevaluated"
    if not any("profile" in entry for entry in processes) and status == "evaluated":
        status = "unevaluated"
        reasons.append("no process produced a function profile")
    git = environment.git_stamp()
    document = {
        "schema": DOCUMENT_SCHEMA, "tool_version": TOOL_VERSION, "kind": "profile", "status": status,
        "reasons": reasons,
        "stamp": {
            "created_utc": started, "repo": git,
            "binary": {**environment.binary_stamp(binary, build_type, compiler),
                       "reported_version": version},
            "scenario": {"name": scenario_name, "description": scenario["description"],
                         "params": scenario["params"]},
            "machine": environment.machine_stamp(), "load": load,
            "profiler": {"perf": perf.get("path"), "version": perf.get("version"),
                         "event": "cpu-clock:u", "frequency_hz": frequency,
                         "call_graph": "dwarf,8192", "clock": "CLOCK_MONOTONIC",
                         "hardware_counters": bool(perf.get("path")) and environment.hardware_counters(perf["path"])},
        },
        "processes": processes, "work": work,
    }
    return document


def save(document: dict[str, Any], out_dir: Path) -> Path:
    path = out_dir / "profile.json"
    path.write_text(json.dumps(document, indent=1, sort_keys=False) + "\n", encoding="utf-8")
    return path


def document_from_files(name: str, script: Path | None, marker_file: Path | None,
                        frequency: int, exclude: tuple[str, ...] = ()) -> dict[str, Any]:
    """A profile document from raw files only: for fixtures and for samples recorded by hand."""
    analysed = analyze_files(script, marker_file, [], 0.0, None, int(1e9 / frequency), names.load_systems(),
                             exclude)
    entry: dict[str, Any] = {"name": name, "returncode": None, "wall_s": 0.0, "rusage": None,
                             "timed_out": False, "artifact": None, "reasons": []}
    if "overall" in analysed:
        entry["profile"] = analysed
    else:
        entry.update(analysed)
    return {
        "schema": DOCUMENT_SCHEMA, "tool_version": TOOL_VERSION, "kind": "profile",
        "status": "evaluated" if "profile" in entry else "unevaluated",
        "reasons": ["imported from raw files; no binary, build or load stamp"],
        "stamp": {"created_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
                  "repo": environment.git_stamp(), "binary": None,
                  "scenario": {"name": name, "description": "", "params": {}},
                  "machine": environment.machine_stamp(),
                  "load": {"cpus": os.cpu_count() or 1, "machine_busy_pct": None, "quiet": False},
                  "profiler": {"event": "cpu-clock:u", "frequency_hz": frequency}},
        "processes": [entry], "work": {},
    }
