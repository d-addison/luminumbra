#!/usr/bin/env python3
"""Capture native verdicts and assemble revision-bound release records offline.

Workflow input and output directories must have no concurrent external writers.
Snapshots are bounded and links are refused on both Windows and POSIX.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import shlex
import stat
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import validate_release_gates as gates


# Unverified until a native dry run: 97 frames, daystep 1/96, start TOD 0,
# 60 ticks/frame, default world, 120-second readiness and 1800-second deadlines.
# A full solar day spans clear monotonic dawn/dusk and deep night. LUMIN_MOON
# pins full moon without scene/temporal controls that conflict with these modes.
CAPTURE_RECIPES = (
    {"name": "timelapse", "timeout": 1800, "env": {"LUMIN_MOON": "1"},
     "flags": ("--hidden-window", "--no-audio", "--no-ui", "--auto-create-world",
               "--auto-enter-world", "--world-preset", "default", "--readiness-timeout", "120",
               "--timelapse-frames", "97", "--timelapse-daystep", "0.010416666666666666",
               "--timelapse-tod", "0", "--timelapse-ticks", "60",
               "--timelapse-weather", "clear", "--timelapse-dir", "{work}/frames")},
    {"name": "survey", "timeout": 1800, "env": {"LUMIN_MOON": "1"},
     "flags": ("--hidden-window", "--no-audio", "--no-ui", "--auto-create-world",
               "--auto-enter-world", "--world-preset", "default", "--readiness-timeout", "120",
               "--survey", "{work}/frames")},
)
SMOKE_MISSING = "owner-native-windows-smoke: missing or pending native-smoke run evidence"


def require(condition, message):
    if not condition:
        raise gates.GateError(message)


def verdict_limit(name):
    # Smoke retains both the sweep verdict text and frame copies.
    return gates.SMOKE_LIMIT if PurePosixPath(name).name == "smoke.json" else gates.VERDICT_LIMIT


def paths(version):
    gates.parse_release_version(version)
    return (f"docs/release-gates/v{version}.json",
            f"docs/release-gates/verdicts/v{version}/")


def allowed(path, version):
    record, prefix = paths(version)
    name = path.removeprefix(prefix)
    return path == record or (path.startswith(prefix) and name.endswith(".json")
                              and "/" not in name and "\\" not in name)


def regular(info):
    return stat.S_ISREG(info.st_mode) and not reparse(info)


def reparse(info):
    return bool(getattr(info, "st_file_attributes", 0) & 0x400)


def safe_parents(path):
    """Refuse symlinks and Windows junctions, including existing ancestors."""
    lexical = Path(path).absolute()
    absolute = Path(os.path.abspath(lexical))
    # Check before collapsing '..', then check the spelling used for I/O too.
    # The second pass covers missing ancestors in a new output path.
    for spelling in dict.fromkeys((lexical, absolute)):
        for part in (*reversed(spelling.parents), spelling):
            try:
                info = os.lstat(part)
            except FileNotFoundError:
                continue
            require(not stat.S_ISLNK(info.st_mode) and not reparse(info),
                    f"symlink or reparse path refused: {part.name}")
    return absolute


def open_regular(path, flags):
    """Admit one regular descriptor without following links or blocking on FIFOs."""
    path = safe_parents(path)
    descriptor = os.open(path, flags | getattr(os, "O_NONBLOCK", 0)
                         | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_BINARY", 0), 0o644)
    try:
        info = os.fstat(descriptor)
        link = os.lstat(path)
        require(regular(info) and regular(link)
                and (info.st_dev, info.st_ino) == (link.st_dev, link.st_ino),
                f"regular file required: {Path(path).name}")
        return descriptor, info
    except BaseException:
        os.close(descriptor)
        raise


def read_regular(path, limit):
    """Read a bounded snapshot through one verified descriptor, never a FIFO."""
    descriptor, info = open_regular(path, os.O_RDONLY)
    try:
        require(info.st_size <= limit, f"input exceeds size limit: {Path(path).name}")
        with os.fdopen(descriptor, "rb", closefd=False) as stream:
            data = stream.read(limit + 1)
        require(len(data) <= limit, "input exceeds size limit")
        return data
    finally:
        os.close(descriptor)


def verdict_snapshot(directory, *, allow_empty=False):
    directory = safe_parents(directory)
    # The native schema bounds both file count and each report's size.
    names = []
    with os.scandir(directory) as entries:
        for entry in entries:
            require(len(names) < gates.VERDICT_FILE_LIMIT, "too many verdict files")
            require(entry.name.endswith(".json"), f"non-JSON verdict: {entry.name}")
            names.append(entry.name)
    require(bool(names) or allow_empty, "no native verdict files")
    return {name: read_regular(Path(directory) / name, verdict_limit(name))
            for name in sorted(names)}


def verdict_errors(files, version, commit):
    errors, modes, smoke_names = [], set(), []
    try:
        # Validate the exact snapshot that will be copied, using the same schema
        # dispatch as the release gate and tagged package verifier.
        gates.validate_verdict_files(files, version, (commit,), require_smoke=True)
    except gates.GateError as error:
        errors.append(str(error))
    for name, data in sorted(files.items()):
        try:
            report = gates.parse_json(data, verdict_limit(name))
            if type(report) is not dict:
                continue
            if report.get("schema") == gates.SMOKE_SCHEMA:
                smoke_names.append(name)
                if report.get("result") != "pass":
                    errors.append(f"{name}: smoke result is {report.get('result')}")
                continue
            mode = report.get("mode")
            if isinstance(mode, str):
                modes.add(mode)
            checks = report.get("checks")
            checks = checks if type(checks) is list else []
            ids = set()
            for check in checks:
                if type(check) is not dict or type(check.get("id")) is not str:
                    continue
                ids.add(check["id"])
                if check.get("status") != "pass":
                    errors.append(f"{name}: {check['id']}={check.get('status')}")
            required = gates.VERDICT_REQUIRED_CHECK_IDS.get(mode, frozenset()) if isinstance(mode, str) else frozenset()
            for missing in sorted(required - ids):
                errors.append(f"{name}: missing {missing}")
        except gates.GateError as error:
            errors.append(f"{name}: {error}")
    for missing in sorted(set(gates.VERDICT_REQUIRED_CHECK_IDS) - modes):
        errors.append(f"missing {missing} verdict (frame_health)")
    if not smoke_names:
        errors.append("missing smoke.json (native smoke record)")
    elif len(smoke_names) > 1:
        errors.append(f"duplicate smoke records: {', '.join(smoke_names)}")
    return errors


def append_summary(path, text):
    if not path:
        return
    descriptor, _ = open_regular(path, os.O_WRONLY | os.O_APPEND | os.O_CREAT)
    try:
        with os.fdopen(descriptor, "a", encoding="utf-8", closefd=False) as stream:
            stream.write(text)
    finally:
        os.close(descriptor)


def coverage(evidence, summary, required=gates.GATE_IDS):
    lines = ["| Gate | Evidence |", "| --- | --- |"]
    for gate in required:
        detail = evidence.get(gate) or (SMOKE_MISSING.split(": ", 1)[1]
                                       if gate == gates.GATE_IDS[-1] else "missing or pending")
        lines.append(f"| {gate} | {detail} |")
    text = "\n".join(lines) + "\n"
    print(text, end="")
    append_summary(summary, text)


def evidence_map(values, commit):
    result = {}
    for value in values:
        gate, separator, url = value.partition("=")
        require(separator and gate in gates.GATE_IDS and gate not in result,
                f"unknown or duplicate evidence gate: {gate}")
        require(gates.RESULT_URL.fullmatch(url) is not None, f"invalid evidence URL: {gate}")
        gates.validate_evidence(f"{commit} {url}", commit, gate)
        result[gate] = url
    return result


def assemble(args):
    evidence = {}
    reported = False
    required = gates.GATE_IDS
    try:
        paths(args.version)
        required = gates.required_gate_ids(args.version)
        require(gates.SHA.fullmatch(args.qualified_commit) is not None,
                "qualified commit must be a full 40-hex SHA")
        evidence = evidence_map(args.evidence, args.qualified_commit)
        files = verdict_snapshot(args.verdicts_in)
        errors = verdict_errors(files, args.version, args.qualified_commit)
        require(not errors, "; ".join(errors))
        missing = [SMOKE_MISSING if gate == gates.GATE_IDS[-1] else f"{gate}: missing or pending evidence"
                   for gate in gates.GATE_IDS if gate not in evidence]
        require(not missing, "; ".join(missing))
        record = {"schema_version": 1, "version": args.version,
                  "qualified_commit": args.qualified_commit,
                  "gates": [{"id": gate, "status": "passed",
                             "evidence": f"{args.qualified_commit} {evidence[gate]}"}
                            for gate in gates.GATE_IDS]}
        if gates.DETERMINISM_GATE in required:
            require(args.determinism, "missing cross-platform determinism receipt")
            receipt = gates.parse_json(read_regular(args.determinism, gates.RECORD_LIMIT),
                                       gates.RECORD_LIMIT)
            record["gates"].append(receipt)
        else:
            require(not args.determinism, "unexpected determinism receipt for this version")
        gates.validate_record(record, args.version)
        if gates.DETERMINISM_GATE in required:
            evidence[gates.DETERMINISM_GATE] = "four matching server captures"
        record_path, prefix = paths(args.version)
        payload = {prefix + name: data for name, data in files.items()}
        payload[record_path] = (json.dumps(record, indent=2) + "\n").encode()
        require(len(payload[record_path]) <= gates.RECORD_LIMIT, "gate record exceeds size limit")
        # Summary I/O must also succeed before the completed tree is published.
        reported = True
        coverage(evidence, args.summary, required)
        publish_tree(args.out, payload)
    except (OSError, ValueError) as error:
        append_summary(args.summary, f"release records: FAIL: {error}\n\n")
        raise
    finally:
        if not reported:
            coverage(evidence, args.summary, required)


def write_payload(root, payload):
    # Callers own these output trees. Validate all inputs/destinations before writes;
    # payloads precede the record, which is the completion marker.
    for name, data in payload.items():
        destination = root / name
        destination.parent.mkdir(parents=True, exist_ok=True)
        with destination.open("xb+") as stream:
            stream.write(data)
            stream.flush()
            stream.seek(0)
            require(hashlib.sha256(stream.read(len(data) + 1)).digest()
                    == hashlib.sha256(data).digest(), f"copy hash mismatch: {name}")


def publish_tree(output, payload):
    output = safe_parents(output)
    require(not os.path.lexists(output), "assembled output already exists")
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="release-records-", dir=output.parent) as stage:
        tree = Path(stage) / "tree"
        tree.mkdir()
        write_payload(tree, payload)
        os.rename(tree, output)


def guard(root, version, base=None, head=None):
    paths(version)
    root = safe_parents(root)
    require(bool(base) == bool(head), "guard requires both base and head")
    if base:
        require(all(gates.SHA.fullmatch(sha) for sha in (base, head)), "invalid guard commit")
        gates.validate_qualified_tree(root, base, head, paths(version)[0])
        entries = gates.git(root, "diff", "--raw", "--no-abbrev", "--no-ext-diff", "--no-textconv",
                            "--ignore-submodules=none", "--find-renames", "-z", base, head, "--").split(b"\0")
        entries = iter(entries)
        for entry in entries:
            if not entry:
                continue
            metadata = entry.decode().split()
            name = next(entries).decode("utf-8")
            require(metadata[-1] in ("A", "M") and metadata[1] in ("100644", "100755"),
                    f"rename, deletion or nonregular change refused: {name}")
            require(allowed(name, version), f"outside records-only paths: {name}")
        return
    entries = gates.git(root, "status", "--porcelain=v1", "-z", "--untracked-files=all",
                        "--ignore-submodules=none").split(b"\0")
    for entry in entries:
        if not entry:
            continue
        status, name = entry[:2].decode(), entry[3:].decode("utf-8")
        require(all(char in " AM?" for char in status), f"rename, deletion or type change refused: {name}")
        require(allowed(name, version), f"outside records-only paths: {name}")
        tracked = gates.git(root, "ls-files", "--stage", "-z", "--", name)
        require(not tracked or tracked.startswith((b"100644 ", b"100755 ")),
                f"symlink or submodule change refused: {name}")
        safe_parents(root / name)
        require(regular(os.lstat(root / name)), f"nonregular changed path: {name}")


def source_tree(source, version):
    source = safe_parents(source)
    record_path, prefix = paths(version)
    directories = {str(parent) for name in (record_path, prefix + "verdict.json")
                   for parent in PurePosixPath(name).parents if str(parent) != "."}
    payload = {}
    pending = [source]
    count = 0
    # At most 64 verdicts, one record and the fixed ancestor directories.
    while pending:
        directory = pending.pop()
        with os.scandir(directory) as entries:
            for entry in entries:
                count += 1
                require(count <= gates.VERDICT_FILE_LIMIT + len(directories) + 1, "source tree exceeds file bound")
                name = (directory / entry.name).relative_to(source).as_posix()
                info = os.lstat(entry.path)
                require(not stat.S_ISLNK(info.st_mode) and not reparse(info), f"symlink source: {name}")
                if stat.S_ISDIR(info.st_mode):
                    require(name in directories, f"unexpected source directory: {name}")
                    pending.append(Path(entry.path))
                else:
                    require(allowed(name, version), f"unexpected source file: {name}")
                    payload[name] = read_regular(entry.path, verdict_limit(name))
    require(record_path in payload and any(name.startswith(prefix) for name in payload), "incomplete assembled tree")
    record = gates.parse_json(payload[record_path], gates.RECORD_LIMIT)
    commit = gates.validate_record(record, version)
    files = {name[len(prefix):]: data for name, data in payload.items() if name.startswith(prefix)}
    errors = verdict_errors(files, version, commit)
    require(not errors, "; ".join(errors))
    return dict(sorted(payload.items(), key=lambda item: (item[0] == record_path, item[0])))


def file_identity(info):
    return info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns


def identity(path):
    return file_identity(os.lstat(path))


def replace_payload(destination, data, mode=0o644):
    """Close a complete sibling staging file before replacement, also on Windows."""
    descriptor, name = tempfile.mkstemp(prefix=".release-records-", dir=destination.parent)
    staged = Path(name)
    owned = identity(staged)
    try:
        with os.fdopen(descriptor, "wb") as stream:
            stream.write(data)
            stream.flush()
            installed = file_identity(os.fstat(stream.fileno()))
        os.chmod(staged, mode)
        # The caller owns this directory; no concurrent external writers are admitted.
        os.replace(staged, destination)
        return installed
    finally:
        if os.path.lexists(staged) and identity(staged)[:2] == owned[:2]:
            staged.unlink()


def apply(args):
    root = safe_parents(args.repo_root)
    payload = source_tree(args.source, args.version)
    guard(root, args.version)
    _, prefix = paths(args.version)
    directory = safe_parents(root / prefix)
    if os.path.lexists(directory):
        existing = verdict_snapshot(directory, allow_empty=True)
        require(all(prefix + name in payload for name in existing),
                "existing verdict absent from assembled tree; refusing stale reports")
    originals = {}
    for name in payload:
        destination = safe_parents(root / name)
        if os.path.lexists(destination):
            data = read_regular(destination, verdict_limit(name))
            originals[name] = (identity(destination), data, stat.S_IMODE(os.lstat(destination).st_mode))
        else:
            originals[name] = (None, None, 0o644)
    changed = []
    try:
        for name, data in payload.items():
            destination = root / name
            destination.parent.mkdir(parents=True, exist_ok=True)
            before = originals[name][0]
            current = identity(destination) if os.path.lexists(destination) else None
            require(current == before, f"destination changed before copy: {name}")
            changed.append((name, replace_payload(destination, data, originals[name][2])))
        guard(root, args.version)
    except BaseException:
        for name, replaced in reversed(changed):
            destination = root / name
            if os.path.lexists(destination) and identity(destination) == replaced:
                original = originals[name][1]
                if original is None:
                    destination.unlink()
                else:
                    replace_payload(destination, original, originals[name][2])
        raise


def capture(args):
    output = safe_parents(args.out)
    failures = []
    for recipe in CAPTURE_RECIPES:
        work = output.parent / (output.name + "-" + recipe["name"])
        verdict = output / (recipe["name"] + ".json")
        command = [str(Path(args.client).absolute()),
                   *(flag.format(work=work) for flag in recipe["flags"]),
                   "--save-root", str(work / "saves"), "--verdict-out", str(verdict)]
        print(shlex.join(command))
        if args.dry_print:
            continue
        output.mkdir(parents=True, exist_ok=True)
        work.mkdir(parents=True, exist_ok=True)
        safe_parents(verdict)
        env = os.environ.copy()
        # Remove inherited capture adapters that would refuse timelapse and survey.
        for name in ("LUMIN_CAPTURE_DIAGNOSTICS", "LUMINUMBRA_VISUAL_SWEEP"):
            env.pop(name, None)
        env.update(recipe["env"])
        # Saved player settings (field of view, graphics) change the judged frames.
        # An empty settings folder gives every account and rerun the defaults.
        with tempfile.TemporaryDirectory(prefix="settings-", dir=work.absolute(),
                                         ignore_cleanup_errors=True) as settings:
            env.update(APPDATA=settings, XDG_CONFIG_HOME=settings)
            try:
                result = subprocess.run(command, env=env, timeout=recipe["timeout"], check=False)
                if result.returncode:
                    failures.append(f"{recipe['name']}: client exit {result.returncode}")
            except subprocess.TimeoutExpired:
                failures.append(f"{recipe['name']}: capture deadline expired")
        try:
            data = read_regular(verdict, gates.VERDICT_LIMIT)
            report = gates.parse_json(data, gates.VERDICT_LIMIT)
            gates.validate_verdict_capture_size(report.get("frame_records"), recipe["name"])
            failed = [check.get("id", "unknown") for check in report.get("checks", [])
                      if check.get("status") != "pass"]
            if failed or report.get("verdict") != "pass":
                failures.append(f"{recipe['name']}: failing checks {', '.join(failed) or 'verdict'}")
        except (OSError, ValueError, AttributeError, TypeError) as error:
            failures.append(f"{recipe['name']}: verdict unavailable: {error}")
    require(not failures, "; ".join(failures))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    command = commands.add_parser("capture")
    command.add_argument("--client", required=True)
    command.add_argument("--out", required=True, type=Path)
    command.add_argument("--dry-print", action="store_true")
    command = commands.add_parser("assemble")
    command.add_argument("--repo-root", required=True, type=Path)
    command.add_argument("--version", required=True)
    command.add_argument("--qualified-commit", required=True)
    command.add_argument("--verdicts-in", required=True, type=Path)
    command.add_argument("--evidence", action="append", default=[])
    command.add_argument("--determinism", help="verified cross-platform comparison receipt")
    command.add_argument("--out", required=True, type=Path)
    command.add_argument("--summary", type=Path)
    command = commands.add_parser("guard")
    command.add_argument("--repo-root", required=True, type=Path)
    command.add_argument("--version", required=True)
    command.add_argument("--base")
    command.add_argument("--head")
    command = commands.add_parser("apply")
    command.add_argument("--repo-root", required=True, type=Path)
    command.add_argument("--version", required=True)
    command.add_argument("--from", dest="source", required=True, type=Path)
    args = parser.parse_args(argv)
    try:
        if args.command == "guard":
            guard(args.repo_root, args.version, args.base, args.head)
        else:
            {"capture": capture, "assemble": assemble, "apply": apply}[args.command](args)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f"release records: FAIL: {error}", file=sys.stderr)
        return 1
    print("release records: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
