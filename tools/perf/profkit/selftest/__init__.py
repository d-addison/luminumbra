"""`profile.py selftest`: prove the tool on a program whose defects are known.

Builds `planted.cpp` (a slow function, two helpers, and a hitch every tenth step) and checks that:
  1. the planted slow function and the periodic hitch are named, and the hitch is shown as a hitch
     recurring every 10 steps, not averaged into the typical step;
  2. two runs of the same build are reported as equal (never "real");
  3. a build with a planted 10 % slowdown is reported as slower by about 10 %, or, when the machine is
     too loaded for that, honestly as undetectable, with the smallest detectable difference stated.

Each check is PASS, FAIL or INCONCLUSIVE (the data could not decide, which is stated, not hidden).
Without g++ or a working perf the run is "unevaluated", never a pass.
"""

from __future__ import annotations

import json
import shutil
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

from .. import compare, environment, record as recorder, report, scenarios

SOURCE = Path(__file__).resolve().parent / "planted.cpp"
PLANTED_SLOW = "planted::planted_slow_function"
PLANTED_HITCH = "planted::planted_periodic_hitch"
SLOWDOWN_PERCENT = 10
UNEVALUATED = 3


def build(repo: Path, out_dir: Path) -> tuple[Path | None, str]:
    compiler = shutil.which("g++") or shutil.which("clang++")
    if not compiler:
        return None, "no C++ compiler (g++ or clang++) on this machine"
    binary = out_dir / "planted"
    result = subprocess.run(
        [compiler, "-O1", "-g", "-fno-omit-frame-pointer", "-std=c++20", "-I", str(repo / "src"), str(SOURCE),
         "-o", str(binary)], capture_output=True, text=True, check=False)
    if result.returncode != 0:
        return None, "planted.cpp did not build: " + result.stderr.strip()[-400:]
    return binary, compiler


def check_naming(document: dict[str, Any]) -> list[dict[str, Any]]:
    """Checks on a profile of the planted program. Pure function of the document (unit-tested)."""
    out: list[dict[str, Any]] = []
    process = (document.get("processes") or [{}])[0]
    profile = process.get("profile") or {}
    steps = profile.get("steps") or {}
    names = [(item["name"], item["ms"]) for item in (profile.get("overall") or {}).get("functions_self", [])]
    by_name = {name: ms for name, ms in names}
    total = sum(ms for _, ms in names) or 1.0

    typical = steps.get("slow_vs_typical") or []
    typical_top = max(typical, key=lambda item: item["typical_ms_per_step"], default=None)
    out.append(_check("the planted slow function is the top function of an ordinary step",
                      bool(typical_top) and typical_top["name"] == PLANTED_SLOW,
                      f"top of ordinary steps: {typical_top['name'] if typical_top else 'none'}"))
    share = 100.0 * by_name.get(PLANTED_SLOW, 0.0) / total
    out.append(_check("the planted slow function holds about 37 % of all CPU time (30-45 % accepted)",
                      30.0 <= share <= 45.0, f"measured {share:.1f} %"))
    slow_top = max(typical, key=lambda item: item["slow_ms_per_step"], default=None)
    out.append(_check("the planted hitch function is the top function of the slow steps",
                      bool(slow_top) and slow_top["name"] == PLANTED_HITCH,
                      f"top of slow steps: {slow_top['name'] if slow_top else 'none'}"))
    pattern = steps.get("slow_pattern") or {}
    out.append(_check("the slow steps are reported as recurring every 10th step",
                      pattern.get("every") == 10 and pattern.get("agreement", 0) >= 0.7,
                      f"pattern: {pattern or 'none'}"))
    slow_count = (steps.get("slow") or {}).get("count", 0)
    count = steps.get("count", 0)
    expected = count // 10
    out.append(_check("about one step in ten is classed slow, so the hitch is not averaged away",
                      bool(count) and abs(slow_count - expected) <= max(2, expected // 5),
                      f"{slow_count} slow of {count} steps"))
    return out


def _check(name: str, ok: bool, detail: str) -> dict[str, Any]:
    return {"check": name, "result": "PASS" if ok else "FAIL", "detail": detail}


def check_equal(result: dict[str, Any]) -> dict[str, Any]:
    verdict = result.get("verdict")
    detail = f"{result.get('sentence', '')}"
    if verdict == "noise":
        return {"check": "two runs of one build are reported as equal", "result": "PASS", "detail": detail}
    if verdict == "not-enough-data":
        return {"check": "two runs of one build are reported as equal", "result": "INCONCLUSIVE",
                "detail": "no false difference was claimed, but the load was too noisy to confirm equality: " + detail}
    return {"check": "two runs of one build are reported as equal", "result": "FAIL",
            "detail": "claimed a difference between identical builds: " + detail}


def check_slowdown(result: dict[str, Any]) -> dict[str, Any]:
    name = f"a planted {SLOWDOWN_PERCENT} % slowdown is detected, or honestly reported as undetectable"
    verdict = result.get("verdict")
    low, high = (result.get("interval_pct") or [None, None])
    if verdict == "real":
        right = result["change_pct"] > 0 and low is not None and low <= SLOWDOWN_PERCENT <= high + 2.0
        return {"check": name, "result": "PASS" if right else "FAIL", "detail": result["sentence"]}
    mde = result.get("smallest_detectable_pct")
    if verdict == "not-enough-data" and (mde is None or mde > SLOWDOWN_PERCENT * 0.5):
        return {"check": name, "result": "INCONCLUSIVE",
                "detail": "undetectable at this load: " + result.get("sentence", "")}
    return {"check": name, "result": "FAIL", "detail": "missed a planted slowdown: " + result.get("sentence", "")}


def run(args: Any, repo: Path) -> int:
    out_dir = Path(args.out_dir) if args.out_dir else repo / "build" / "profile" / f"selftest-{time.strftime('%Y%m%dT%H%M%SZ', time.gmtime())}"
    out_dir.mkdir(parents=True, exist_ok=True)
    perf = environment.find_perf(args.perf)
    if not perf["path"]:
        detail = "; ".join(f"{item['path']}: {item['detail']}" for item in perf["tried"]) or "no perf binary found"
        print(f"selftest UNEVALUATED: no working sampler ({detail}). This is not a pass.")
        return UNEVALUATED
    binary, note = build(repo, out_dir)
    if binary is None:
        print(f"selftest UNEVALUATED: {note}. This is not a pass.")
        return UNEVALUATED
    checks: list[dict[str, Any]] = []
    print(f"selftest: built {binary.name} with {note}; sampling with {perf['path']}")

    document = recorder.record("selftest-planted", out_dir=out_dir / "profile", binaries={"planted": binary},
                               source=repo, overrides={"steps": "400"}, perf_path=perf["path"], keep_raw=False,
                               build_type="selftest -O1 -g", compiler=note, frequency=999)
    recorder.save(document, out_dir / "profile")
    report.write_flames(document, out_dir / "profile")
    (out_dir / "profile" / "summary.txt").write_text(report.render_text(document), encoding="utf-8")
    if document["status"] != "evaluated":
        print("selftest UNEVALUATED/FAILED: the planted profile did not complete:", "; ".join(document["reasons"]))
        return UNEVALUATED if document["status"] == "unevaluated" else 1
    checks += check_naming(document)

    common = dict(source=repo, pairs=args.pairs, min_effect=0.05, build_type="selftest -O1 -g", compiler=note,
                  overrides_a={"steps": "100"})
    equal = compare.compare_binaries("selftest-planted", binary, binary, out_dir=out_dir / "equal",
                                     overrides_b={"steps": "100"}, label_a="planted", label_b="planted (again)", **common)
    checks.append(check_equal(equal["result"]))
    slower = compare.compare_binaries("selftest-planted", binary, binary, out_dir=out_dir / "slower",
                                      overrides_b={"steps": "100", "slowdown": str(SLOWDOWN_PERCENT)},
                                      label_a="planted", label_b=f"planted +{SLOWDOWN_PERCENT} %", **common)
    checks.append(check_slowdown(slower["result"]))
    for sub, doc in (("equal", equal), ("slower", slower)):
        (out_dir / sub / "compare.json").write_text(json.dumps(doc, indent=1) + "\n", encoding="utf-8")
        (out_dir / sub / "compare.txt").write_text(compare.render_text(doc), encoding="utf-8")

    failed = [c for c in checks if c["result"] == "FAIL"]
    inconclusive = [c for c in checks if c["result"] == "INCONCLUSIVE"]
    lines = ["Self-test of tools/perf/profile.py", ""]
    for c in checks:
        lines.append(f"  {c['result']:<12} {c['check']}\n               {c['detail']}")
    lines.append("")
    load = slower["load"]
    lines.append(f"Machine during the comparisons: {load.get('machine_busy_pct')} % busy, "
                 f"{'quiet' if load.get('quiet') else 'not quiet'}.")
    verdict = "FAILED" if failed else ("PASSED with inconclusive checks" if inconclusive else "PASSED")
    lines.append(f"Result: {verdict} ({len(checks)} checks, {len(failed)} failed, {len(inconclusive)} inconclusive).")
    text = "\n".join(lines) + "\n"
    (out_dir / "selftest.txt").write_text(text, encoding="utf-8")
    (out_dir / "selftest.json").write_text(json.dumps({"checks": checks, "result": verdict}, indent=1) + "\n",
                                           encoding="utf-8")
    print(text)
    print(f"details: {out_dir}")
    return 1 if failed else 0
