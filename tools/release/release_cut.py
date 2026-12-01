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
    # Promotion actions only: the branch to create, its base, and the new VERSION.
    branch: str = ""
    base: str = ""
    version: str = ""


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


def decide(version_text, branch, head_sha, milestones, gates, tags, *,
           main_version_text=None, branches=None, open_prs=None) -> Decision:
    """Fail closed on incomplete inputs, in the documented decision order.

    Besides NOOP, CUT-RC and CUT-FINAL, devel can yield PROMOTE (open the
    release/vX.Y.Z pull request to main once an RC was cut from this exact head)
    and BUMP-DEVEL (move devel to the next -dev after the final tag exists).
    Both need main_version_text (empty text means main has no VERSION file yet),
    the remote branch names and the head branches of open pull requests.
    """
    try:
        return _decide(version_text, branch, head_sha, milestones, gates, tags,
                       main_version_text, branches, open_prs)
    except Exception:
        # Malformed captured data must never turn a scheduled decision into a cut.
        return _noop("Malformed release input prevents a cut.")


def _parts(core):
    return tuple(int(piece) for piece in core.split("."))


def _in_flight(name, branches, open_prs):
    """Return a refusal reason unless no branch or open pull request uses this name."""
    for values in (branches, open_prs):
        if not isinstance(values, (list, set, tuple, frozenset)) or any(
                not isinstance(value, str) for value in values):
            return "Branch and pull request lists are required to promote."
    if name in branches or name in open_prs:
        return f"Promotion branch {name} is already in flight."
    return None


def _promote(core, head_sha, cut_tag, main_version_text, branches, open_prs):
    if not isinstance(main_version_text, str):
        return _noop(f"{cut_tag} was cut from this commit, but main VERSION input is missing.")
    main = main_version_text.strip()
    if main:
        main_version = _version(main)
        if main_version is None:
            return _noop("Main VERSION is malformed; promotion refused.")
        main_core = main_version.removesuffix("-dev")
        if main_core == core:
            return _noop(f"Main already carries {core}; it was already promoted.")
        if _parts(main_core) > _parts(core):
            return _noop("Main VERSION is newer than devel (mismatch).")
    name = f"release/v{core}"
    refusal = _in_flight(name, branches, open_prs)
    if refusal:
        return _noop(refusal)
    return Decision("PROMOTE", "", head_sha,
                    f"{cut_tag} was cut from this commit; promoting {core} to main.",
                    name, "main", core)


def _bump_devel(core, head_sha, entries, branches, open_prs):
    current = _parts(core)
    later = sorted({_parts(found) for found, milestone in entries
                    if milestone.get("state") == "open" and _parts(found) > current})
    if not later:
        return _noop(f"VERSION {core} is already released as v{core}; "
                     "no later open milestone to move devel to.")
    following = ".".join(str(piece) for piece in later[0]) + "-dev"
    name = f"release/v{following}"
    refusal = _in_flight(name, branches, open_prs)
    if refusal:
        return _noop(refusal)
    return Decision("BUMP-DEVEL", "", head_sha,
                    f"v{core} exists; moving devel to {following}.", name, "devel", following)


def _decide(version_text, branch, head_sha, milestones, gates, tags,
            main_version_text=None, branches=None, open_prs=None):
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
    entries = []
    for milestone in milestones:
        if not isinstance(milestone, dict) or not isinstance(milestone.get("title"), str):
            return _noop("Malformed milestone object.")
        match = MILESTONE.match(milestone["title"])
        if match:
            entries.append((match[1], milestone))

    if not isinstance(tags, dict) or any(
        not isinstance(name, str) or not isinstance(sha, str) or not SHA.fullmatch(sha)
        for name, sha in tags.items()
    ):
        return _noop("Tags must map names to full 40-hex commit SHAs.")
    final_tag = "v" + core
    if final_tag in tags:
        if branch == "devel":
            return _bump_devel(core, head_sha, entries, branches, open_prs)
        return _noop(f"VERSION {core} is already released as {final_tag}.")
    matches = [milestone for found, milestone in entries if found == core]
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

    if not isinstance(gates, dict) or not isinstance(gates.get("commit"), str):
        return _noop("Gate results must identify their commit.")
    if gates["commit"].lower() != head_sha:
        return _noop("Gate results are stale: commit differs from head.")
    results = gates.get("results")
    for name in REQUIRED_GATES:
        if not isinstance(results, dict) or results.get(name) != "pass":
            return _noop(f"Required gate {name} is missing or not pass.")
    if already_cut:
        return _promote(core, head_sha, already_cut, main_version_text, branches, open_prs)
    # Decimal carry avoids Python's integer-string length limit for captured refs.
    prefix = highest_rc.rstrip("9")
    next_rc = (prefix[:-1] + str(int(prefix[-1]) + 1) if prefix else "1") + "0" * (len(highest_rc) - len(prefix))
    tag = f"{final_tag}-rc.{next_rc}" if development else final_tag
    if tag in tags:
        return _noop(f"Chosen tag {tag} already exists.")
    return Decision("CUT-RC" if development else "CUT-FINAL", tag, head_sha,
                    f"Milestone is empty and every required gate passed for {branch}.")


def candidate_version(version_text, branch, head_sha, tags) -> str | None:
    """Return the release version whose gate record and verdicts qualify this head.

    main qualifies the final X.Y.Z. devel qualifies the RC already tagged at the
    head (the highest one) or, when none is, the next X.Y.Z-rc.N.
    """
    version = _version(version_text)
    if version is None or not isinstance(head_sha, str) or not SHA.fullmatch(head_sha):
        return None
    if not isinstance(tags, dict):
        return None
    development = version.endswith("-dev")
    core = version[:-4] if development else version
    if branch == "main" and not development:
        return core
    if branch != "devel" or not development:
        return None
    pattern = re.compile(re.escape("v" + core) + r"-rc\.([1-9]\d*)")
    highest, at_head = 0, 0
    for tag, sha in tags.items():
        match = pattern.fullmatch(tag) if isinstance(tag, str) and isinstance(sha, str) else None
        if match:
            number = int(match[1])
            highest = max(highest, number)
            if sha.lower() == head_sha.lower():
                at_head = max(at_head, number)
    return f"{core}-rc.{at_head or highest + 1}"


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


def parse_ls_remote_heads(text) -> list:
    """Read branch names from `git ls-remote --heads` output."""
    names = []
    if isinstance(text, str):
        for line in text.splitlines():
            fields = line.split()
            if len(fields) == 2 and SHA.fullmatch(fields[0]) and fields[1].startswith("refs/heads/"):
                names.append(fields[1][len("refs/heads/"):])
    return names


def parse_open_prs(value) -> list:
    """Accept a JSON list of head branch names or of objects with headRefName."""
    if not isinstance(value, list):
        raise ValueError("open pull requests must be a JSON list")
    names = [item.get("headRefName") if isinstance(item, dict) else item for item in value]
    if any(not isinstance(name, str) for name in names):
        raise ValueError("open pull request entries must name a head branch")
    return names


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
    for argument in ("main-version-file", "branches", "open-prs"):
        decision_parser.add_argument("--" + argument)
    check_parser = commands.add_parser("check-tag")
    check_parser.add_argument("--tag", required=True)
    check_parser.add_argument("--version-file", required=True)
    candidate_parser = commands.add_parser("candidate")
    for argument in ("branch", "head", "version-file", "tags"):
        candidate_parser.add_argument("--" + argument, required=True)
    args = parser.parse_args(argv)
    if args.command == "candidate":
        try:
            found = candidate_version(_read_text(args.version_file), args.branch, args.head,
                                      parse_ls_remote(_read_text(args.tags)))
        except (OSError, ValueError):
            found = None
        if found is None:
            print("No release candidate version can be derived.", file=sys.stderr)
            return 1
        print(found)
        return 0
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
        extra = {}
        if args.main_version_file:
            extra["main_version_text"] = _read_text(args.main_version_file)
        if args.branches:
            extra["branches"] = parse_ls_remote_heads(_read_text(args.branches))
        if args.open_prs:
            extra["open_prs"] = parse_open_prs(json.loads(_read_text(args.open_prs)))
        decision = decide(version, args.branch, args.head, milestones, gates, tags, **extra)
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
