#!/usr/bin/env python3
"""Measure sampled CPU per guest checkpoint restore in alternating pairs of server builds."""

from __future__ import annotations

import argparse
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
PERF = HERE.parent / "perf"
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(PERF))
from multiplayer_evidence import digest, match_worlds, read_json, require, write_json
from profkit import DOCUMENT_SCHEMA, analysis, compare, perfscript, scenarios

SCENARIO = "session-host-join"
RESTORE = {"Luminumbra::Server::ServerWorldRunner::RestoreSession",
           "Luminumbra::world::RuntimeCheckpoint::Restore"}


def costs(parsed: perfscript.Parsed) -> dict:
    # Use the original samples. The ranked functions and the folded stacks are both capped.
    # Inclusive restore frames can nest, and the JSON time is a subset of restore time.
    require(perfscript.lost_fraction(parsed) <= analysis.LOST_WARNING, "too many lost samples")
    total = restore = json_time = count = 0
    for sample in parsed.samples:
        total += sample.period_ns
        if any(name in RESTORE for name, _ in sample.stack):
            count += 1
            restore += sample.period_ns
            if any(name.startswith("nlohmann::") for name, _ in sample.stack):
                json_time += sample.period_ns
    require(restore > 0, "no guest restore samples, check symbols and call stacks")
    return {"restore_ms": restore / 1e6, "json_in_restore_ms": json_time / 1e6,
            "guest_ms": total / 1e6, "restore_pct": 100 * restore / total,
            "restore_samples": count, "lost_samples": parsed.lost}


def measure(folder: Path, binary_hash: str) -> dict:
    document = read_json(folder / "profile.json")
    require(document["schema"] == DOCUMENT_SCHEMA and document["kind"] == "profile"
            and document["status"] == "evaluated" and not document["reasons"],
            "unevaluated or failed profile")
    stamp = document["stamp"]
    require(stamp["binary"]["sha256"] == binary_hash, "wrong binary in profile")
    # The ephemeral port is a launcher substitution, outside the workload parameters.
    workload = scenarios.expand(scenarios.load(), SCENARIO, {}, {"port": ""})
    scenario = stamp["scenario"]
    require(scenario["name"] == SCENARIO and scenario["params"] == workload["params"],
            "wrong join workload")
    sampler = stamp["profiler"]
    frequency = workload["frequency_hz"]
    require(sampler["event"] == "cpu-clock:u" and sampler["frequency_hz"] == frequency,
            "wrong profiler settings")
    processes = document["processes"]
    require(len(processes) == 2 and {p["name"] for p in processes} == {"host", "guest"},
            "missing host or guest")
    for process in processes:
        require(type(process["returncode"]) is int and process["returncode"] == 0
                and process["timed_out"] is False and not process["reasons"],
                f"{process['name']} did not finish cleanly")
    peers = {p["name"]: p for p in processes}
    host = peers["host"]["artifact"]
    guest = peers["guest"]["artifact"]
    require(host["role"] == "host" and host["most_avatars"] == 2 and host["avatars"] == 1
            and host["waiting_players"] == 0 and guest["role"] == "join"
            and guest["finished"] is True and guest["epochs"] == [1]
            and type(guest["restores"]) is int and guest["restores"] == 1,
            "expected one successful restore and clean departure")
    checkpoint, = host["checkpoints"]
    # The host logs a tick only once. It can see capture before the encoder publishes
    # the wire size. A successful restore and matched hashes prove delivery in that case.
    require(not checkpoint["error"] and 0 < checkpoint["captured_bytes"] <= 128 << 20
            and 0 <= checkpoint["transfer_bytes"] <= 128 << 20, "bad checkpoint")
    if not checkpoint["transfer_bytes"]:
        checkpoint["transfer_bytes"] = None
    matched = match_worlds(host, guest, int(scenario["params"]["guest_ticks"]) // 10)
    require(0 < checkpoint["tick"] < guest["hashes"][0][0]
            and guest["hashes"][-1][0] <= guest["completed_tick"] <= host["ticks"],
            "wrong restore interval")
    profile = peers["guest"]["profile"]
    parsed = perfscript.parse_file(folder / "guest.script.txt", int(1e9 / frequency))
    result = costs(parsed)
    require(len(parsed.samples) == profile["samples"] and parsed.lost == profile["lost_samples"]
            and round(result["guest_ms"], 3) == profile["sampled_cpu_ms"],
            "guest samples disagree with profile")
    return {**result, "profile": folder.name, "matched_ticks": matched, "checkpoint": checkpoint,
            "load": stamp["load"], "machine": stamp["machine"], "binary": stamp["binary"]}


def run(before: Path, after: Path, out: Path, pairs: int) -> dict:
    binaries = {"before": before.resolve(), "after": after.resolve()}
    identities = {name: digest(path) for name, path in binaries.items()}
    require(identities["before"] != identities["after"], "need two distinct server builds")
    require(pairs >= compare.MIN_PAIRS, f"need at least {compare.MIN_PAIRS} pairs")
    out = out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    runs = {"before": [], "after": []}
    for pair in range(pairs):
        for name in (reversed(binaries) if pair % 2 else binaries):
            folder = out / f"{name}-{pair + 1}"
            command = [sys.executable, "-I", "-B", str(PERF / "profile.py"), "record", SCENARIO,
                       "--server", str(binaries[name]), "--out-dir", str(folder), "--keep-raw"]
            with (out / f"{folder.name}.log").open("xb") as log:
                subprocess.run(command, stdout=log, stderr=subprocess.STDOUT, check=True)
            runs[name].append(measure(folder, identities[name]))
    first = runs["before"][0]
    for group in runs.values():
        for item in group:
            require(item["machine"] == first["machine"], "machine changed")
            for key in ("compiler", "build_type"):
                setting = item["binary"][key]
                require(setting and setting != "unknown" and setting == first["binary"][key],
                        f"missing or different {key}")
    result = compare.summarise([r["restore_ms"] for r in runs["before"]],
                               [r["restore_ms"] for r in runs["after"]])
    require(result["pairs"] == pairs, "incomplete pair")
    reduced = result["verdict"] == "real" and result["interval_pct"][1] < 0
    report = {"schema": "guest-restore/1", "scenario": SCENARIO, "runs": runs,
              "restore_ms": result, "clearly_reduced": reduced}
    write_json(out / "comparison.json", report)
    return report


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before", required=True, type=Path)
    parser.add_argument("--after", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--pairs", type=int, default=compare.MIN_PAIRS)
    args = parser.parse_args()
    try:
        report = run(args.before, args.after, args.out, args.pairs)
    except (OSError, ValueError, KeyError, TypeError, subprocess.CalledProcessError) as error:
        print(f"guest restore comparison refused: {error}", file=sys.stderr)
        return 2
    print(report["restore_ms"]["sentence"])
    return 0 if report["clearly_reduced"] else 1


if __name__ == "__main__":
    sys.exit(main())
