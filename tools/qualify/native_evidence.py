#!/usr/bin/env python3
"""Produce one issue's native evidence with one command per host.

    python3 -B tools/qualify/native_evidence.py 136 --lane linux --out DIR --input server=PATH ...

A passing receipt says the commands passed. It never says the issue is met: the
"remaining" lines name what a person still has to do.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
RECEIPT = "evidence.json"
PRESETS = ("default", "mountains", "archipelago", "cave_dense")
WINDOW = ("--hidden-window", "--no-audio")
HOUR = 3600


class Step:
    def __init__(self, name, argv, timeout=HOUR, run=None, directories=()):
        self.name, self.argv, self.timeout = name, argv, timeout
        self.run, self.directories = run, directories


def tool(*parts):
    return str(ROOT.joinpath(*parts))


def python(script, *args):
    return [sys.executable, "-B", tool(*script.split("/")),
            *(a if callable(a) else str(a) for a in args)]


def only(directory, name):
    """The one artifact called name below directory, resolved when the step runs."""
    def find():
        found = sorted(directory.rglob(name))
        if len(found) != 1:
            raise ValueError(f"expected one {name} under {directory}, found {len(found)}")
        return str(found[0])
    return find


def compare_region_cells(cells):
    """Worker count must not change the moving or replayed world hash."""
    for state, directories in cells.items():
        for artifact, key in (("moving.json", "world_hash"), ("replay.json", "end_world_hash")):
            hashes = {json.loads((d / artifact).read_bytes())[key] for d in directories}
            if len(hashes) != 1 or not all(hashes):
                raise ValueError(f"{state}: {key} differs across worker counts: {sorted(hashes)}")


def region_oracle(out, inputs):
    steps, cells = [], {}
    for state in ("enabled", "disabled"):
        for workers in (1, 2, 4):
            name = f"regions-{state}-w{workers}"
            cell, work = out / name, out / f"{name}-work"
            cells.setdefault(state, []).append(cell)
            steps.append(Step(name, python(
                "tools/qualify/native_regions.py", "cell", "--state", state, "--workers", workers,
                "--server", inputs["server"], "--runtime", inputs["runtime"], "--out", cell,
                "--work", work, "--preset", "default", "--seed", "1337", "--ticks", "90"),
                directories=(cell, work)))
    steps.append(Step("regions-compare", None, run=lambda: compare_region_cells(cells)))
    return steps


def populated_continuation(out, inputs):
    artifact = out / "populated-continuation.json"
    return [Step("continuation", [inputs["server"], "--populated-continuation", "--ticks", "54000",
                                  "--artifact", str(artifact)], 2 * HOUR),
            Step("continuation-check",
                 python("tools/gates/validate_populated_continuation.py", artifact))]


def field_pages(out, inputs):
    steps = []
    for name, flag, check in (("pressure", "--diagnostic-pressure", []),
                              ("shipped", "--shipped-settings", ["--measurement"])):
        packet = out / f"{name}.json"
        steps.append(Step(f"fields-{name}", [inputs["field-evidence"], flag, "--out", str(packet)]))
        steps.append(Step(f"fields-{name}-check",
                          python("tools/perf/field_page_evidence.py", packet, *check)))
    return steps


def storm_reload(out, inputs):
    steps = []
    for phase in ("save", "load"):
        steps.append(Step(f"storm-{phase}", [
            inputs["qa-client"], *WINDOW, "--no-ui", "--scenario", "storm_reload_smoke",
            "--persistence-phase", phase, "--persistence-session-dir", str(out / "storm-session"),
            "--world-preset", "archipelago", "--runtime-artifact-dir", str(out / f"storm-{phase}"),
            "--save-root", str(out / f"storm-{phase}-root")]))
    steps.append(Step("storm-check", python(
        "tools/perf/storm_reload_evidence.py",
        only(out / "storm-save", "storm-reload-phase-save.json"),
        only(out / "storm-load", "storm-reload-phase-load.json"))))
    return steps


def station_manifests(out, inputs):
    return [Step(f"manifest-{p}", python(
        "tools/gates/far_horizon_manifest.py", "--discovery", inputs["discovery"],
        "--preset", p, "--out", out / f"{p}.json")) for p in PRESETS]


def far_horizon(out, inputs):
    steps = []
    for preset in PRESETS:
        manifest = Path(inputs["manifests"]) / f"{preset}.json"
        artifacts = out / f"horizon-{preset}"
        steps.append(Step(f"horizon-{preset}", [
            inputs["qa-client"], "--scenario", "farlod_horizon_smoke", "--auto-create-world",
            "--auto-enter-world", "--timed-run", "680", "--world-preset", preset,
            "--station-manifest", str(manifest), *WINDOW, "--no-ui",
            "--runtime-artifact-dir", str(artifacts),
            "--save-root", str(out / f"horizon-{preset}-saves")], 800))
        steps.append(Step(f"horizon-{preset}-check", python(
            "tools/gates/far_ladder_oracle.py", "validate",
            only(artifacts, "farlod-horizon-ladder-oracle.json"), "--manifest", manifest)))
    return steps


def recovery(out, inputs):
    return [Step("recovery", python(
        "tools/persistence/recovery_qualification_runner.py", "--worker", inputs["worker"],
        "--out-dir", out / "recovery", "--candidate", inputs["candidate"],
        "--require-linux-model"), 2 * HOUR)]


def server_load(out, inputs):
    wer = ["--wer-dump-folder", inputs["wer"]] if "wer" in inputs else []
    return [Step("load-campaign", python(
        "tools/qualify/server_load_qualification.py", "--exe", inputs["load-test"],
        "--out", out / "load", *wer), 24 * HOUR),
        Step("server-smoke", [inputs["server"], "--smoke", "--ticks", "90", "--autosave-ticks",
                              "30", "--artifact", str(out / "smoke.json")])]


def matrix_options(capture, inputs):
    """The record and ingest steps must name the same cells, manifest and client."""
    return ["--client", inputs["client"], "--runtime-root", inputs["runtime"],
            "--out-dir", str(capture.parent / f"{capture.name}.cells"),
            "--build-manifest", str(capture.parent / f"{capture.name}.build.json"),
            "--expected-revision", inputs["candidate"]]


def matrix_record(out, inputs):
    def bind_build():
        build = json.loads(Path(inputs["performance-build"]).read_text(encoding="utf-8-sig"))
        build["client"] = {"sha256": sha256(inputs["client"])}
        build["revision"] = inputs["candidate"]
        with open(out.parent / f"{out.name}.build.json", "x", encoding="ascii") as stream:
            json.dump(build, stream, indent=2)

    return [Step("matrix-build-manifest", None, run=bind_build),
            Step("matrix-record", python("tools/perf/validate_qualification.py", "record",
                                         *matrix_options(out, inputs)), 12 * HOUR)]


def matrix_review(out, inputs):
    options = matrix_options(Path(inputs["captured"]), inputs)
    return [Step("matrix-ingest", python("tools/perf/validate_qualification.py", "ingest", *options)),
            Step("matrix-check", python("tools/perf/validate_qualification.py", "check",
                                        "--expected-revision", inputs["candidate"]))]


def render_crash(out, inputs):
    build = Path(inputs["build-dir"])
    return [Step("render-tests", ["ctest", "--test-dir", str(build), "-R", r"^RenderSmokeTest\.",
                                  "--no-tests=error", "--output-on-failure",
                                  "--output-junit", str(out / "render.junit.xml")], 2 * HOUR),
            Step("crash-bundles", python("tools/perf/render_crash_bundle.py",
                                         "--artifacts", build / "test-artifacts"))]


def full_suites(out, inputs):
    steps = []
    for name, key in (("debug", "debug-dir"), ("asan", "asan-dir")):
        report = out / f"{name}.junit.xml"
        steps.append(Step(f"suite-{name}", ["ctest", "--test-dir", inputs[key], "-j4",
                                            "--no-tests=error", "--output-on-failure",
                                            "--output-junit", str(report)], 8 * HOUR))
        steps.append(Step(f"suite-{name}-skips", python("tools/ci/check_ctest_junit.py", report)))
    return steps


def frontier(out, inputs):
    return [Step(f"frontier-{mode}", [
        "pwsh", "-NoProfile", "-File", tool("tools", "gates", "validate-engine-frontier.ps1"),
        "-Mode", mode, "-BuildPreset", inputs.get("preset", "debug")], 4 * HOUR)
        for mode in ("HeadlessServerTickHeavy", "PopulatedWorldReplay", "PopulatedAsan")]


def far_limits(out, inputs):
    return [Step("far-budget-enforce", python(
        "tools/perf/run_far_budget.py", "enforce", "--client", inputs["client"],
        "--runtime-root", inputs["runtime"], "--build-manifest", inputs["build-manifest"],
        "--budget", inputs["budget"], "--budget-approval", inputs["approval"],
        "--expected-revision", inputs["candidate"], "--out-dir", out / "far-budget"), 8 * HOUR)]


def joined(*builders):
    return lambda out, inputs: [s for build in builders for s in build(out, inputs)]


# (issue, lane) -> (required --input names, step builder, what stays manual)
PLANS = {
    ("2227", "gpu"): (("client", "runtime", "performance-build"), matrix_record,
                      "Preview the forest, shoreline and mountain poses; review the 24 images, "
                      "then run --lane review with --input captured=THIS_OUT."),
    ("2227", "review"): (("client", "runtime", "captured"), matrix_review,
                         "Open the follow-up PR for the ingested matrix.json and identities."),
    ("505", "windows"): (("build-dir",), render_crash,
                         "Crash bundles exist only for clients started by render_runner_process; "
                         "a crash inside a RenderSmokeTest binary leaves no dump. A pass does not "
                         "identify the cause of the original crash."),
    ("508", "linux"): (("worker",), recovery, "Windows guests are #2556."),
    ("69", "windows"): (("load-test", "server"), server_load,
                        "Strict CI and the main-promotion smoke."),
    ("131", "linux"): (("discovery",), station_manifests,
                       "Pass THIS_OUT as --input manifests= to the gpu lane."),
    ("131", "gpu"): (("qa-client", "manifests"), far_horizon,
                     "Review seams and horizon visuals. The manifest script has no mountaintop, "
                     "cave-sightline or edited-terrain station."),
    ("136", "linux"): (("field-evidence", "server", "runtime"),
                       joined(field_pages, region_oracle), "Run the gpu lane."),
    ("136", "gpu"): (("qa-client",), storm_reload, "Run the linux lane."),
    ("141", "linux"): (("debug-dir", "asan-dir", "server", "runtime"),
                       joined(full_suites, populated_continuation, region_oracle),
                       "Run the windows and gpu lanes; update the acceptance documents."),
    ("141", "windows"): ((), frontier, "Independent integrated review."),
    ("141", "gpu"): (("client", "runtime", "build-manifest", "budget", "approval"), far_limits,
                     "The owner must approve the production far-budget limits first."),
}


def sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as stream:
        for block in iter(lambda: stream.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def git(*args):
    return subprocess.check_output(["git", *args], cwd=ROOT, text=True).strip()


def resolve_inputs(required, pairs):
    inputs = {}
    for pair in pairs:
        name, separator, value = pair.partition("=")
        if not separator or not value or name in inputs:
            raise ValueError(f"--input wants one NAME=VALUE each, got {pair!r}")
        inputs[name] = value if name == "preset" else str(Path(value).resolve())
    missing = sorted(set(required) - set(inputs))
    unknown = sorted(set(inputs) - set(required) - {"preset", "wer", "runtime"})
    if missing or unknown:
        raise ValueError(f"missing inputs {missing}, unknown inputs {unknown}")
    absent = sorted(n for n, v in inputs.items() if n != "preset" and not Path(v).exists())
    if absent:
        raise ValueError(f"input paths do not exist: {absent}")
    inputs.setdefault("runtime", str(ROOT))
    return inputs


def execute(steps, out, receipt, cwd):
    """Run in order and stop at the first failure; the receipt is current after each step."""
    def publish(status):
        receipt["status"] = status
        (out / RECEIPT).write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")

    publish("running")
    for step in steps:
        record = {"name": step.name}
        receipt["steps"].append(record)
        try:
            for directory in step.directories:
                directory.mkdir()
            if step.run:
                step.run()
                record["exit_code"] = 0
            else:
                argv = [part() if callable(part) else part for part in step.argv]
                record["argv"] = argv
                with open(out / f"{step.name}.log", "xb") as log:
                    record["exit_code"] = subprocess.run(
                        argv, cwd=cwd, stdout=log, stderr=subprocess.STDOUT,
                        timeout=step.timeout, check=False).returncode
        except (OSError, ValueError, KeyError, subprocess.TimeoutExpired) as error:
            record["error"] = str(error)
        if record.get("exit_code") != 0:
            publish("failed")
            return 1
    publish("commands-passed")
    return 0


def main(argv=None):
    args = sys.argv[1:] if argv is None else argv
    if args and args[0] in ("plan", "capture", "check"):
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import native_measurements
        return native_measurements.main(args)
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("issue", choices=sorted({issue for issue, _ in PLANS}))
    parser.add_argument("--lane", required=True, choices=("linux", "windows", "gpu", "review"))
    parser.add_argument("--out", type=Path, required=True, help="new directory outside the checkout")
    parser.add_argument("--input", action="append", default=[], metavar="NAME=VALUE")
    parser.add_argument("--candidate", help="commit the evidence binds to; must be HEAD")
    parser.add_argument("--dry-run", action="store_true", help="print the steps and run nothing")
    args = parser.parse_args(argv)
    try:
        if (args.issue, args.lane) not in PLANS:
            lanes = sorted(lane for issue, lane in PLANS if issue == args.issue)
            raise ValueError(f"#{args.issue} has lanes {lanes}")
        required, build, remaining = PLANS[args.issue, args.lane]
        inputs = resolve_inputs(required, args.input)
        head = git("rev-parse", "HEAD")
        inputs["candidate"] = args.candidate or head
        out = args.out.resolve()
        if out == ROOT or ROOT in out.parents:
            raise ValueError("--out must be outside the checkout")
        steps = build(out, inputs)
        if args.dry_run:
            for step in steps:
                words = ["<found at run time>" if callable(p) else p
                         for p in step.argv or ["(in-process check)"]]
                print(step.name, " ".join(words))
            print("remaining:", remaining)
            return 0
        if inputs["candidate"] != head or git("status", "--porcelain", "--untracked-files=no"):
            raise ValueError("the checkout must be clean and at --candidate")
        out.mkdir(parents=True)
        files = {n: sha256(v) for n, v in inputs.items() if n != "candidate" and os.path.isfile(v)}
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"native evidence refused: {error}", file=sys.stderr)
        return 2
    receipt = {"schema": "luminumbra.native_evidence.v1", "issue": args.issue, "lane": args.lane,
               "candidate": head, "inputs": inputs, "input_sha256": files,
               "remaining": remaining, "steps": []}
    code = execute(steps, out, receipt, inputs["runtime"])
    print(f"{receipt['status']}: {out / RECEIPT}\nremaining: {remaining}")
    return code


if __name__ == "__main__":
    raise SystemExit(main())
