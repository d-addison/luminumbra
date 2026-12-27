#!/usr/bin/env python3
"""Index private multiplayer evidence for one release without copying the package or logs."""

from __future__ import annotations

import argparse
import ipaddress
import re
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


def collect(directory: Path) -> dict:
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

    return {"schema": "multiplayer-acceptance/1", "preview": document, "processes": peers,
            "sha256": files, "accepted": not failed}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--template", type=Path, help="create an empty private evidence directory")
    mode.add_argument("--collect", type=Path, help="directory with completed preview and receipts")
    parser.add_argument("--out", type=Path, help="new acceptance JSON file")
    args = parser.parse_args()
    if bool(args.out) != bool(args.collect):
        parser.error("--out is required only with --collect")
    try:
        if args.template:
            args.template.mkdir(parents=True, exist_ok=False)
            for name, record in template().items():
                write_json(args.template / name, record)
            print(f"Created preview manifest and three empty process receipts in {args.template}")
            return 0
        record = collect(args.collect)
        write_json(args.out, record)
        print(f"{args.out}: {'accepted' if record['accepted'] else 'failed scenarios recorded'}")
        return 0 if record["accepted"] else 1
    except (OSError, ValueError, TypeError, KeyError, RuntimeError) as error:
        print(f"preview evidence refused: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
