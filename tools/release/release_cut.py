#!/usr/bin/env python3
"""Decide release cuts from captured inputs; never mutate repository state."""

import argparse
from dataclasses import asdict, dataclass
import json
import os
from pathlib import Path
import re
import stat
import sys


REQUIRED_GATES = ("release-gates", "native-evidence")
VERSION = re.compile(r"(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)(-dev)?")
SHA = re.compile(r"[0-9a-fA-F]{40}")
MILESTONE = re.compile(r"^v?(\d+\.\d+\.\d+)(?=$|\s|[:—–-])")


@dataclass(frozen=True)
class Decision:
    action: str
    tag: str
    sha: str
    reason: str


def _noop(reason):
    return Decision("NOOP", "", "", reason)


def _version(text):
    if not isinstance(text, str) or not VERSION.fullmatch(text.strip()):
        return None
    return text.strip()


def tag_matches_version(tag, version_text) -> str | None:
    """Return the gate-record core only when tag and VERSION agree exactly."""
    version = _version(version_text)
    if version is None or not isinstance(tag, str):
        return None
    if version.endswith("-dev"):
        core = version[:-4]
        return core if re.fullmatch(r"v" + re.escape(core) + r"-rc\.([1-9]\d*)", tag) else None
    return version if tag == "v" + version else None


def decide(version_text, branch, head_sha, milestones, gates, tags) -> Decision:
    """Fail closed on incomplete inputs, in the documented decision order."""
    try:
        return _decide(version_text, branch, head_sha, milestones, gates, tags)
    except Exception:
        # Malformed captured data must never turn a scheduled decision into a cut.
        return _noop("Malformed release input prevents a cut.")


def _decide(version_text, branch, head_sha, milestones, gates, tags):
    version = _version(version_text)
    if version is None:
        return _noop("VERSION must be X.Y.Z or X.Y.Z-dev.")
    development = version.endswith("-dev")
    core = version[:-4] if development else version
    if branch not in ("devel", "main"):
        return _noop("Branch must be devel or main.")
    if branch == "devel" and not development:
        return _noop("Branch devel requires a -dev VERSION suffix (mismatch).")
    if branch == "main" and development:
        return _noop("Branch main requires VERSION without the -dev suffix (mismatch).")
    if not isinstance(head_sha, str) or not SHA.fullmatch(head_sha):
        return _noop("Head commit must be a full 40-hex SHA.")
    head_sha = head_sha.lower()

    if isinstance(milestones, dict):
        milestones = [milestones]
    if not isinstance(milestones, list):
        return _noop("Milestones must be a list of milestone objects.")
    matches = []
    for milestone in milestones:
        if not isinstance(milestone, dict) or not isinstance(milestone.get("title"), str):
            return _noop("Malformed milestone object.")
        match = MILESTONE.match(milestone["title"])
        if match and match[1] == core:
            matches.append(milestone)
    if not matches:
        return _noop(f"VERSION {core} has no milestone (mismatch).")
    if len(matches) != 1:
        return _noop(f"VERSION {core} has multiple matching milestones.")
    milestone = matches[0]
    if milestone.get("state") != "open":
        return _noop("Release milestone must be open.")
    open_issues = milestone.get("open_issues")
    if type(open_issues) is not int or open_issues < 0:
        return _noop("Milestone has invalid open issues count.")
    if open_issues != 0:
        return _noop(f"Milestone has {open_issues} open issues.")
    closed_issues = milestone.get("closed_issues")
    if type(closed_issues) is not int or closed_issues < 1:
        return _noop("Milestone must have at least 1 closed issue.")

    if not isinstance(tags, dict) or any(
        not isinstance(name, str) or not isinstance(sha, str) or not SHA.fullmatch(sha)
        for name, sha in tags.items()
    ):
        return _noop("Tags must map names to full 40-hex commit SHAs.")
    final_tag = "v" + core
    if final_tag in tags:
        return _noop(f"VERSION {core} is already released as {final_tag}.")
    rc_pattern = re.compile(re.escape(final_tag) + r"-rc\.([1-9]\d*)")
    highest_rc = "0"
    already_cut = None
    if branch == "devel":
        # Scan each captured tag once; memory is independent of tag count.
        for tag, sha in tags.items():
            match = rc_pattern.fullmatch(tag)
            if match:
                if sha.lower() == head_sha:
                    already_cut = min(already_cut, tag) if already_cut else tag
                number = "".join(str(int(digit)) for digit in match[1])
                if (len(number), number) > (len(highest_rc), highest_rc):
                    highest_rc = number
        if already_cut:
            return _noop(f"This commit was already cut as {already_cut}.")

    if not isinstance(gates, dict) or not isinstance(gates.get("commit"), str):
        return _noop("Gate results must identify their commit.")
    if gates["commit"].lower() != head_sha:
        return _noop("Gate results are stale: commit differs from head.")
    results = gates.get("results")
    for name in REQUIRED_GATES:
        if not isinstance(results, dict) or results.get(name) != "pass":
            return _noop(f"Required gate {name} is missing or not pass.")
    # Decimal carry avoids Python's integer-string length limit for captured refs.
    prefix = highest_rc.rstrip("9")
    next_rc = (prefix[:-1] + str(int(prefix[-1]) + 1) if prefix else "1") + "0" * (len(highest_rc) - len(prefix))
    tag = f"{final_tag}-rc.{next_rc}" if development else final_tag
    if tag in tags:
        return _noop(f"Chosen tag {tag} already exists.")
    return Decision("CUT-RC" if development else "CUT-FINAL", tag, head_sha,
                    f"Milestone is empty and every required gate passed for {branch}.")


def parse_ls_remote(text) -> dict:
    """Read tag refs, with peeled annotated refs winning in either line order."""
    tags, peeled = {}, {}
    if not isinstance(text, str):
        return tags
    for line in text.splitlines():
        fields = line.split()
        if len(fields) != 2 or not SHA.fullmatch(fields[0]):
            continue
        sha, ref = fields
        if not ref.startswith("refs/tags/"):
            continue
        name = ref[len("refs/tags/"):]
        if name.endswith("^{}"):
            if name[:-3]:
                peeled[name[:-3]] = sha.lower()
        elif name:
            tags[name] = sha.lower()
    tags.update(peeled)
    return tags


def _read_text(path):
    # Open once: nonblocking on POSIX so a FIFO cannot stall a scheduled run.
    descriptor = os.open(path, os.O_RDONLY | getattr(os, "O_NONBLOCK", 0))
    try:
        if not stat.S_ISREG(os.fstat(descriptor).st_mode):
            raise ValueError(f"not a regular input file: {path}")
        stream = os.fdopen(descriptor, encoding="utf-8")
    except BaseException:
        os.close(descriptor)
        raise
    with stream:
        return stream.read()


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    decision_parser = commands.add_parser("decide")
    for argument in ("branch", "head", "version-file", "milestones", "gates", "tags"):
        decision_parser.add_argument("--" + argument, required=True)
    decision_parser.add_argument("--github-output")
    check_parser = commands.add_parser("check-tag")
    check_parser.add_argument("--tag", required=True)
    check_parser.add_argument("--version-file", required=True)
    args = parser.parse_args(argv)
    if args.command == "check-tag":
        try:
            core = tag_matches_version(args.tag, _read_text(args.version_file))
        except (OSError, ValueError):
            core = None
        if core is None:
            print("Tag does not match a readable, valid VERSION.", file=sys.stderr)
            return 1
        print(core)
        return 0
    try:
        version = _read_text(args.version_file)
        milestones = json.loads(_read_text(args.milestones))
        gates = json.loads(_read_text(args.gates))
        tags = parse_ls_remote(_read_text(args.tags))
        decision = decide(version, args.branch, args.head, milestones, gates, tags)
    except (OSError, ValueError, RecursionError) as exc:
        reason = "input unreadable: " + " ".join(str(exc).splitlines())
        decision = _noop(reason)
        print("::warning::" + reason, file=sys.stderr)
    print(json.dumps(asdict(decision)))
    if args.github_output:
        try:
            with Path(args.github_output).open("a", encoding="utf-8") as output:
                for name, value in asdict(decision).items():
                    output.write(f"{name}={' '.join(value.splitlines())}\n")
        except (OSError, UnicodeError) as exc:
            print(f"::warning::output unwritable: {exc}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
