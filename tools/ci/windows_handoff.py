#!/usr/bin/env python3
"""Split one Windows build across hosted jobs and hand its outputs to test jobs.

``targets`` writes the deterministic target set of one compile shard and records
the configured build tree. ``pack`` stages every file the build then created or
changed, except compiler and linker intermediates. ``unpack`` verifies all parts
and overlays them on a freshly configured tree at the same path. ``identity``
waits for the compile shards of the running workflow and prints their revision.

Tests need programs, CTest discovery files and staged data. They never need
objects, import libraries or symbols: the tests that read a PDB stay on the
self-hosted lane (see windows_split.py).
"""

from __future__ import annotations

import argparse
from collections import defaultdict, deque
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import sys
import time

COMPILE_SHARDS = 4
# One LTCG link costs about as much as this many compiles.
LINK_WEIGHT = 8
CLIENT_MARKERS = ("libluminumbra_client.", "luminumbra_client.lib", "librmlui.", "rmlui.lib")
INTERMEDIATE_SUFFIXES = frozenset((".obj", ".o", ".lib", ".a", ".exp", ".ilk", ".pdb", ".pch", ".res", ".rsp", ".tmp"))
INTERMEDIATE_NAMES = frozenset((".ninja_deps", ".ninja_log", ".ninja_lock"))
SHARD_JOB = "Windows / Hosted MSVC compile shard "
SHA = re.compile(r"[0-9a-f]{40}")


def require(condition, message):
    if not condition:
        raise ValueError(message)


def parse_graph(text):
    labels, deps = {}, defaultdict(set)
    for line in text.splitlines():
        node = re.match(r'^\s*"([^"]+)"\s*\[label="([^"]+)"', line)
        if node:
            labels[node[1]] = node[2]
            continue
        edge = re.match(r'^\s*"([^"]+)"\s*->\s*"([^"]+)"', line)
        if edge:
            deps[edge[2]].add(edge[1])
    return labels, deps


def leaf_partition(text, count=COMPILE_SHARDS):
    """Return ``count`` target lists that together build everything in ``all``."""
    labels, deps = parse_graph(text)
    roots = [node for node, label in labels.items() if label == "all"]
    require(len(roots) == 1, f"expected one 'all' node, found {len(roots)}")
    leaves, queue, seen = [], deque(roots), set(roots)
    while queue:
        for dep in sorted(deps[queue.popleft()]):
            if dep in seen:
                continue
            seen.add(dep)
            label = labels.get(dep, "")
            if label == "phony" or label.replace("\\", "/").endswith("/all"):
                queue.append(dep)
            elif label:
                leaves.append(dep)
    require(len({labels[leaf] for leaf in leaves}) == len(leaves), "duplicate leaf target names")
    require(len(leaves) >= count, f"unexpected leaf target count: {len(leaves)}")

    def inputs(leaf):
        visited, stack, objects, client = set(), [leaf], set(), False
        while stack:
            node = stack.pop()
            if node in visited:
                continue
            visited.add(node)
            label = labels.get(node, "").replace("\\", "/")
            if label.endswith((".o", ".obj")):
                objects.add(node)
            client = client or any(marker in label for marker in CLIENT_MARKERS)
            stack.extend(deps[node])
        return frozenset(objects), client

    needs = {leaf: inputs(leaf) for leaf in leaves}
    buckets, unions = [[] for _ in range(count)], [set() for _ in range(count)]
    # Client and RmlUi targets share one shard so their objects compile once.
    for leaf in sorted(leaves, key=lambda node: (not needs[node][1], -len(needs[node][0]), labels[node])):
        objects, client = needs[leaf]
        owner = 0 if client else min(range(count), key=lambda index: (
            len(unions[index] | objects) + LINK_WEIGHT * (len(buckets[index]) + 1), index))
        buckets[owner].append(labels[leaf])
        unions[owner] |= objects
    require(all(buckets), "empty compile shard")
    return [sorted(bucket) for bucket in buckets], [len(union) for union in unions]


def file_digest(path):
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        while block := handle.read(1024 * 1024):
            digest.update(block)
    return digest.hexdigest()


def tree_state(build):
    state = {}
    for root, directories, files in os.walk(build):
        directories.sort()
        for name in files:
            path = Path(root, name)
            info = path.lstat()
            state[path.relative_to(build).as_posix()] = [info.st_size, info.st_mtime_ns]
    return state


def is_intermediate(relative):
    path = PurePosixPath(relative)
    return path.suffix.lower() in INTERMEDIATE_SUFFIXES or path.name in INTERMEDIATE_NAMES


def pack(build, before, output, shard, revision, partition):
    """Stage the files created since ``before`` with a manifest binding them."""
    require(SHA.fullmatch(revision) is not None, "invalid revision")
    require(1 <= shard <= len(partition), "invalid compile shard")
    require(not output.exists(), "handoff output already exists")
    files = {}
    for relative, state in sorted(tree_state(build).items()):
        if before.get(relative) == state or is_intermediate(relative):
            continue
        source, target = build / relative, output / "files" / relative
        require(source.is_file() and not source.is_symlink(), f"unsupported build output: {relative}")
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
        files[relative] = file_digest(target)
    require(files, "build produced no outputs to hand over")
    manifest = {"version": 1, "revision": revision, "shard": shard, "build": build.resolve().as_posix(),
                "partition": partition, "files": files}
    (output / "handoff.json").write_text(json.dumps(manifest, sort_keys=True) + "\n", encoding="utf-8")
    return sum((build / relative).stat().st_size for relative in files), len(files)


def safe_relative(relative):
    path = PurePosixPath(relative)
    return (isinstance(relative, str) and relative and "\\" not in relative and ":" not in relative
            and not path.is_absolute() and ".." not in path.parts and path.as_posix() == relative)


def unpack(parts, build, revision, partition):
    """Overlay every compile shard's outputs, refusing a missing or altered one."""
    manifests = {}
    for directory in sorted(parts.iterdir()):
        require((directory / "handoff.json").is_file(), f"handoff has no manifest: {directory.name}")
        manifest = json.loads((directory / "handoff.json").read_text(encoding="utf-8"))
        require(manifest.get("version") == 1 and manifest.get("revision") == revision,
                f"handoff revision differs: {directory.name}")
        require(manifest["build"] == build.resolve().as_posix(), "handoff was built at another path")
        require(manifest["partition"] == partition, "handoff target partition differs from this configuration")
        require(manifest["shard"] not in manifests, "duplicate compile shard")
        manifests[manifest["shard"]] = (directory / "files", manifest["files"])
    require(set(manifests) == set(range(1, len(partition) + 1)), "missing or unexpected compile shard")
    # Verify every part before changing the tree.
    for shard, (root, files) in sorted(manifests.items()):
        require(all(safe_relative(relative) and not is_intermediate(relative) for relative in files),
                f"unsafe handoff path in shard {shard}")
        present = set(tree_state(root))
        require(present == set(files), f"handoff files differ from the manifest in shard {shard}")
        for relative, expected in files.items():
            require(file_digest(root / relative) == expected, f"handoff digest mismatch: {relative}")
    owners = {}
    # A shared dependency may be linked in several shards from the same revision.
    # Its lowest shard wins, so every test job overlays the same bytes.
    for shard, (root, files) in sorted(manifests.items()):
        for relative in files:
            if owners.setdefault(relative, shard) != shard:
                continue
            target = build / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(root / relative, target)
    return owners


def shard_identity(jobs, artifacts, run_id, attempt, count=COMPILE_SHARDS):
    """Return the revision all compile shards built, or None while one still runs.

    Every shard job must be green in this attempt. "Re-run failed jobs" keeps the
    artifact of a shard that already passed, so its latest attempt counts.
    """
    shards = {job["name"].rsplit(SHARD_JOB, 1)[1]: job for job in jobs if SHARD_JOB in job["name"]}
    failed = sorted(name for name, job in shards.items()
                    if job["status"] == "completed" and job["conclusion"] != "success")
    require(not failed, f"hosted compile shard did not pass: {', '.join(failed)}")
    if any(shards.get(f"{shard}/{count}", {}).get("status") != "completed" for shard in range(1, count + 1)):
        return None
    latest = {}
    for artifact in artifacts:
        match = re.fullmatch(rf"hosted-msvc-shard-(\d+)-([0-9a-f]{{40}})-{run_id}-(\d+)", artifact["name"])
        if match and not artifact["expired"] and int(match[3]) <= attempt:
            latest[int(match[1])] = max(latest.get(int(match[1]), (0, "")), (int(match[3]), match[2]))
    require(set(latest) == set(range(1, count + 1)), "hosted compile shard has no identity artifact")
    revisions = {revision for _, revision in latest.values()}
    require(len(revisions) == 1, "hosted compile shards built different revisions")
    return revisions.pop()


def wait_for_identity(repository, run_id, attempt, minutes):
    deadline = time.monotonic() + minutes * 60
    prefix = f"repos/{repository}/actions/runs/{run_id}"
    while True:
        try:
            rows = {}
            for endpoint, field in ((f"{prefix}/attempts/{attempt}/jobs", "jobs"), (f"{prefix}/artifacts", "artifacts")):
                result = subprocess.run(["gh", "api", "--paginate", f"{endpoint}?per_page=100", "--jq", f".{field}[]"],
                                        check=True, capture_output=True, text=True, encoding="utf-8", timeout=120)
                rows[field] = [json.loads(line) for line in result.stdout.splitlines()]
        except (subprocess.SubprocessError, json.JSONDecodeError) as error:
            print(f"GitHub API unavailable, retrying: {error}", file=sys.stderr)
        else:
            revision = shard_identity(rows["jobs"], rows["artifacts"], run_id, attempt)
            if revision:
                return revision
        require(time.monotonic() < deadline, "hosted compile shards did not finish in time")
        time.sleep(60)


def ninja_graph(build):
    return subprocess.run(["ninja", "-C", str(build), "-t", "graph", "all"], check=True,
                          capture_output=True, text=True, encoding="utf-8").stdout


def ninja_partition(build):
    return leaf_partition(ninja_graph(build))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="mode", required=True)
    for mode in ("targets", "pack", "unpack"):
        sub = commands.add_parser(mode)
        sub.add_argument("--build", type=Path, required=True)
        sub.add_argument("--state", type=Path, help="tree snapshot; required by targets and pack")
        if mode == "targets":
            sub.add_argument("--shard", type=int, choices=range(1, COMPILE_SHARDS + 1), required=True)
            sub.add_argument("--output", type=Path, required=True)
        else:
            sub.add_argument("--revision", required=True)
        if mode == "pack":
            sub.add_argument("--shard", type=int, choices=range(1, COMPILE_SHARDS + 1), required=True)
            sub.add_argument("--output", type=Path, required=True)
        if mode == "unpack":
            sub.add_argument("--parts", type=Path, required=True)
    sub = commands.add_parser("identity")
    sub.add_argument("--repository", required=True)
    sub.add_argument("--run", type=int, required=True)
    sub.add_argument("--attempt", type=int, required=True)
    sub.add_argument("--minutes", type=int, required=True)
    sub.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    try:
        if args.mode == "targets":
            partition, objects = ninja_partition(args.build)
            args.output.write_text("\n".join(partition[args.shard - 1]) + "\n", encoding="utf-8")
            args.state.write_text(json.dumps({"files": tree_state(args.build), "partition": partition}), encoding="utf-8")
            print(f"Hosted MSVC shard {args.shard}/{COMPILE_SHARDS}: {len(partition[args.shard - 1])} of "
                  f"{sum(map(len, partition))} leaf targets, {objects[args.shard - 1]} compile objects")
        elif args.mode == "pack":
            state = json.loads(args.state.read_text(encoding="utf-8"))
            size, count = pack(args.build, state["files"], args.output, args.shard, args.revision, state["partition"])
            print(f"Packed {count} build outputs, {size / 1e9:.2f} GB before compression")
        elif args.mode == "identity":
            revision = wait_for_identity(args.repository, args.run, args.attempt, args.minutes)
            args.output.write_text(revision + "\n", encoding="utf-8")
            print(f"Every hosted compile shard passed at {revision}")
        else:
            partition, _ = ninja_partition(args.build)
            owners = unpack(args.parts, args.build, args.revision, partition)
            print(f"Restored {len(owners)} build outputs from {len(partition)} compile shards")
    except (OSError, ValueError, KeyError, TypeError, subprocess.CalledProcessError) as error:
        print(f"Windows build handoff {args.mode} refused: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
