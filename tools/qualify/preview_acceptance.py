#!/usr/bin/env python3
"""Index private multiplayer evidence for one release without copying the package or logs.

What a tool can bind, and what it cannot:
- `--seal` writes every digest (package, evidence files, process logs) from the real files, so
  that nobody types one. Run it when the capture ends.
- `--collect` hashes the files again and refuses a record that differs from them. With
  `--engine-repo` and `--game-repo` it also requires both revisions to be commits of those
  repositories, and every evidence file and the package to be no older than the newer commit,
  because a file from before a commit cannot show a build of it.
- Nothing here can tell that a file shows the flow it is linked to, that the observation is
  true, or that the capture came from the named package. Those are statements of the person who
  ran the preview; the acceptance record lists them in `stated_by_a_person`.
"""

from __future__ import annotations

import argparse
import json
import ipaddress
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from multiplayer_evidence import digest, match_worlds, read_json, require, trace, write_json

ROLES = ("host", "join", "rejoin")
FLOWS = (*ROLES, "lan", "public", "direct", "favorites", "recent",
         "generated_animated_physical_avatar", "ai_ordinary_admission", "ai_ordinary_input")
IDENTITY = ("release", "engine_revision", "game_revision", "package_sha256")


def template() -> dict:
    identity = dict.fromkeys(IDENTITY, "")
    evidence = {flow: {"outcome": "", "artifact": "", "artifact_sha256": "", "observation": ""}
                for flow in FLOWS}
    evidence["recent"].update(servers=[], selected="", reopened=None, connected=None)
    manifest = {"schema": "preview/1", **identity, "package": "", "platform": "", "transport": "",
                "launch": dict.fromkeys(ROLES, ""), "slices": {}, "evidence": evidence,
                "unsupported_configurations": None, "failed_scenarios": None}
    files = {"preview.json": manifest}
    for role in ROLES:
        receipt = {"schema": "preview-process/1", **identity, "role": role, "endpoint": "",
                   "log_sha256": "", "hashes": []}
        if role != "host":
            receipt.update(player=None, epoch=None)
        files[f"{role}.json"] = receipt
    return files


def fields(record, expected, label):
    require(isinstance(record, dict) and set(record) == set(expected),
            f"{label}: missing or unknown fields")


def text(value) -> bool:
    return isinstance(value, str) and bool(value.strip()) and value.strip() == value


def endpoint(value):
    require(text(value), "missing server endpoint")
    address, _, port = value.rpartition(":")
    ipaddress.IPv4Address(address)
    require(port.isascii() and port.isdecimal() and 0 < int(port) <= 65535
            and port == str(int(port)), "invalid server port")


def recent_servers(entry, target):
    servers = entry["servers"]
    require(isinstance(servers, list), "missing recent servers")
    for address in servers:
        endpoint(address)
    require(len(set(servers)) == len(servers), "duplicate recent server")
    require(type(entry["connected"]) is bool and type(entry["reopened"]) is bool,
            "missing recent browser outcome")
    if entry["selected"]:
        require(entry["selected"] in servers, "selected endpoint missing from recent servers")
    else:
        require(entry["selected"] == "" and not entry["connected"], "missing selection")
    if entry["outcome"] == "pass":
        require(entry["selected"] == target and entry["connected"] and entry["reopened"],
                "no recorded connection from the reopened recent list")


STATED_BY_A_PERSON = (
    "each evidence file shows the flow it is linked to",
    "each observation is true",
    "the capture ran from the named package, on the named platform and transport",
    "the launch steps are the ones that were used",
)


def commit_time(repository: Path, revision: str) -> int:
    """Seconds since the epoch at which the commit was made. Refuses a revision not in the repo."""
    try:
        done = subprocess.run(
            ["git", "-C", str(repository), "show", "-s", "--format=%ct", f"{revision}^{{commit}}"],
            capture_output=True, text=True, timeout=60, check=False)
    except (OSError, subprocess.TimeoutExpired) as error:
        raise ValueError(f"{repository}: cannot ask git: {error}") from error
    require(done.returncode == 0 and done.stdout.strip().isdecimal(),
            f"{revision}: not a commit of {repository}")
    return int(done.stdout.strip())


def seal(directory: Path) -> None:
    """Write the digests of the real files into the manifest and the process receipts."""
    root = directory.resolve(strict=True)

    def real(name):
        require(text(name) and not Path(name).is_absolute() and ".." not in Path(name).parts,
                "expected a relative evidence path")
        path = (root / name).resolve(strict=True)
        require(path.is_relative_to(root) and path.is_file() and path.stat().st_size > 0,
                f"{name}: empty or outside evidence directory")
        return digest(path)

    manifest = root / "preview.json"
    document = read_json(manifest)
    document["package_sha256"] = real(document.get("package"))
    entries = document.get("evidence")
    require(isinstance(entries, dict), "no evidence to seal")
    receipts = {}
    for role in ROLES:
        receipts[role] = (root / f"{role}.json", read_json(root / f"{role}.json"))
    for flow, entry in entries.items():
        require(isinstance(entry, dict), f"{flow}: expected an object")
        entry["artifact_sha256"] = real(entry.get("artifact"))
        if flow in receipts:
            receipts[flow][1]["log_sha256"] = entry["artifact_sha256"]
    # The receipts name the same package as the manifest.
    for role, (path, receipt) in receipts.items():
        receipt["package_sha256"] = document["package_sha256"]
        path.write_text(json.dumps(receipt, allow_nan=False, indent=2, sort_keys=True) + "\n",
                        encoding="utf-8")
    manifest.write_text(json.dumps(document, allow_nan=False, indent=2, sort_keys=True) + "\n",
                        encoding="utf-8")


def collect(directory: Path, repositories: dict[str, Path] | None = None) -> dict:
    root = directory.resolve(strict=True)
    layout = template()
    files = {}

    def retain(name):
        require(text(name) and not Path(name).is_absolute() and ".." not in Path(name).parts,
                "expected a relative evidence path")
        path = (root / name).resolve(strict=True)
        require(path.is_relative_to(root) and path.is_file() and path.stat().st_size > 0,
                f"{name}: empty or outside evidence directory")
        files[name] = digest(path)
        return path

    document = read_json(retain("preview.json"))
    fields(document, layout["preview.json"], "preview")
    require(document["schema"] == "preview/1", "unknown preview schema")
    for key in ("release", "platform", "transport"):
        require(text(document[key]), f"missing {key}")
    for key in ("engine_revision", "game_revision"):
        value = document[key]
        require(text(value) and re.fullmatch("[a-f0-9]{40}", value) and int(value, 16),
                f"{key}: expected the full commit")
    package = document["package"]
    retain(package)
    require(files[package] == document["package_sha256"], "different preview package")
    fields(document["launch"], ROLES, "launch")
    require(all(text(step) for step in document["launch"].values()), "missing launch instructions")
    slices = document["slices"]
    require(isinstance(slices, dict) and slices, "no completed slices")
    covered = set()
    for name, flows in slices.items():
        require(text(name) and isinstance(flows, list) and flows and set(flows) <= set(FLOWS)
                and len(set(flows)) == len(flows), "invalid completed slice or evidence links")
        covered.update(flows)
    require(covered == set(FLOWS), "missing slice links")
    gaps = document["unsupported_configurations"]
    failed = document["failed_scenarios"]
    require(isinstance(gaps, list) and all(map(text, gaps)), "list unsupported configurations")
    require(isinstance(failed, dict) and all(text(k) and text(v) for k, v in failed.items()),
            "record failed scenarios and reasons")

    peers = {}
    for role in ROLES:
        filename = f"{role}.json"
        peer = read_json(retain(filename))
        fields(peer, layout[filename], role)
        require(peer["schema"] == "preview-process/1" and peer["role"] == role
                and all(peer[key] == document[key] for key in IDENTITY),
                f"{role}: wrong role or build")
        endpoint(peer["endpoint"])
        peers[role] = peer
    host, join, rejoin = (peers[role] for role in ROLES)
    require(all(p["endpoint"] == host["endpoint"] for p in peers.values()),
            "different session endpoints")
    reserved = set(files.values())
    captured, names = set(), set()
    entries = document["evidence"]
    fields(entries, FLOWS, "evidence")
    for flow, entry in entries.items():
        fields(entry, layout["preview.json"]["evidence"][flow], flow)
        status = entry["outcome"]
        require(status in ("pass", "fail") and (status == "fail") == (flow in failed),
                f"{flow}: missing or contradictory result")
        require(text(entry["observation"]), f"{flow}: missing observation")
        name = entry["artifact"]
        path = retain(name)
        # The digest is written into the manifest when the capture ends. A file that was
        # swapped, regenerated or copied from another flow no longer matches it.
        require(re.fullmatch("[a-f0-9]{64}", str(entry["artifact_sha256"]))
                and files[name] == entry["artifact_sha256"],
                f"{flow}: evidence file differs from its recorded capture")
        require(files[name] not in reserved, f"{flow}: expected independent evidence")
        with path.open("rb") as stream:
            require(any(block.strip() for block in iter(lambda: stream.read(65536), b"")),
                    f"{flow}: blank evidence")
        require(files[name] not in captured and name not in names,
                f"{flow}: evidence shared with another flow")
        captured.add(files[name])
        names.add(name)
        if flow in ROLES:
            require(files[name] == peers[flow]["log_sha256"], f"{flow}: wrong process log")
    recent_servers(entries["recent"], host["endpoint"])

    for role, peer in peers.items():
        passed = role not in failed
        if passed or peer["hashes"] != []:
            trace(peer["hashes"])
        if role == "host":
            continue
        for key in ("player", "epoch"):
            if passed or peer[key] is not None:
                require(type(peer[key]) is int and 0 < peer[key] < 2**64, f"{role}: bad {key}")
        if passed:
            require("host" not in failed, "guest success without a host")
            match_worlds(host, peer, 1)
    if "rejoin" not in failed:
        require("join" not in failed and join["player"] == rejoin["player"]
                and rejoin["epoch"] > join["epoch"]
                and rejoin["hashes"][0][0] > join["hashes"][-1][0],
                "rejoin did not continue the same player at a later tick and epoch")

    checked = bool(repositories)
    if checked:
        require(set(repositories) == {"engine", "game"}, "name both repositories")
        newest = max(commit_time(repositories["engine"], document["engine_revision"]),
                     commit_time(repositories["game"], document["game_revision"]))
        for name in (package, *(entry["artifact"] for entry in entries.values())):
            require(int((root / name).stat().st_mtime) >= newest,
                    f"{name}: older than the commit it is said to show")

    return {"schema": "multiplayer-acceptance/1", "preview": document, "processes": peers,
            "sha256": files, "accepted": not failed,
            "binding": {"digests_from_files": True, "revisions_are_commits": checked,
                        "files_not_older_than_commits": checked},
            "stated_by_a_person": list(STATED_BY_A_PERSON)}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--template", type=Path, help="create an empty private evidence directory")
    mode.add_argument("--seal", type=Path,
                      help="write the digests of the real files into a finished capture directory")
    mode.add_argument("--collect", type=Path, help="directory with completed preview and receipts")
    parser.add_argument("--out", type=Path, help="new acceptance JSON file")
    parser.add_argument("--engine-repo", type=Path, help="engine repository, to check its revision")
    parser.add_argument("--game-repo", type=Path, help="game repository, to check its revision")
    args = parser.parse_args()
    if bool(args.engine_repo) != bool(args.game_repo):
        parser.error("give both repositories or neither")
    if args.engine_repo and not args.collect:
        parser.error("the repositories are only used with --collect")
    if bool(args.out) != bool(args.collect):
        parser.error("--out is required only with --collect")
    try:
        if args.template:
            args.template.mkdir(parents=True, exist_ok=False)
            for name, record in template().items():
                write_json(args.template / name, record)
            print(f"Created preview manifest and three empty process receipts in {args.template}")
            return 0
        if args.seal:
            seal(args.seal)
            print(f"Wrote the digests of the real files into {args.seal}")
            return 0
        repositories = ({"engine": args.engine_repo, "game": args.game_repo}
                        if args.engine_repo else None)
        record = collect(args.collect, repositories)
        write_json(args.out, record)
        print(f"{args.out}: {'accepted' if record['accepted'] else 'failed scenarios recorded'}")
        return 0 if record["accepted"] else 1
    except (OSError, ValueError, TypeError, KeyError, RuntimeError) as error:
        print(f"preview evidence refused: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
