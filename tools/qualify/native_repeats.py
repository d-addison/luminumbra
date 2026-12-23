#!/usr/bin/env python3
"""Native evidence family `repeats`: the historical server-load crash roster.

The campaign is 100 literal gtest names, each started in its own process twenty
times (2,000 fresh starts), on the MSVC lane, in one ordered chain. The roster is
frozen in `server_load_cases.json` and pinned by digest here. Every start is one
job. Each job depends on the one before it, so the process runner seals every
later job `blocked` after the first fault or lost observation; no further start
is launched. Each start goes through `repeat_qualification.run_qualification`
with `--count 1 --expected-tests 1` and the unchanged 120 second guard, never
with `--allow-no-dumps`.

Family contract: `FAMILY`, `recipes`, `observe`, `reduce`, `dry_fixtures`.
"""

from __future__ import annotations

import contextlib
import hashlib
import io
import json
import os
import re
import shutil
import signal
import sys
import xml.etree.ElementTree as ET
from pathlib import Path
from typing import Any, Callable, Mapping, Sequence

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import native_plan as np_  # noqa: E402
import native_process as proc  # noqa: E402
import repeat_qualification as rq  # noqa: E402
from native_plan import (  # noqa: E402
    Job, OutputSpec, PlanError, Recipe, canonical_bytes, canonical_digest, expect_int,
    expect_mapping, is_sha256, loads_strict, missing_observation, observation,
    observations_document,
)

FAMILY = "repeats"
ISSUES = (69,)
LANE_ROLE = "gtest"
CASES_PATH = HERE / "server_load_cases.json"
CASES_SCHEMA = "luminumbra.server_load_cases.v1"
CAMPAIGN_SCHEMA = "luminumbra.native_repeat_campaign.v1"
DUMPS_SCHEMA = "luminumbra.repeat_dumps.v1"
RECEIPT_NAME = "repeat-receipt.json"

# The pin lives in code as well as in the roster file, so editing the roster and
# its recorded digest together is still refused.
PINNED_ROSTER_SHA256 = "b735e23ad503aa1c92bfdcfa180b34e21c6a3cce02d6e5c023eca5b852a07537"
ROSTER_COUNT = 100
REPETITIONS = 20
FIXTURE_SEED = 1337
GUARD_SECONDS = int(rq.DEFAULT_TIMEOUT_SECONDS)
TIMEOUT_SOURCE = "repeat_qualification.DEFAULT_TIMEOUT_SECONDS"
ARGV_TAIL = ("--gtest_output=json:{job_dir}/gtest.json", "--gtest_catch_exceptions=0")
NAME_PATTERN = re.compile(r"[A-Za-z0-9_]+(/[A-Za-z0-9_]+)?\.[A-Za-z0-9_]+(/[0-9]+)?")
ANALYSIS_FILES = {"modules": "modules.txt", "symbols": "symbols.txt", "stack": "stack.txt"}
LOG_TAIL_BYTES = 2000
NOTES = ("a client exit such as 0xCFFFFFFF is a separate client observation and never a repeat result",
         "no later start follows the first fault or lost observation",
         "an unstarted case is never a pass and a skip is never counted as one")


# --------------------------------------------------------------------------
# Roster
# --------------------------------------------------------------------------

def _key(text: str) -> bytes:
    return text.encode("utf-8")


def roster_digest(names: Sequence[str]) -> str:
    """sha256 of the names sorted by UTF-8 bytes, each followed by a newline."""
    return hashlib.sha256("".join(name + "\n" for name in sorted(names, key=_key)).encode("utf-8")).hexdigest()


def load_cases(path: Path | str = CASES_PATH) -> dict:
    """Read, derive and verify the frozen roster. Any drift is refused."""
    document = loads_strict(Path(path).read_bytes())
    expect_mapping(document, "server load cases",
                   ("schema", "description", "historical", "focal", "literal_methods",
                    "literal_suite", "parameterised", "roster_count", "roster_sha256",
                    "roster_digest_rule", "repetitions", "process_starts",
                    "per_start_guard_seconds", "history"),
                   ("schema", "historical", "focal", "literal_methods", "literal_suite",
                    "parameterised", "roster_count", "roster_sha256", "repetitions",
                    "process_starts", "per_start_guard_seconds"))
    if document["schema"] != CASES_SCHEMA:
        raise PlanError("wrong-cases-schema")
    param = expect_mapping(document["parameterised"], "parameterised",
                           ("suite", "test", "first_index", "last_index", "derivation"),
                           ("suite", "test", "first_index", "last_index"))
    methods = document["literal_methods"]
    if not isinstance(methods, list) or not all(isinstance(item, str) for item in methods):
        raise PlanError("bad-literal-methods")
    first = expect_int(param["first_index"], "first_index", minimum=0)
    last = expect_int(param["last_index"], "last_index", minimum=first)
    names = [f"{document['literal_suite']}.{method}" for method in methods]
    names += [f"{param['suite']}.{param['test']}/{index}" for index in range(first, last + 1)]
    if len(set(names)) != len(names):
        raise PlanError("duplicate-roster-name")
    if len(names) != ROSTER_COUNT or document["roster_count"] != ROSTER_COUNT:
        raise PlanError("roster-count", f"{len(names)} names, expected {ROSTER_COUNT}")
    for name in names:
        if NAME_PATTERN.fullmatch(name) is None:
            raise PlanError("roster-name-not-exact", name)
    digest = roster_digest(names)
    if digest != PINNED_ROSTER_SHA256 or document["roster_sha256"] != PINNED_ROSTER_SHA256:
        raise PlanError("roster-digest-mismatch", digest)
    if document["focal"] not in names:
        raise PlanError("focal-not-in-roster")
    if document["repetitions"] != REPETITIONS or document["process_starts"] != ROSTER_COUNT * REPETITIONS:
        raise PlanError("repetition-count-changed")
    if document["per_start_guard_seconds"] != GUARD_SECONDS:
        raise PlanError("guard-changed", f"{document['per_start_guard_seconds']} != {GUARD_SECONDS}")
    history = document["historical"]
    expect_mapping(history, "historical", ("revision", "source_file", "fixture_class",
                                           "fixture_world_seed", "focal_boot"),
                   ("revision", "fixture_world_seed"))
    if history["fixture_world_seed"] != FIXTURE_SEED:
        raise PlanError("fixture-seed-changed")
    return {"names": sorted(names, key=_key), "focal": document["focal"], "document": document,
            "roster_sha256": digest, "literal": {f"{document['literal_suite']}.{m}" for m in methods}}


def campaign_order(names: Sequence[str], focal: str, repetitions: int) -> list[tuple[str, int]]:
    """Focal first, then the remaining names in UTF-8 byte order; ascending repetitions."""
    rest = sorted((name for name in names if name != focal), key=_key)
    return [(name, rep) for name in [focal, *rest] for rep in range(1, repetitions + 1)]


def case_workload(case: str, cases: Mapping[str, Any]) -> dict:
    """Distinct in-test inputs recorded apart from the fixture seed; a gtest seed never selects content."""
    if case == cases["focal"]:
        boot = cases["document"]["historical"].get("focal_boot", {})
        return {"kind": "server-boot", **{key: boot[key] for key in sorted(boot)}}
    match = re.fullmatch(r".*/(\d+)", case)
    if match:
        index = int(match.group(1))
        return {"kind": "parameterised", "param_index": index, "entry_point": index // 30,
                "damage_kind": index % 30}
    return {"kind": "fixture-only"}


def short_name(case: str) -> str:
    match = re.fullmatch(r".*/(\d+)", case)
    if match:
        return f"param-{int(match.group(1)):02d}"
    return case.partition(".")[2]


def expected_argv(case: str) -> tuple[str, ...]:
    """The only command line a repeat job may carry: no shuffle, repeat or random seed."""
    return ("{executable}", f"--gtest_filter={case}", *ARGV_TAIL)


def _job_id(lane: str, index: int, rep: int, case: str) -> str:
    return f"{lane}/{FAMILY}/{index:04d}-r{rep:02d}-{short_name(case)}"


def _outputs() -> tuple[OutputSpec, ...]:
    return (OutputSpec("receipt", RECEIPT_NAME), OutputSpec("gtest", "gtest.json", False),
            OutputSpec("log", "iteration.log", False), OutputSpec("dumps", "dumps.json"),
            OutputSpec("diagnostic", ANALYSIS_FILES["modules"], False),
            OutputSpec("diagnostic", ANALYSIS_FILES["symbols"], False),
            OutputSpec("diagnostic", ANALYSIS_FILES["stack"], False))


# --------------------------------------------------------------------------
# Recipes
# --------------------------------------------------------------------------

def recipes(inputs: Mapping[str, Any]) -> list[Recipe]:
    config = inputs["families"][FAMILY]
    expect_mapping(config, FAMILY, ("lane", "discovery", "dry_names", "dry_repetitions"), ("lane",))
    lane = config["lane"]
    dry = inputs["candidate"] == np_.ZERO_SHA
    cases = load_cases()
    names, repetitions = cases["names"], REPETITIONS
    if dry and "dry_names" in config:
        names = sorted(set(config["dry_names"]) | {cases["focal"]}, key=_key)
        if not set(names) <= set(cases["names"]):
            raise PlanError("dry-names-outside-roster")
        repetitions = expect_int(config.get("dry_repetitions", 2), "dry_repetitions", minimum=1)
    elif "dry_names" in config or "dry_repetitions" in config:
        raise PlanError("dry-overrides-in-native-plan")
    discovery = config.get("discovery")
    if discovery is None:
        if not dry:
            raise PlanError("discovery-required", "list the tests of the same build")
        discovery_set, discovery_sha = None, ""
    else:
        if not isinstance(discovery, list) or not all(isinstance(item, str) for item in discovery):
            raise PlanError("bad-discovery")
        discovery_set, discovery_sha = set(discovery), canonical_digest(sorted(discovery, key=_key))
    record = inputs["lanes"].get(lane)
    if record is None or LANE_ROLE not in record["roles"]:
        raise PlanError("repeat-lane-lacks-gtest-role", lane)
    pinned = record["roles"][LANE_ROLE].get("sha256")
    if pinned is None and not dry:
        raise PlanError("gtest-binary-unpinned", "bind the build digest in the lane role")
    order = campaign_order(names, cases["focal"], repetitions)
    jobs: list[Job] = []
    previous = ""
    for index, (case, rep) in enumerate(order):
        job_id = _job_id(lane, index, rep, case)
        blocked = ""
        if discovery_set is not None and case not in discovery_set:
            blocked = "case-absent-from-same-build-discovery"
        jobs.append(Job(
            id=job_id, family=FAMILY, issues=ISSUES, kind="native", role=LANE_ROLE,
            argv=expected_argv(case), outputs=_outputs(), timeout_seconds=GUARD_SECONDS,
            timeout_source=TIMEOUT_SOURCE, depends=(previous,) if previous else (),
            seed=FIXTURE_SEED,
            seed_note="the fixture world seed 1337; a gtest shuffle seed never selects world content",
            blocked_reason=blocked,
            attributes={
                "campaign_index": index, "campaign_total": len(order), "case": case,
                "repetition": rep, "focal": case == cases["focal"],
                "workload": case_workload(case, cases), "fixture_seed": FIXTURE_SEED,
                "exe_sha256": pinned, "expected_tests": 1, "guard_seconds": GUARD_SECONDS,
                "allow_no_dumps": False, "roster_sha256": cases["roster_sha256"],
                "discovery_sha256": discovery_sha, "wer_directory": "wer"}))
        previous = job_id
    return [Recipe(id="repeats", family=FAMILY, issues=ISSUES, jobs=tuple(jobs),
                   description="100 x 20 ordered fresh starts of the historical server-load roster")]


# --------------------------------------------------------------------------
# Executor: one fresh start per job through the unchanged producer
# --------------------------------------------------------------------------

def argv_problem(argv: Sequence[str], job_dir: Path | str | None = None) -> str | None:
    """Why `argv` is not the exact single-case command, or None."""
    argv = list(argv)
    if len(argv) != 4:
        return "repeat argv must be the executable, one exact filter, the JSON output and catch_exceptions=0"
    if not argv[1].startswith("--gtest_filter=") or len(argv[1]) == len("--gtest_filter="):
        return "missing exact gtest filter"
    case = argv[1][len("--gtest_filter="):]
    if NAME_PATTERN.fullmatch(case) is None:
        return "gtest filter is not one exact name"
    if job_dir is not None and argv[2] not in {
        f"--gtest_output=json:{Path(job_dir) / 'gtest.json'}",
        f"--gtest_output=json:{job_dir}/gtest.json",
    }:
        return "gtest output is not the job's gtest.json"
    if argv[2].split(":", 1)[0] != "--gtest_output=json" or argv[3] != "--gtest_catch_exceptions=0":
        return "unexpected gtest flag"
    return None


def _file_entry(path: Path, job_dir: Path) -> dict:
    stat = path.stat()
    try:
        shown = path.resolve().relative_to(job_dir.resolve()).as_posix()
    except ValueError:
        shown = "external/" + path.name
    return {"path": shown, "sha256": np_.file_sha256(path), "size": stat.st_size}


def _clean_iteration(receipt: Any, iteration: Any) -> bool:
    """The producer summary and the underlying process outcome must agree."""
    return (isinstance(receipt, dict) and receipt.get("status") == "passed"
            and receipt.get("failure_count") == 0 and receipt.get("first_failure") is None
            and receipt.get("exit_code_histogram") == {"exit:0": 1}
            and isinstance(iteration, dict) and iteration.get("status") == "exit:0"
            and iteration.get("failed") is False and iteration.get("failure_reason") is None
            and type(iteration.get("exit_code")) is int and iteration["exit_code"] == 0
            and "signal" in iteration and iteration["signal"] is None and iteration.get("timed_out") is False
            and not iteration.get("executable_identity_error") and not iteration.get("launch_error")
            and not iteration.get("cleanup_errors") and iteration.get("crash_artifacts") == [])


class RepeatExecutor:
    """Runs one start through `run_qualification` and harvests it into the job directory.

    It never passes `--allow-no-dumps`. A wrong-name success, a collection error or a
    missing report returns a nonzero exit so the runner seals the job failed and
    blocks every later start.
    """

    collects_dumps = True

    def __init__(self, *, wer_dump_folder: Path | str | None = None,
                 qualify: Callable[[Any, list], int] | None = None,
                 analyzer: Callable[[Sequence[Path], Path], Mapping[str, bytes]] | None = None) -> None:
        self.wer_dump_folder = wer_dump_folder
        self.qualify = qualify or rq.run_qualification
        self.analyzer = analyzer
        self.requests: list[proc.ExecRequest] = []

    def __call__(self, request: proc.ExecRequest) -> proc.ExecResult:
        self.requests.append(request)
        job_dir = Path(request.job_dir)
        problem = argv_problem(request.argv, job_dir)
        if problem is None and request.timeout_seconds != GUARD_SECONDS:
            problem = f"guard changed to {request.timeout_seconds} seconds"
        if problem is not None:
            request.stderr_path.write_text(f"refused: {problem}\n", encoding="utf-8")
            request.stdout_path.write_bytes(b"")
            return proc.ExecResult(exit_code=2)
        case = request.argv[1][len("--gtest_filter="):]
        work = job_dir / "work"
        scratch = work / "repeat"
        scratch.mkdir(parents=True, exist_ok=True)
        receipt_path = scratch / "receipt.json"
        args = ["--exe", request.argv[0], "--gtest-filter", case, "--cwd", str(work),
                "--count", "1", "--expected-tests", "1", "--timeout-seconds", str(GUARD_SECONDS),
                "--receipt", str(receipt_path)]
        if self.wer_dump_folder is not None:
            args += ["--wer-dump-folder", str(self.wer_dump_folder)]
        parsed = rq.parse_args(args)
        out, err = io.StringIO(), io.StringIO()
        code = 1
        previous = {key: os.environ.get(key) for key in request.environment}
        try:
            os.environ.update(request.environment)
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                try:
                    code = self.qualify(parsed, [])
                except Exception as error:  # a producer abort is a lost observation, not a pass
                    err.write(f"producer aborted: {type(error).__name__}: {error}\n")
        finally:
            for key, value in previous.items():
                if value is None:
                    os.environ.pop(key, None)
                else:
                    os.environ[key] = value
        request.stdout_path.write_text(out.getvalue(), encoding="utf-8")
        request.stderr_path.write_text(err.getvalue(), encoding="utf-8")
        return self._harvest(request, case, code, receipt_path, scratch)

    def _harvest(self, request, case, code, receipt_path, scratch) -> proc.ExecResult:
        job_dir = Path(request.job_dir)
        try:
            receipt = loads_strict(receipt_path.read_bytes())
            iteration = receipt["iterations"][0]
        except (OSError, ValueError, KeyError, IndexError, TypeError):
            return proc.ExecResult(exit_code=code or 1)
        (job_dir / RECEIPT_NAME).write_bytes(receipt_path.read_bytes())
        for key, name in (("gtest_json", "gtest.json"), ("log_path", "iteration.log")):
            source = Path(str(iteration.get(key, "")))
            if source.is_file():
                shutil.copyfile(source, job_dir / name)
        dumps: dict[str, Any] = {"schema": DUMPS_SCHEMA, "collected": [], "uncollected": [],
                                 "collection_errors": list(iteration.get("collection_errors", []))}
        crash_dir = Path(str(iteration.get("crash_dir", "")))
        located: list[Path] = []
        for artifact in iteration.get("crash_artifacts", []):
            base = Path(str(artifact))
            candidates = [base] if base.is_absolute() else [crash_dir / base, scratch / base]
            found = next((item for item in candidates if item.is_file()), None)
            if found is None:
                dumps["uncollected"].append({"name": str(artifact), "reason": "artifact not found"})
            else:
                located.append(found)
                dumps["collected"].append(_file_entry(found, job_dir))
        if self.analyzer is not None and located:
            try:
                for name, data in self.analyzer(located, job_dir).items():
                    if name in ANALYSIS_FILES.values():
                        (job_dir / name).write_bytes(data)
            except Exception as error:
                # Analysis must never replace the process exception or lose the dump inventory.
                dumps["collection_errors"].append(f"dump analysis: {type(error).__name__}: {error}")
        (job_dir / "dumps.json").write_bytes(canonical_bytes(dumps))
        observed, problems = _gtest_identity((job_dir / "gtest.json").read_bytes()
                                             if (job_dir / "gtest.json").is_file() else None)
        faulted = (code != 0 or not _clean_iteration(receipt, iteration)
                   or iteration.get("collection_errors") != [] or receipt.get("collection_error_count") != 0
                   or not (job_dir / "iteration.log").is_file() or observed != case or bool(problems))
        if not faulted:
            shutil.rmtree(scratch, ignore_errors=True)
        exit_code = iteration.get("exit_code")
        signum = signal.Signals.__members__.get(str(iteration.get("signal")))
        if faulted and not (isinstance(exit_code, int) and exit_code != 0):
            exit_code = None if iteration.get("signal") or iteration.get("timed_out") else 1
        return proc.ExecResult(exit_code=exit_code if faulted else 0, signal=int(signum) if signum else None,
                               timed_out=bool(iteration.get("timed_out")))


def executor_for(bindings: proc.Bindings, **kwargs: Any) -> RepeatExecutor:
    """Executor for a lane: the WER folder (or core location) comes from the `wer` directory."""
    folder = bindings.directories.get("wer")
    return RepeatExecutor(wer_dump_folder=folder, **kwargs)


# --------------------------------------------------------------------------
# Observation
# --------------------------------------------------------------------------

def _gtest_identity(raw: bytes | None) -> tuple[str | None, list[str]]:
    """The full name the report actually ran, and any structural problems."""
    if raw is None:
        return None, ["gtest JSON absent"]
    try:
        report = loads_strict(raw)
    except (ValueError, np_.NativeBatchError):
        return None, ["gtest JSON unreadable"]
    if not isinstance(report, dict):
        return None, ["gtest JSON is not an object"]
    problems = []
    if report.get("tests") != 1:
        problems.append(f"tests={report.get('tests')}")
    if report.get("failures") != 0 or report.get("errors") != 0:
        problems.append(f"failures={report.get('failures')} errors={report.get('errors')}")
    suites = report.get("testsuites")
    if not isinstance(suites, list) or len(suites) != 1 or not isinstance(suites[0], dict):
        return None, problems + ["not exactly one suite"]
    cases = suites[0].get("testsuite")
    if not isinstance(cases, list) or len(cases) != 1 or not isinstance(cases[0], dict):
        return None, problems + ["not exactly one case"]
    case = cases[0]
    if case.get("status") != "RUN" or case.get("result") != "COMPLETED":
        problems.append("case was not run to completion")
    suite_name, case_name = suites[0].get("name"), case.get("name")
    if not isinstance(suite_name, str) or not isinstance(case_name, str):
        return None, problems + ["unnamed case"]
    return f"{suite_name}.{case_name}", problems


def _hex(code: Any) -> str | None:
    if isinstance(code, int) and not isinstance(code, bool) and code > 255:
        return f"0x{code & 0xFFFFFFFF:08X}"
    return None


def _flag(name: str, ok: bool | None, reason: str = "") -> dict:
    if ok is None:
        return missing_observation(name, "flag", reason or "not observed")
    return observation(name, 1 if ok else 0, "flag", kind="flag", rule="equals", limit=1,
                       limit_source="native_repeats contract")


def observe(job: Job, files: Mapping[str, bytes]) -> dict:
    attrs = job.attributes
    case = attrs["case"]
    evidence: dict[str, Any] = {
        "case": case, "repetition": attrs["repetition"], "campaign_index": attrs["campaign_index"],
        "job_argv": list(job.argv), "fixture_seed": attrs["fixture_seed"],
        "workload": attrs["workload"], "gaps": []}
    gaps: list[str] = evidence["gaps"]
    raw = files.get(RECEIPT_NAME)
    started = raw is not None
    entries = [_flag("started", started)]
    if not started:
        reason = "no repeat receipt: the start was not made or its receipt was lost"
        for name in ("receipt_valid", "case_matches", "process_clean", "collection_clean",
                     "exe_identity", "argv_exact"):
            entries.append(_flag(name, None, reason))
        evidence["outcome"] = "not-started"
        return observations_document(job.id, entries, evidence)

    receipt: Any = None
    iteration: dict = {}
    try:
        receipt = loads_strict(raw)
        iteration = receipt["iterations"][0]
        receipt_ok = (receipt["schema"] == rq.SCHEMA and receipt["count"] == 1
                      and len(receipt["iterations"]) == 1 and receipt["expected_tests"] == 1
                      and receipt["timeout_seconds"] == float(GUARD_SECONDS)
                      and receipt["environment"].get("allow_no_dumps") is False
                      and receipt["status"] in ("passed", "failed"))
        command = receipt["command"]
        exe_sha = receipt["exe"]["sha256"]
    except (ValueError, KeyError, IndexError, TypeError, AttributeError, np_.NativeBatchError):
        receipt, receipt_ok, command, exe_sha = None, False, [], None
        gaps.append("repeat receipt unreadable or incomplete")
    evidence["receipt_sha256"] = hashlib.sha256(raw).hexdigest()
    entries.append(_flag("receipt_valid", receipt_ok))
    entries.append(_flag("argv_exact", (len(command) == 4 and command[1] == f"--gtest_filter={case}"
                                        and command[2].startswith("--gtest_output=json:")
                                        and command[3] == "--gtest_catch_exceptions=0")))
    pinned = attrs.get("exe_sha256")
    if pinned is None:
        entries.append(_flag("exe_identity", is_sha256(exe_sha)))
    else:
        entries.append(_flag("exe_identity", exe_sha == pinned))
    evidence["exe_sha256"] = exe_sha

    gtest_raw = files.get("gtest.json")
    observed_name, gtest_problems = _gtest_identity(gtest_raw)
    if gtest_raw is not None:
        evidence["gtest_json_sha256"] = hashlib.sha256(gtest_raw).hexdigest()
    evidence["observed_name"] = observed_name
    if gtest_raw is None:
        entries.append(_flag("case_matches", None, "gtest JSON absent"))
    else:
        entries.append(_flag("case_matches", observed_name == case and not gtest_problems))
    status = iteration.get("status") if isinstance(iteration, dict) else None
    clean = _clean_iteration(receipt, iteration)
    entries.append(_flag("process_clean", clean))
    exit_code = iteration.get("exit_code") if isinstance(iteration, dict) else None
    collection = iteration.get("collection_errors") if isinstance(iteration, dict) else None
    if isinstance(exit_code, int) and not isinstance(exit_code, bool):
        entries.append(observation("exit_code", exit_code, "exit_code", kind="count"))
    else:
        entries.append(missing_observation("exit_code", "exit_code",
                                           f"no exit code ({status or 'unknown status'})"))
    evidence.update(iteration_status=status, exit_code=exit_code, exit_code_hex=_hex(exit_code),
                    signal=iteration.get("signal") if isinstance(iteration, dict) else None,
                    timed_out=iteration.get("timed_out") if isinstance(iteration, dict) else None,
                    failure_reason=iteration.get("failure_reason") if isinstance(iteration, dict) else None,
                    command=command, gtest_problems=gtest_problems,
                    collection_errors=collection if isinstance(collection, list) else [])
    log = files.get("iteration.log")
    if log is not None:
        evidence["log_sha256"] = hashlib.sha256(log).hexdigest()
        evidence["log_tail"] = log[-LOG_TAIL_BYTES:].decode("utf-8", "replace")
    dumps: dict | None = None
    if files.get("dumps.json") is not None:
        try:
            dumps = loads_strict(files["dumps.json"])
            expect_mapping(dumps, "dumps", ("schema", "collected", "uncollected", "collection_errors"),
                           ("schema", "collected", "uncollected", "collection_errors"))
            if (dumps["schema"] != DUMPS_SCHEMA
                    or not all(isinstance(dumps[key], list) for key in ("collected", "uncollected", "collection_errors"))
                    or not all(isinstance(message, str) for message in dumps["collection_errors"])):
                raise ValueError("invalid dump inventory")
        except (ValueError, np_.NativeBatchError):
            dumps = None
            gaps.append("dumps.json unreadable")
    evidence["dumps"] = dumps["collected"] if dumps else []
    collection_clean = (log is not None and collection == [] and receipt_ok
                        and receipt.get("collection_error_count") == 0
                        and dumps == {"schema": DUMPS_SCHEMA, "collected": [], "uncollected": [],
                                      "collection_errors": []})
    entries.append(_flag("collection_clean", collection_clean))
    faulted = not (clean and observed_name == case and not gtest_problems and collection_clean)
    evidence["outcome"] = "fault" if faulted else "clean"
    if faulted:
        if log is None:
            gaps.append("iteration log missing")
        # Explicit evidence gaps for everything a fault investigation needs.
        if dumps is None:
            entries.append(missing_observation("dump_evidence", "flag", "no dump record for a faulted start"))
            gaps.append("no dump record")
        elif not dumps["collected"]:
            entries.append(missing_observation("dump_evidence", "flag", "no dump collected for a faulted start"))
            gaps.append("no dump collected")
        elif dumps["uncollected"] or dumps["collection_errors"]:
            entries.append(missing_observation("dump_evidence", "flag", "dump collection was partial"))
            gaps.append("dump collection partial")
        else:
            entries.append(_flag("dump_evidence", True))
        for label, name in ANALYSIS_FILES.items():
            present = files.get(name)
            if present:
                entries.append(_flag(f"{label}_available", True))
                evidence[f"{label}_sha256"] = hashlib.sha256(present).hexdigest()
            else:
                entries.append(missing_observation(f"{label}_available", "flag",
                                                   f"{name} was not produced for this fault"))
                gaps.append(f"{label} not produced")
        for message in (dumps or {}).get("collection_errors", []):
            if message not in evidence["collection_errors"]:
                evidence["collection_errors"].append(message)
        for message in evidence["collection_errors"]:
            gaps.append(f"collection: {message}")
    return observations_document(job.id, entries, evidence)


# --------------------------------------------------------------------------
# Reduction
# --------------------------------------------------------------------------

_REQUIRED_FLAGS = ("started", "receipt_valid", "argv_exact", "exe_identity", "case_matches",
                   "process_clean", "collection_clean")


def local_state(document: Mapping[str, Any] | None) -> tuple[str, list[str]]:
    """A start's own verdict, ignoring the chain. Missing evidence is never a pass."""
    if document is None:
        return "blocked", ["not-started"]
    values = {entry["name"]: entry["value"] for entry in document["observations"]
              if entry["status"] == "observed"}
    if values.get("started") != 1:
        return "blocked", ["not-started"]
    reasons = [name for name in _REQUIRED_FLAGS if values.get(name) != 1]
    return ("fail", reasons) if reasons else ("pass", [])


def check_campaign(jobs: Sequence[Job], mode: str) -> list[str]:
    """Why the planned jobs are not the frozen ordered campaign, if they are not."""
    if not jobs:
        return []
    problems: list[str] = []
    cases = load_cases()
    ordered = sorted(jobs, key=lambda job: job.attributes["campaign_index"])
    names = sorted({job.attributes["case"] for job in ordered}, key=_key)
    reps = max(job.attributes["repetition"] for job in ordered)
    expected = campaign_order(names, cases["focal"], reps)
    if [(job.attributes["case"], job.attributes["repetition"]) for job in ordered] != expected:
        problems.append("campaign order differs from focal first, byte order, ascending repetitions")
    if [job.attributes["campaign_index"] for job in ordered] != list(range(len(ordered))):
        problems.append("campaign indexes are not contiguous")
    for position, job in enumerate(ordered):
        want = (ordered[position - 1].id,) if position else ()
        if tuple(job.depends) != want:
            problems.append(f"{job.id} is not chained to its predecessor")
            break
        if job.argv != expected_argv(job.attributes["case"]) or job.timeout_seconds != GUARD_SECONDS:
            problems.append(f"{job.id} changed the exact command or the guard")
            break
    if mode != "dry":
        if names != cases["names"] or reps != REPETITIONS or len(ordered) != ROSTER_COUNT * REPETITIONS:
            problems.append("native campaign is not 100 names x 20 starts")
        if any(job.attributes.get("allow_no_dumps") for job in ordered):
            problems.append("allow-no-dumps is refused")
    return problems


def aggregate(plan: Any, observations: Mapping[str, dict]) -> dict:
    """The campaign receipt: counts, first fault, evidence gaps and per-start states."""
    states: dict[str, str] = {}
    campaigns: dict[str, dict] = {}
    by_lane: dict[str, list[Job]] = {}
    for job in plan.jobs:
        if job.family == FAMILY:
            by_lane.setdefault(job.lane, []).append(job)
    for lane, jobs in sorted(by_lane.items()):
        jobs.sort(key=lambda job: job.attributes["campaign_index"])
        problems = check_campaign(jobs, plan.mode)
        first: dict | None = None
        launched_after: list[str] = []
        starts = []
        for job in jobs:
            document = observations.get(job.id)
            state, reasons = local_state(document)
            if problems:
                state, reasons = "blocked", ["campaign-not-the-frozen-roster"]
            elif first is not None:
                if state != "blocked":
                    state, reasons = "fail", ["launched-after-first-fault"] + reasons
                    launched_after.append(job.id)
            elif state != "pass":
                evidence = (document or {}).get("evidence", {})
                first = {"job": job.id, "campaign_index": job.attributes["campaign_index"],
                         "case": job.attributes["case"], "repetition": job.attributes["repetition"],
                         "state": state, "reasons": reasons, "evidence": evidence}
            states[job.id] = state
            starts.append({"job": job.id, "case": job.attributes["case"],
                           "repetition": job.attributes["repetition"], "state": state,
                           "reasons": reasons})
        total = len(jobs)
        passed = sum(1 for item in starts if item["state"] == "pass")
        started = sum(1 for item in starts if item["reasons"][:1] != ["not-started"]
                      and item["reasons"][:1] != ["campaign-not-the-frozen-roster"])
        gaps = []
        for job in jobs:
            for gap in (observations.get(job.id) or {}).get("evidence", {}).get("gaps", []):
                gaps.append({"job": job.id, "gap": gap})
        campaigns[lane] = {
            "schema": CAMPAIGN_SCHEMA, "lane": lane, "mode": plan.mode, "planned": total,
            "started": started, "passed": passed,
            "failed": sum(1 for item in starts if item["state"] == "fail"),
            "unstarted": sum(1 for item in starts if item["reasons"][:1] == ["not-started"]),
            "clean": bool(total) and passed == total and not problems,
            "plan_problems": problems, "first_fault": first,
            "launched_after_first_fault": launched_after, "evidence_gaps": gaps,
            "roster_sha256": PINNED_ROSTER_SHA256, "notes": list(NOTES), "starts": starts}
    return {"campaigns": campaigns, "states": states}


def reduce(plan: Any, observations: Mapping[str, dict]) -> dict:
    result = aggregate(plan, observations)
    return {"jobs": result["states"], "campaigns": result["campaigns"],
            "junit": {lane: render_junit(campaign) for lane, campaign in result["campaigns"].items()}}


def render_junit(campaign: Mapping[str, Any]) -> str:
    """Aggregate JUnit: unstarted starts are `skipped`, which never counts as a pass."""
    starts = campaign["starts"]
    suite = ET.Element("testsuite", name=f"repeats-{campaign['lane']}", tests=str(len(starts)),
                       failures=str(sum(1 for item in starts if item["state"] == "fail")),
                       errors="0",
                       skipped=str(sum(1 for item in starts if item["state"] != "pass"
                                       and item["state"] != "fail")))
    properties = ET.SubElement(suite, "properties")
    ET.SubElement(properties, "property", name="clean", value=str(campaign["clean"]).lower())
    ET.SubElement(properties, "property", name="roster_sha256", value=campaign["roster_sha256"])
    for item in starts:
        case = ET.SubElement(suite, "testcase", classname=item["case"], name=f"start-{item['repetition']:02d}")
        if item["state"] == "fail":
            ET.SubElement(case, "failure", message=",".join(item["reasons"]))
        elif item["state"] != "pass":
            ET.SubElement(case, "skipped", message=",".join(item["reasons"]) or item["state"])
    return ET.tostring(suite, encoding="unicode")


# --------------------------------------------------------------------------
# Dry fixtures: synthetic producer data in the real shapes; never a native proof
# --------------------------------------------------------------------------

FIXTURE_EXE_SHA = hashlib.sha256(b"dry fixture gtest binary").hexdigest()
CRASH_EXIT_CODE = 0xC0000005


def synthetic_files(case: str, repetition: int, outcome: str = "pass", *,
                    exe_sha: str = FIXTURE_EXE_SHA) -> dict[str, bytes]:
    """Files the executor leaves for one start. `outcome` selects a fault shape."""
    suite, _, test = case.rpartition(".")
    report_name = case if outcome != "wrong-name" else "WorldOpenRefusal.SomeOtherTest"
    suite_name, _, case_name = report_name.rpartition(".")
    gtest = {"tests": 1, "failures": 0, "errors": 0, "testsuites": [
        {"name": suite_name, "testsuite": [{"name": case_name, "status": "RUN", "result": "COMPLETED"}]}]}
    crashed = outcome in ("crash", "crash-no-dump", "crash-partial-dump")
    status = f"exit:{CRASH_EXIT_CODE}" if crashed else "exit:0"
    if outcome == "nonzero-exit":
        status = "exit:1"
    errors = ["dump folder settle: OSError: busy"] if outcome in ("collection-error", "crash-partial-dump") else []
    artifacts = ["wer/test.dmp"] if outcome in ("crash", "crash-partial-dump") else []
    iteration = {
        "index": 1, "log_path": "iter-1.log", "gtest_json": "iter-1/gtest.json",
        "crash_dir": "iter-1/crash", "crash_artifacts": artifacts, "collection_errors": errors,
        "failed": status != "exit:0", "failure_reason": status if status != "exit:0" else None,
        "exit_code": CRASH_EXIT_CODE if crashed else (1 if outcome == "nonzero-exit" else 0),
        "signal": None, "timed_out": False, "duration_seconds": 1.5, "status": status}
    if outcome == "collection-error":
        iteration["failed"] = False
    command = ["snapshot/test.exe", f"--gtest_filter={case}", "--gtest_output=json:<iter-N>/gtest.json",
               "--gtest_catch_exceptions=0"]
    if outcome == "extra-flag":
        command.append("--gtest_shuffle")
    receipt = {
        "schema": rq.SCHEMA, "label": rq.LABEL, "command": command,
        "exe": {"path": "build/test.exe", "sha256": exe_sha, "snapshot_path": "snapshot/test.exe"},
        "environment": {"allow_no_dumps": outcome == "allow-no-dumps", "scrubbed_gtest_env": []},
        "count": 1, "timeout_seconds": float(GUARD_SECONDS), "expected_tests": 1,
        "status": "failed" if iteration["failed"] else "passed", "iterations": [iteration],
        "exit_code_histogram": {status: 1}, "failure_count": 1 if iteration["failed"] else 0,
        "collection_error_count": len(errors),
        "first_failure": None if not iteration["failed"] else {"index": 1, "log_path": "iter-1.log",
                                                              "crash_artifacts": artifacts,
                                                              "failure_reason": status}}
    dumps = {"schema": DUMPS_SCHEMA, "collection_errors": errors, "uncollected": [],
             "collected": ([{"path": "work/repeat/iter-1/wer/test.dmp", "size": 4096,
                             "sha256": hashlib.sha256(b"dump").hexdigest()}] if outcome in ("crash", "crash-partial-dump") else [])}
    files = {RECEIPT_NAME: canonical_bytes(receipt), "gtest.json": canonical_bytes(gtest),
             "iteration.log": f"{suite}.{test} started\n".encode(), "dumps.json": canonical_bytes(dumps)}
    if outcome == "crash":
        files["modules.txt"] = b"test.exe\n"
        files["symbols.txt"] = b"matched\n"
        files["stack.txt"] = b"frame 0\n"
    if outcome == "missing-gtest":
        del files["gtest.json"]
    if outcome == "no-receipt":
        return {}
    return files


FIXTURE_LANE = "dry-msvc"


def dry_fixtures() -> dict:
    cases = load_cases()
    extra = "OutsideRoster.AdditionOnlyInThisBuild"
    chosen = [cases["focal"], "WorldOpenRefusal.CatalogSeparatesEmptyUnavailableAndRealMetadataWithoutWriting",
              "PersistenceEntryPoints/WorldOpenRefusal.RefusesBeforeGenerationAndPreservesAllDiskBytes/0"]
    inputs = {
        "lanes": {FIXTURE_LANE: {"platform": "windows",
                                 "roles": {LANE_ROLE: {"requirement": "required", "sha256": FIXTURE_EXE_SHA}}}},
        "families": {FAMILY: {"lane": FIXTURE_LANE, "dry_names": chosen, "dry_repetitions": 2,
                              "discovery": [*cases["names"], extra]}}}
    order = campaign_order(sorted(set(chosen), key=_key), cases["focal"], 2)
    files = {}
    ids = []
    for index, (case, rep) in enumerate(order):
        job_id = _job_id(FIXTURE_LANE, index, rep, case)
        ids.append(job_id)
        files[job_id] = synthetic_files(case, rep)
    middle = 3
    case, rep = order[middle]
    broken = [{"name": name, "job": ids[middle], "files": synthetic_files(case, rep, outcome)}
              for name in ("crash", "crash-no-dump", "wrong-name", "nonzero-exit", "collection-error",
                           "extra-flag", "allow-no-dumps", "missing-gtest", "no-receipt")
              for outcome in (name,)]
    return {"inputs": inputs, "files": files, "broken": broken}
