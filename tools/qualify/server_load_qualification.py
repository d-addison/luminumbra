#!/usr/bin/env python3
"""Run the frozen server-load roster. Repeat the same command to resume a clean prefix."""
import argparse
from pathlib import Path
import subprocess
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import native_plan as plan
import native_process as proc
import native_repeats as repeats
import repeat_qualification as rq


SUMMARY = "server-load-receipt.json"


def launch(exe, case, path, wer):
    args = ["--exe", str(exe), "--cwd", str(path.parent), "--receipt", str(path),
            "--gtest-filter", case, "--count", "1", "--expected-tests", "1",
            "--timeout-seconds", str(repeats.GUARD_SECONDS)]
    if wer is not None:
        args.extend(["--wer-dump-folder", str(wer)])
    return rq.run_qualification(rq.parse_args(args), [])


def check_start(path, case, digest):
    """Verify the child evidence on both the original run and resume."""
    receipt = plan.loads_strict(path.read_bytes())
    if receipt.get("status") in ("PREFLIGHT_FAILED", "aborted", "running"):
        raise ValueError(receipt.get("failure_reason") or receipt.get("abort_reason")
                         or "incomplete start")
    iteration, = receipt["iterations"]
    if iteration.get("timed_out"):
        raise ValueError(f"hang at {repeats.GUARD_SECONDS}s guard")
    if iteration.get("crash_artifacts"):
        raise ValueError(f"{iteration['status']} with crash dump {iteration['crash_artifacts']}")
    if not repeats._clean_iteration(receipt, iteration):
        status = iteration.get("status")
        if iteration.get("signal"):
            status = f"crash signal {iteration['signal']}"
        elif isinstance(iteration.get("exit_code"), int) and iteration["exit_code"] > 255:
            status = f"abnormal exit 0x{iteration['exit_code']:08X}"
        raise ValueError(f"unclean process {status} {iteration.get('failure_reason') or ''}")
    if iteration.get("collection_errors") != [] or receipt.get("collection_error_count") != 0:
        raise ValueError(f"dump collection failed {iteration.get('collection_errors')}")
    snapshot = Path(receipt["exe"]["snapshot_path"])
    command = rq.build_command(snapshot, case, [], Path("<iter-N>") / "gtest.json")
    if (receipt["schema"] != rq.SCHEMA or receipt["count"] != 1
            or receipt["expected_tests"] != 1 or receipt["timeout_seconds"] != repeats.GUARD_SECONDS
            or receipt["environment"]["allow_no_dumps"] is not False
            or receipt["exe"]["sha256"] != digest or receipt["command"] != command):
        raise ValueError("start identity or workload changed")
    log, report = Path(iteration["log_path"]), Path(iteration["gtest_json"])
    if not all(p.resolve(strict=True).is_relative_to(path.parent) for p in (log, report)):
        raise ValueError("start evidence outside its directory")
    observed, problems = repeats._gtest_identity(report.read_bytes())
    if observed != case or problems:
        raise ValueError(f"expected {case}, observed {observed} {problems}")
    return plan.canonical_digest([receipt, rq.sha256_file(log), rq.sha256_file(report)])


def run_campaign(exe, output, candidate, wer=None, batch_size=None):
    cases = repeats.load_cases()
    order = repeats.campaign_order(cases["names"], cases["focal"], repeats.REPETITIONS)
    digest = rq.sha256_file(exe)
    identity = {"candidate": candidate, "exe": str(exe), "exe_sha256": digest,
                "roster_sha256": cases["roster_sha256"], "order_sha256": plan.canonical_digest(order),
                "guard_seconds": repeats.GUARD_SECONDS, "repetitions": repeats.REPETITIONS,
                "wer_dump_folder": str(wer) if wer else None, "planned": len(order)}
    target = output / SUMMARY
    summary = {"schema": "luminumbra.server_load_qualification.v1", "identity": identity,
               "historical": cases["document"]["historical"], "cause": "unresolved",
               "passed": 0, "clean": False, "first_failure": None, "evidence_sha256": None}
    checkpoint = None
    if target.exists():
        previous = plan.loads_strict(target.read_bytes())
        if previous["schema"] != summary["schema"] or previous["identity"] != identity:
            raise ValueError("cannot resume with changed executable, revision or workload")
        if previous["first_failure"] is not None:
            raise ValueError(f"campaign stopped at {previous['first_failure']}")
        completed = plan.expect_int(previous["passed"], "passed", minimum=0)
        checkpoint = previous["evidence_sha256"]
        if completed > len(order) or previous["clean"] != (completed == len(order)):
            raise ValueError("invalid completed start count")
    else:
        completed = 0
        if any(p.name != "campaign.lock" for p in output.iterdir()):
            raise ValueError("expected an empty output directory or a campaign receipt")
        rq.write_receipt(target, summary)
    existing = {p.name for p in output.iterdir() if p.name.isdecimal()}
    if existing - {f"{i:04d}" for i in range(1, completed + 2)}:
        raise ValueError("unexpected starts beyond the campaign checkpoint")

    # Recompute the prefix from individual producer receipts. A missing start,
    # replaced log or different case cannot be skipped by editing the counter.
    launched = 0
    for index, (case, repetition) in enumerate(order):
        path = output / f"{index + 1:04d}" / "receipt.json"
        try:
            code = 0
            if index >= completed and not path.parent.exists():
                if batch_size is not None and launched >= batch_size:
                    return 3
                path.parent.mkdir()
                code = launch(exe, case, path, wer)
                launched += 1
            # A process interruption can leave one finished receipt ahead of
            # the checkpoint. An unobserved or aborted launch stays a failure.
            evidence = check_start(path, case, digest)
            if code:
                raise ValueError(f"repeat harness returned {code}")
            chain = plan.canonical_digest([summary["evidence_sha256"], index, evidence])
            if index + 1 == completed and chain != checkpoint:
                raise ValueError("completed evidence changed")
        except (OSError, ValueError, KeyError, TypeError, AttributeError, RuntimeError) as error:
            fault = {"case": case, "repetition": repetition, "receipt": str(path),
                     "reason": str(error)}
            summary.update(first_failure=fault, clean=False)
            rq.write_receipt(target, summary)
            print(f"Server-load qualification stopped at {fault}", file=sys.stderr)
            return 1
        summary.update(passed=index + 1, evidence_sha256=chain, clean=index + 1 == len(order))
        if index >= completed:
            rq.write_receipt(target, summary)
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True, help="private campaign directory")
    parser.add_argument("--wer-dump-folder", type=Path, help="configured Windows LocalDumps folder")
    parser.add_argument("--batch-size", type=rq.positive_int,
                        help="pause after this many new starts (exit 3 while incomplete)")
    args = parser.parse_args(argv)
    output = args.out.resolve()
    lock = proc.FileLock(output / "campaign.lock")
    try:
        exe = args.exe.resolve(strict=True)
        if exe.name not in ("world_open_refusal_test", "world_open_refusal_test.exe"):
            raise ValueError("expected the world_open_refusal_test executable")
        candidate = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=HERE,
                                            text=True).strip()
        wer = args.wer_dump_folder.resolve() if args.wer_dump_folder else None
        output.mkdir(mode=0o700, parents=True, exist_ok=True)
        lock.acquire(0)
        code = run_campaign(exe, output, candidate, wer, args.batch_size)
        print(f"{'Paused' if code == 3 else 'Summary'} in {output / SUMMARY}")
        return code
    except (OSError, ValueError, KeyError, TypeError, subprocess.CalledProcessError) as error:
        print(f"Server-load qualification refused: {error}", file=sys.stderr)
        return 2
    finally:
        lock.release()


if __name__ == "__main__":
    raise SystemExit(main())
