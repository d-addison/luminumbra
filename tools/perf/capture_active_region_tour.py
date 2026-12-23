#!/usr/bin/env python3
"""Produce a retained CPU-only persistent-region tour worker bundle."""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_active_regions as check
import check_active_region_tour as tour
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "persistence"))
import save_receipt


def identity(root, binary, runner):
    revision = runner(["git", "rev-parse", "HEAD"], cwd=root, check=True,
                      capture_output=True, text=True, timeout=30).stdout.strip()
    check.require(check.hex_string(revision, 40), "invalid source revision")
    status = runner(["git", "status", "--porcelain", "--untracked-files=all"], cwd=root,
                    check=True, capture_output=True, text=True, timeout=30).stdout
    return {"revision": revision, "source_dirty": bool(status.strip()),
            "binary_sha256": check.digest_file(binary, limit=tour.MAX_FILE)["sha256"]}


def write_new(root, name, value):
    raw = (check.canonical(value) + '\n').encode("utf-8")
    check.require(len(raw) <= tour.MAX_FILE, "oversized JSON artifact")
    with check.relative(root, name).open("xb") as output:
        check.require(output.write(raw) == len(raw), "short artifact write")
        output.flush()


def receipts(root):
    result, total = {}, 0
    for name in sorted(tour.inventory(root)):
        check.require(len(result) < tour.MAX_FILES, "inventory file bound exceeded")
        row = check.digest_file(check.relative(root, name), limit=min(tour.MAX_FILE, tour.MAX_TOTAL - total))
        total += row["size"]
        result[name] = row
    return result


def capture(args, runner=None):
    runner = subprocess.run if runner is None else runner
    root = args.root.resolve(strict=True)
    try:
        os.lstat(args.evidence_dir)
    except FileNotFoundError:
        pass
    else:
        raise FileExistsError("evidence directory must not exist")
    evidence = args.evidence_dir.resolve()
    check.require(not evidence.is_relative_to(root) and not root.is_relative_to(evidence),
                  "evidence directory must be outside root")
    workers = args.workers
    check.require(type(workers) is list and all(type(w) is int for w in workers)
                  and workers == [1, 2, 4], "worker set must be [1,2,4]")
    binary = args.binary.resolve(strict=True)
    dump_binary = args.dump_binary.resolve(strict=True) if args.dump_binary is not None else None
    initial = identity(root, binary, runner)
    dump_identity = check.digest_file(dump_binary) if dump_binary is not None else None
    evidence.mkdir(parents=True, exist_ok=False)
    environment = {key: value for key, value in os.environ.items()
                   if not key.upper().startswith("LUMINUMBRA_")}
    runs = []
    for worker in workers:
        prefix = f"w{worker}/"
        directory = evidence / f"w{worker}"
        directory.mkdir()
        packet_path, save_path = directory / "packet.json", directory / "save"
        command = [str(binary), "--workers", str(worker), "--out", str(packet_path),
                   "--save-dir", str(save_path)]
        commands = [command]
        # Keep the exclusively created log handle through both processes: no
        # append-by-path after the binary has run, and no buffered process logs.
        with (directory / "stdout.log").open("xb") as diagnostics:
            process = runner(command, cwd=root, env=environment, stdout=diagnostics,
                             stderr=subprocess.STDOUT, timeout=600, check=False)
            check.require(type(process.returncode) is int and process.returncode == 0, "tour process failed")
            # Bound tree traversal and bytes before the standard receipt snapshot.
            admitted = receipts(save_path)
            receipt = save_receipt.snapshot(save_path)
            check.require(admitted == {row["path"]: {"size": row["size"], "sha256": row["sha256"]}
                                       for row in receipt["files"]}, "save changed during snapshot")
            write_new(evidence, prefix + "save-receipt.json", receipt)
            packet = check.parse(check.read(evidence, prefix + "packet.json"))
            tour.validate_packet(packet, receipt)
            if dump_binary is not None:
                command = [str(dump_binary), str(save_path / tour.LEDGER)]
                commands.append(command)
                with (directory / "ledger-dump-independent.json").open("xb") as output:
                    process = runner(command, cwd=root, env=environment, stdout=output,
                                     stderr=diagnostics, timeout=60, check=False)
                check.require(type(process.returncode) is int and process.returncode == 0, "independent dump process failed")
                independent = check.parse(check.read(evidence, prefix + "ledger-dump-independent.json"))
                check.require(independent == packet["ledger_dump"], "independent dump mismatch")
            runs.append({"workers": worker, "packet": prefix + "packet.json",
                         "save_receipt": prefix + "save-receipt.json", "save_root": prefix + "save",
                         "ledger_sha256": admitted[tour.LEDGER]["sha256"], "commands": commands, "returncode": 0})
    check.require(initial == identity(root, binary, runner), "capture identity changed")
    check.require(dump_binary is None or check.digest_file(dump_binary) == dump_identity, "dump binary changed")
    manifest = {"schema": "luminumbra.active_region_tour_bundle.v1", "identity": initial,
                "workers": workers, "runs": runs, "files": receipts(evidence)}
    write_new(evidence, "tour-bundle.pending", manifest)
    verdict = tour.validate_bundle(evidence, manifest)
    (evidence / "tour-bundle.pending").rename(evidence / "tour-bundle.json")
    return verdict


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--evidence-dir", type=Path, required=True)
    parser.add_argument("--workers", type=int, nargs='+', default=[1, 2, 4])
    parser.add_argument("--dump-binary", type=Path)
    args = parser.parse_args(argv)
    try:
        print(check.canonical(capture(args)))
        return 0
    except (OSError, ValueError, KeyError, TypeError, subprocess.SubprocessError, save_receipt.ReceiptError) as error:
        print(f"Active-region tour refused: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
