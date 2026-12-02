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


# main (RC and final cuts) needs the validator's release record and the native
# verdicts. devel only reports CI readiness for promotion: its record and verdicts
# cannot exist before the version change reaches main.
REQUIRED_GATES = ("release-gates", "native-evidence")
PROMOTE_GATES = ("release-gates",)
VERSION = re.compile(r"(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)(-dev|-rc\.([1-9]\d*))?")
SHA = re.compile(r"[0-9a-fA-F]{40}")
MILESTONE = re.compile(r"^v?(\d+\.\d+\.\d+)(?=$|\s|[:—–-])")


@dataclass(frozen=True)
class Decision:
    action: str
    tag: str
    sha: str
    reason: str
    # Pull request actions only: the branch to create, its base, and the new VERSION.
    branch: str = ""
    base: str = ""
    version: str = ""


def _noop(reason):
    return Decision("NOOP", "", "", reason)


def _version(text):
    if not isinstance(text, str) or not VERSION.fullmatch(text.strip()):
        return None
    return text.strip()


def _core(version):
    """Return (core, kind, rc number text) for a version accepted by _version."""
    match = VERSION.fullmatch(version)
    core = version.split("-", 1)[0]
    if match[4] == "-dev":
        return core, "dev", ""
    if match[5]:
        return core, "rc", match[5]
    return core, "final", ""


def tag_matches_version(tag, version_text) -> str | None:
    """Return the gate-record version only when tag and VERSION agree exactly.

    Only main carries a taggable VERSION (X.Y.Z-rc.N or X.Y.Z); an X.Y.Z-dev
    VERSION on devel matches no tag.
    """
    version = _version(version_text)
    if version is None or not isinstance(tag, str):
        return None
    if version.endswith("-dev"):
        return None
    return version if tag == "v" + version else None


def decide(version_text, branch, head_sha, milestones, gates, tags, *,
           main_version_text=None, branches=None, open_prs=None,
           devel_in_main=None, releases=None, devel_version_text=None) -> Decision:
    """Fail closed on incomplete inputs, in the documented decision order.

    Every tag is cut on main, because the release validator only qualifies commits
    on main's first-parent history. devel never yields a cut: with release gates
    green at its head it yields PROMOTE (a pull request to main that sets
    VERSION to the next X.Y.Z-rc.N), and BUMP-DEVEL (move devel to the next -dev)
    once the final tag exists. main at X.Y.Z-rc.N yields CUT-RC, then FINALIZE
    (a pull request that sets VERSION to X.Y.Z, once that RC's release is
    published and its gates still pass at the head), unless same-core devel
    changes are absent from main: those require re-promotion as rc.N+1 first.
    A later devel core does not block finalization. main at X.Y.Z yields
    CUT-FINAL. The pull request actions need main_version_text (empty text means
    main has no VERSION file yet), the remote branch names, the head branches of
    open pull requests, devel_in_main (is the devel head already in main) and,
    for FINALIZE, the releases list and a valid devel_version_text. Missing or
    malformed devel VERSION or unknown ancestry refuses finalization.
    """
    try:
        return _decide(version_text, branch, head_sha, milestones, gates, tags,
                       main_version_text, branches, open_prs, devel_in_main, releases, devel_version_text)
    except Exception:
        # Malformed captured data must never turn a scheduled decision into a cut.
        return _noop("Malformed release input prevents a cut.")


def _parts(core):
    return tuple(int(piece) for piece in core.split("."))


def _in_flight(branches, open_prs, *, name, core=None):
    """Return a refusal reason unless no branch or open pull request uses this name.

    With core, an open pull request from any release branch of that X.Y.Z (RC or
    final) also counts, so a promotion never races a finalization of the same
    version. Merged branches may persist, so only the exact name checks branches.
    """
    for values in (branches, open_prs):
        if not isinstance(values, (list, set, tuple, frozenset)) or any(
                not isinstance(value, str) for value in values):
            return "Branch and pull request lists are required to promote."
    for value in (*branches, *open_prs):
        if value == name:
            return f"Promotion branch {name} is already in flight."
    for value in open_prs:
        if core is not None and (value == f"release/v{core}" or value.startswith(f"release/v{core}-rc.")):
            return f"Pull request {value} for {core} is already in flight."
    return None


def _next_number(numbers):
    """Return the decimal successor of the largest number (digit strings, no leading zeros)."""
    highest = max(numbers, key=lambda text: (len(text), text), default="0")
    # Decimal carry avoids Python's integer-string length limit for captured refs.
    prefix = highest.rstrip("9")
    return (prefix[:-1] + str(int(prefix[-1]) + 1) if prefix else "1") + "0" * (len(highest) - len(prefix))


def _promote(core, head_sha, tags, main_version_text, branches, open_prs, devel_in_main):
    if not isinstance(main_version_text, str):
        return _noop("Release gates pass for devel, but main VERSION input is missing.")
    if type(devel_in_main) is not bool:
        return _noop("Whether main already contains the devel head is required to promote.")
    if devel_in_main:
        return _noop("Main already contains the devel head; it was already promoted.")
    numbers = [match[1] for tag in tags
               if (match := re.fullmatch(re.escape("v" + core) + r"-rc\.([1-9]\d*)", tag))]
    main = main_version_text.strip()
    if main:
        main_version = _version(main)
        if main_version is None:
            return _noop("Main VERSION is malformed; promotion refused.")
        main_core, kind, number = _core(main_version)
        if kind == "dev":
            return _noop("Main VERSION must not be a -dev version (mismatch).")
        if _parts(main_core) > _parts(core):
            return _noop("Main VERSION is newer than devel (mismatch).")
        if main_core == core:
            if kind == "final":
                return _noop(f"Main already carries {core}; it was already promoted.")
            # An RC on main that was never tagged is superseded, not repeated.
            numbers.append(number)
    version = f"{core}-rc.{_next_number(numbers)}"
    refusal = _in_flight(branches, open_prs, name=f"release/v{version}", core=core)
    if refusal:
        return _noop(refusal)
    return Decision("PROMOTE", "", head_sha,
                    f"Release gates pass for the devel head; promoting {version} to main.",
                    f"release/v{version}", "main", version)


def _finalize(core, rc_tag, head_sha, releases, branches, open_prs, devel_in_main, devel_version_text):
    devel_version = _version(devel_version_text)
    if devel_version is None:
        return _noop("Devel VERSION is missing or malformed; finalization refused.")
    if type(devel_in_main) is not bool:
        return _noop("Whether main already contains the devel head is required to finalize.")
    if not devel_in_main and _core(devel_version)[0] == core:
        return _noop(f"Devel has {core} changes absent from main; finalization waits for re-promotion as rc.N+1.")
    if not isinstance(releases, list) or any(
            not isinstance(release, dict) or not isinstance(release.get("tagName"), str)
            or type(release.get("isDraft")) is not bool for release in releases):
        return _noop("The release list is required to finalize.")
    if not any(release["tagName"] == rc_tag and not release["isDraft"] for release in releases):
        return _noop(f"Release {rc_tag} is not published yet; finalization waits for it.")
    refusal = _in_flight(branches, open_prs, name=f"release/v{core}", core=core)
    if refusal:
        return _noop(refusal)
    return Decision("FINALIZE", "", head_sha,
                    f"{rc_tag} is published and qualified at the main head; promoting main to {core}.",
                    f"release/v{core}", "main", core)


def _bump_devel(core, head_sha, entries, branches, open_prs):
    current = _parts(core)
    later = sorted({_parts(found) for found, milestone in entries
                    if milestone.get("state") == "open" and _parts(found) > current})
    if not later:
        return _noop(f"VERSION {core} is already released as v{core}; "
                     "no later open milestone to move devel to.")
    following = ".".join(str(piece) for piece in later[0]) + "-dev"
    refusal = _in_flight(branches, open_prs, name=f"release/v{following}")
    if refusal:
        return _noop(refusal)
    return Decision("BUMP-DEVEL", "", head_sha,
                    f"v{core} exists; moving devel to {following}.", f"release/v{following}",
                    "devel", following)


def _decide(version_text, branch, head_sha, milestones, gates, tags,
            main_version_text=None, branches=None, open_prs=None,
            devel_in_main=None, releases=None, devel_version_text=None):
    version = _version(version_text)
    if version is None:
        return _noop("VERSION must be X.Y.Z, X.Y.Z-rc.N or X.Y.Z-dev.")
    core, kind, _ = _core(version)
    if branch not in ("devel", "main"):
        return _noop("Branch must be devel or main.")
    if branch == "devel" and kind != "dev":
        return _noop("Branch devel requires a -dev VERSION suffix (mismatch).")
    if branch == "main" and kind == "dev":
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

    if not isinstance(gates, dict) or not isinstance(gates.get("commit"), str):
        return _noop("Gate results must identify their commit.")
    if gates["commit"].lower() != head_sha:
        return _noop("Gate results are stale: commit differs from head.")
    results = gates.get("results")
    for name in (PROMOTE_GATES if branch == "devel" else REQUIRED_GATES):
        if not isinstance(results, dict) or results.get(name) != "pass":
            return _noop(f"Required gate {name} is missing or not pass.")
    if branch == "devel":
        return _promote(core, head_sha, tags, main_version_text, branches, open_prs, devel_in_main)
    if kind == "final":
        return Decision("CUT-FINAL", final_tag, head_sha,
                        "Milestone is empty and every required gate passed for main.")
    rc_tag = f"{final_tag}-rc.{_core(version)[2]}"
    if rc_tag in tags:
        if tags[rc_tag].lower() != head_sha:
            return _noop(f"{rc_tag} already exists at another commit.")
        return _finalize(core, rc_tag, head_sha, releases, branches, open_prs, devel_in_main, devel_version_text)
    return Decision("CUT-RC", rc_tag, head_sha,
                    "Milestone is empty and every required gate passed for main.")


def candidate_version(version_text, branch, head_sha) -> str | None:
    """Return the release version whose gate record and verdicts qualify this head.

    Only main qualifies a release: its VERSION, X.Y.Z-rc.N or X.Y.Z. devel
    qualifies nothing, because the validator accepts only commits on main.
    """
    version = _version(version_text)
    if version is None or not isinstance(head_sha, str) or not SHA.fullmatch(head_sha):
        return None
    if branch != "main" or version.endswith("-dev"):
        return None
    return version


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


def _read_workflow(path):
    # Bound each captured workflow to 1 MiB, including reads after fstat.
    limit = 1024 * 1024
    descriptor = os.open(path, os.O_RDONLY | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_BINARY", 0))
    try:
        metadata = os.fstat(descriptor)
        if not stat.S_ISREG(metadata.st_mode) or metadata.st_size > limit:
            raise ValueError("workflow input must be a regular file of at most 1 MiB")
        stream = os.fdopen(descriptor, "rb")
    except BaseException:
        os.close(descriptor)
        raise
    with stream:
        data = stream.read(limit + 1)
    if len(data) > limit:
        raise ValueError("workflow input exceeds 1 MiB")
    return data


def workflow_drift(main_path, devel_path):
    """Compare captured workflow bytes; missing or unreadable inputs are drift."""
    try:
        devel = _read_workflow(devel_path)
    except (OSError, ValueError):
        return "unreadable"
    try:
        main_workflow = _read_workflow(main_path)
    except FileNotFoundError:
        return "missing-on-main"
    except (OSError, ValueError):
        return "unreadable"
    return "identical" if main_workflow == devel else "different"


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    decision_parser = commands.add_parser("decide")
    for argument in ("branch", "head", "version-file", "milestones", "gates", "tags"):
        decision_parser.add_argument("--" + argument, required=True)
    decision_parser.add_argument("--github-output")
    for argument in ("main-version-file", "devel-version-file", "branches", "open-prs", "releases"):
        decision_parser.add_argument("--" + argument)
    decision_parser.add_argument("--devel-in-main", choices=("true", "false"))
    check_parser = commands.add_parser("check-tag")
    check_parser.add_argument("--tag", required=True)
    check_parser.add_argument("--version-file", required=True)
    candidate_parser = commands.add_parser("candidate")
    for argument in ("branch", "head", "version-file"):
        candidate_parser.add_argument("--" + argument, required=True)
    drift_parser = commands.add_parser("workflow-drift")
    for argument in ("main-file", "devel-file"):
        drift_parser.add_argument("--" + argument, required=True)
    drift_parser.add_argument("--github-summary")
    args = parser.parse_args(argv)
    if args.command == "workflow-drift":
        status = workflow_drift(args.main_file, args.devel_file)
        if status == "identical":
            print(status)
            return 0
        reason = f"Release-cut workflow drift: {status}; a promotion pull request brings main up to date."
        print("::warning::" + reason)
        if args.github_summary:
            try:
                with Path(args.github_summary).open("a", encoding="utf-8") as output:
                    output.write(reason + "\n")
            except (OSError, UnicodeError) as exc:
                print(f"::warning::summary unwritable: {exc}", file=sys.stderr)
        return 0
    if args.command == "candidate":
        try:
            found = candidate_version(_read_text(args.version_file), args.branch, args.head)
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
        if args.devel_version_file:
            extra["devel_version_text"] = _read_text(args.devel_version_file)
        if args.branches:
            extra["branches"] = parse_ls_remote_heads(_read_text(args.branches))
        if args.open_prs:
            extra["open_prs"] = parse_open_prs(json.loads(_read_text(args.open_prs)))
        if args.releases:
            extra["releases"] = json.loads(_read_text(args.releases))
        if args.devel_in_main:
            extra["devel_in_main"] = args.devel_in_main == "true"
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
