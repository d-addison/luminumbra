#!/usr/bin/env python3
"""Linux GDB diagnostic for the historical loaded server boot.

Runs shards 1 through 10 in order, stopping on the first nonzero exit. Each
shard starts 20 fresh processes. Keep the output private. This is separate
from the required MSVC roster, strict CI and promotion smokes.
"""
from __future__ import annotations

import argparse
from contextlib import ExitStack
import os
from pathlib import Path
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import native_repeats as repeats  # noqa: E402
import repeat_qualification as rq  # noqa: E402

SHARDS = 10
STARTS = 20
BINARY = "world_open_refusal_test"


def debugger_script(image: str) -> str:
    # Read the full Debug symbols only if the inferior stops. Keep ASLR enabled.
    return f"""set pagination off
set confirm off
set startup-with-shell off
set disable-randomization off
set auto-solib-add off
set print thread-events off
exec-file {image}
run
if $_isvoid($_exitcode)
  print $_siginfo
  info registers
  info proc mappings
  info sharedlibrary
  symbol-file {image}
  sharedlibrary
  thread apply all bt 64
  quit 1
end
"""


def new_receipt(candidate: str, digest: str, shard: int | None) -> dict:
    cases = repeats.load_cases()
    case = cases["focal"]
    offset = (shard - 1) * STARTS if shard else 0
    count = STARTS if shard else SHARDS * STARTS
    starts = [{"case": case, "repetition": offset + i, "state": "blocked",
               "reasons": ["unstarted"]} for i in range(1, count + 1)]
    return {"schema": "luminumbra.server_load_diagnostic.v1", "lane": f"linux-gdb-{shard or 'all'}",
            "candidate": candidate, "historical": cases["document"]["historical"],
            "roster_sha256": cases["roster_sha256"], "exe_sha256": digest,
            "guard_seconds": repeats.GUARD_SECONDS, "shard": shard, "shards": SHARDS,
            "starts": starts, "clean": False, "first_failure": None, "cause": "unresolved"}


def collect_start(start, directory: Path, image: Path, digest: str) -> None:
    result = start["process"]
    reasons = []
    if result["status"] != "exit:0" or result["cleanup_errors"]:
        reasons.append(result["status"])
    files = {}
    actual = None
    log, report = directory / "debugger.log", directory / "gtest.json"
    try:
        files[log.name] = rq.sha256_file(log)
        actual, problems = repeats._gtest_identity(report.read_bytes() if report.is_file() else None)
        reasons.extend(problems)
        if actual != start["case"]:
            reasons.append("wrong or missing gtest case")
        if report.is_file():
            files[report.name] = rq.sha256_file(report)
        if any((directory / "crash").iterdir()):
            reasons.append("unexpected crash evidence")
    except OSError as error:
        reasons.append(f"collection failed: {error}")
    identity_error = rq.executable_identity_problem(image, digest, "after child")
    if identity_error:
        reasons.append(identity_error)
    start.update(state="fail" if reasons else "pass", reasons=reasons, observed=actual, files=files)


def run_shard(exe: Path, output: Path, shard: int, candidate: str, digest: str) -> dict:
    if exe.name != BINARY or not 1 <= shard <= SHARDS:
        raise ValueError("expected world_open_refusal_test and a diagnostic shard in 1..10")
    output.mkdir(parents=True, mode=0o700)
    receipt = new_receipt(candidate, digest, shard)
    starts = receipt["starts"]
    case = starts[0]["case"]
    target = output / "receipt.json"
    rq.write_receipt(target, receipt)
    with ExitStack() as cleanup:
        image = rq.stage_executable(exe, output, digest, cleanup)
        relative = image.relative_to(output).as_posix()
        (output / "capture.gdb").write_text(debugger_script(relative), encoding="utf-8")
        for start in starts:
            directory = output / f"start-{start['repetition']:03d}"
            crash = directory / "crash"
            crash.mkdir(parents=True)
            report = directory / "gtest.json"
            log = directory / "debugger.log"
            argv = rq.build_command(Path(relative), case, [], report.relative_to(output))
            command = ["gdb", "-nx", "-q", "--batch", "--return-child-result",
                       "-iex", "set auto-load off", "-iex", "set debuginfod enabled off",
                       "-ex", "set args " + " ".join(argv[1:]), "-x", "capture.gdb"]
            env = rq.build_child_environment(dict(os.environ), crash)
            env["TMPDIR"] = str(directory)
            start["command"] = command
            start["process"] = rq.run_iteration(command, output, env, log, repeats.GUARD_SECONDS)
            collect_start(start, directory, image, digest)
            if start["state"] == "fail":
                receipt["first_failure"] = start["repetition"]
                if image.is_file():
                    image.rename(output / BINARY)
            rq.write_receipt(target, receipt)
            if receipt["first_failure"] is not None:
                break
    receipt["clean"] = all(item["state"] == "pass" for item in starts)
    (output / "repeat.junit.xml").write_text(repeats.render_junit(receipt), encoding="utf-8")
    rq.write_receipt(target, receipt)
    print(f"shard {shard}/{SHARDS}, {sum(item['state'] == 'pass' for item in starts)}/{STARTS} passed")
    return receipt


def run_campaign(exe: Path, output: Path, candidate: str) -> int:
    """Pin one image for all shards and leave all unstarted repetitions blocked."""
    digest = rq.sha256_file(exe)
    output.mkdir(parents=True, mode=0o700)
    campaign = new_receipt(candidate, digest, None)
    target = output / "campaign.json"
    rq.write_receipt(target, campaign)
    for shard in range(1, SHARDS + 1):
        directory = output / f"shard-{shard}"
        offset = (shard - 1) * STARTS
        try:
            receipt = run_shard(exe, directory, shard, candidate, digest)
        except OSError as error:
            campaign["collection_error"] = str(error)
            campaign["first_failure"] = offset + 1
            break
        campaign["starts"][offset:offset + STARTS] = receipt["starts"]
        if not receipt["clean"]:
            campaign["first_failure"] = receipt["first_failure"]
            break
        rq.write_receipt(target, campaign)
    campaign["clean"] = all(item["state"] == "pass" for item in campaign["starts"])
    (output / "repeat.junit.xml").write_text(repeats.render_junit(campaign), encoding="utf-8")
    rq.write_receipt(target, campaign)
    return int(not campaign["clean"])


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True, help="new private directory")
    parser.add_argument("--shard", type=int, choices=range(1, SHARDS + 1), help="run one shard only")
    args = parser.parse_args()
    if sys.platform != "linux" or not shutil.which("gdb"):
        parser.error("requires Linux with GDB")
    candidate = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=HERE, text=True).strip()
    exe, output = args.exe.resolve(strict=True), args.out.absolute()
    if args.shard is not None:
        receipt = run_shard(exe, output, args.shard, candidate, rq.sha256_file(exe))
        return int(not receipt["clean"])
    return run_campaign(exe, output, candidate)


if __name__ == "__main__":
    raise SystemExit(main())
