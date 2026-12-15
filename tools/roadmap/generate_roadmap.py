#!/usr/bin/env python3
"""Generate a cross-milestone roadmap with a dependency map and critical path.

The input is the set of open GitHub milestones and every issue in them (read
live through `gh api`, or from a JSON snapshot). Dependency edges are parsed
from issue bodies. The output is deterministic for a given snapshot: no
timestamps, stable ordering everywhere.

Issue bodies are untrusted data. They are only scanned for issue numbers; no
text in them is executed, followed or fetched.

Snapshot shape (JSON object):

    {
      "repo": "owner/name",
      "milestones": [{"number": 1, "title": "v0.3.3 - ...", "state": "open"}],
      "issues": [{"number": 7, "title": "...", "state": "open",
                  "state_reason": null, "milestone": 1, "body": "..."}],
      "external": [{"number": 9, "title": "...", "state": "closed",
                    "state_reason": "completed", "milestone_title": null,
                    "is_pull_request": false}]
    }

`external` records issues that open issues reference but that live outside the
open milestones. It is optional; a reference to a number that is in neither
list is reported as dangling.
"""

from __future__ import annotations

import argparse
import difflib
import json
from pathlib import Path
import re
import subprocess
import sys

REPO = "d-addison/luminumbra"
ROOT = Path(__file__).resolve().parents[2]
DEFAULT_OUTPUT = "docs/roadmap-generated.md"
REGENERATE_COMMAND = "python3 -B tools/roadmap/generate_roadmap.py"

_REF = r"(?:d-addison/luminumbra)?#(\d+)"
_JOIN = r"[\s,;&+/)(*_]*"
_LIST = rf"{_REF}(?:{_JOIN}(?:\b(?:and|or)\b)?{_JOIN}{_REF})*"
_AFTER_KEYWORD = r"(?:[\s:*_(\[]|\bissue\b)*"
BLOCK_RE = re.compile(
    rf"(?<!\w)(?:depends\s+on|blocked\s+by|requires|after|stacked\s+on)\b{_AFTER_KEYWORD}({_LIST})",
    re.IGNORECASE)
PARENT_RE = re.compile(rf"(?<!\w)part\s+of\b{_AFTER_KEYWORD}({_LIST})", re.IGNORECASE)
REF_RE = re.compile(_REF)
FENCE_RE = re.compile(r"^ {0,3}(`{3,}|~{3,})(.*)$")
COMMENT_RE = re.compile(r"<!--.*?-->", re.DOTALL)
VERSION_RE = re.compile(r"^\s*v?(\d+)\.(\d+)\.(\d+)")


# --------------------------------------------------------------------------
# Parsing
# --------------------------------------------------------------------------

def strip_fenced_code(body: str) -> str:
    """Drop fenced code blocks (and HTML comments); keep everything else."""
    kept = []
    fence = None  # (character, length) while inside a fence
    for line in (body or "").replace("\r\n", "\n").replace("\r", "\n").split("\n"):
        match = FENCE_RE.match(line)
        if fence is None:
            if match:
                marker = match.group(1)
                if marker[0] == "`" and "`" in match.group(2):
                    kept.append(line)  # inline code span, not a fence
                    continue
                fence = (marker[0], len(marker))
                continue
            kept.append(line)
        elif match and match.group(1)[0] == fence[0] and len(match.group(1)) >= fence[1] \
                and not match.group(2).strip():
            fence = None
    return COMMENT_RE.sub("", "\n".join(kept))


def parse_links(body: str | None) -> tuple[list[int], list[int]]:
    """Return (blockers, parents) as sorted unique issue numbers."""
    text = strip_fenced_code(body or "")
    blockers = {int(n) for found in BLOCK_RE.finditer(text) for n in REF_RE.findall(found.group(1))}
    parents = {int(n) for found in PARENT_RE.finditer(text) for n in REF_RE.findall(found.group(1))}
    return sorted(blockers), sorted(parents)


def parse_version(title: str):
    match = VERSION_RE.match(title or "")
    return tuple(int(part) for part in match.groups()) if match else None


def short_label(title: str) -> str:
    match = VERSION_RE.match(title or "")
    if match:
        return "v" + ".".join(match.groups())
    return re.split(r"\s+(?:\u2014|\u2013|-)\s+", (title or "").strip(), maxsplit=1)[0]


WITHHELD = "[title withheld by public-tree rules]"
_PUBLIC_TREE = []


def _public_tree_findings(text: str) -> list:
    """Findings from the repository's public-tree text rules, when available."""
    if not _PUBLIC_TREE:
        module = None
        path = ROOT / "tools" / "ci" / "validate_public_tree.py"
        if path.is_file():
            import importlib.util
            spec = importlib.util.spec_from_file_location("_roadmap_public_tree", path)
            module = importlib.util.module_from_spec(spec)
            try:
                sys.modules[spec.name] = module  # dataclasses need the module registered
                spec.loader.exec_module(module)
            except Exception:  # the rules are optional; never fail generation on them
                module = None
        _PUBLIC_TREE.append(module)
    module = _PUBLIC_TREE[0]
    if module is None:
        return []
    return module.inspect_text(DEFAULT_OUTPUT, text)


def clean(text: str) -> str:
    """Make untrusted text safe for one markdown table cell or list line.

    Issue titles are free text. A title that trips the public-tree text rules
    (internal labels, paths, tokens) is replaced so the generated file stays
    publishable.
    """
    if text and _public_tree_findings(text):
        return WITHHELD
    text = re.sub(r"[\x00-\x1f\x7f]+", " ", text or "")
    text = " ".join(text.split())
    return (text.replace("|", "\\|").replace("<", "&lt;").replace(">", "&gt;")
            .replace("`", "'"))


# --------------------------------------------------------------------------
# Model
# --------------------------------------------------------------------------

class Node:
    def __init__(self, number, title, state, reason, milestone, milestone_title,
                 is_pr, body, scoped):
        self.number = number
        self.title = title or ""
        self.is_open = state == "open"
        self.reason = reason
        self.milestone = milestone  # milestone number or None
        self.milestone_title = milestone_title
        self.is_pr = is_pr
        self.scoped = scoped  # True: in an open milestone, body parsed
        self.blockers, self.parents = parse_links(body) if scoped else ([], [])
        self.blockers = [n for n in self.blockers if n != number]
        self.parents = [n for n in self.parents if n != number]


class Model:
    def __init__(self, snapshot: dict):
        self.repo = snapshot.get("repo", REPO)
        self.milestones = {}
        for item in snapshot.get("milestones", []):
            self.milestones[item["number"]] = item
        self.nodes: dict[int, Node] = {}
        for item in snapshot.get("issues", []):
            if item.get("is_pull_request"):
                continue
            self.nodes[item["number"]] = Node(
                item["number"], item.get("title"), item.get("state", "open"),
                item.get("state_reason"), item.get("milestone"), None, False,
                item.get("body"), True)
        for item in snapshot.get("external", []):
            self.nodes.setdefault(item["number"], Node(
                item["number"], item.get("title"), item.get("state", "open"),
                item.get("state_reason"), None, item.get("milestone_title"),
                bool(item.get("is_pull_request")), None, False))
        # Milestone order: versioned by semantic version, then tracks by title.
        versioned = sorted((parse_version(m["title"]), m["number"])
                           for m in self.milestones.values() if parse_version(m["title"]))
        tracks = sorted((m["title"], m["number"]) for m in self.milestones.values()
                        if not parse_version(m["title"]))
        self.versioned = [number for _, number in versioned]
        self.tracks = [number for _, number in tracks]
        self.order = self.versioned + self.tracks
        self.rank = {number: index for index, number in enumerate(self.versioned)}

        self.dangling = []         # (issue, referenced)
        self.not_planned = []      # (issue, blocker)
        self.unscheduled = []      # (issue, blocker)
        self.pr_blockers = []      # (issue, blocker)
        self.inversions = []       # (issue, blocker)
        self.edges: dict[int, set[int]] = {}   # blocker -> blocked (open only)
        self.blocked_by: dict[int, set[int]] = {}
        self.children: dict[int, set[int]] = {}
        self._build()

    def _build(self):
        for number in sorted(self.nodes):
            node = self.nodes[number]
            if not node.scoped:
                continue
            for parent in node.parents:
                self.children.setdefault(parent, set()).add(number)
            if not node.is_open:
                continue
            for blocker_number in node.blockers:
                blocker = self.nodes.get(blocker_number)
                if blocker is None:
                    self.dangling.append((number, blocker_number))
                    continue
                if blocker.is_pr:
                    if blocker.is_open:
                        self.pr_blockers.append((number, blocker_number))
                    continue
                if not blocker.is_open:
                    if blocker.reason == "not_planned":
                        self.not_planned.append((number, blocker_number))
                    continue
                if blocker.milestone is None:
                    self.unscheduled.append((number, blocker_number))
                self.edges.setdefault(blocker_number, set()).add(number)
                self.blocked_by.setdefault(number, set()).add(blocker_number)
                mine, theirs = node.milestone, blocker.milestone
                if mine in self.rank and theirs in self.rank and self.rank[theirs] > self.rank[mine]:
                    self.inversions.append((number, blocker_number))
            for parent in node.parents:
                if parent not in self.nodes:
                    self.dangling.append((number, parent))

    # -- queries ----------------------------------------------------------

    def open_issues(self, milestone):
        return [n for n in sorted(self.nodes)
                if self.nodes[n].scoped and self.nodes[n].is_open
                and self.nodes[n].milestone == milestone]

    def closed_count(self, milestone):
        return sum(1 for node in self.nodes.values()
                   if node.scoped and not node.is_open and node.milestone == milestone)

    def has_dependency_info(self, number):
        return bool(self.blocked_by.get(number) or self.edges.get(number)
                    or self.nodes[number].blockers or self.nodes[number].parents
                    or self.children.get(number))

    def no_info(self, milestone):
        return [n for n in self.open_issues(milestone) if not self.has_dependency_info(n)]


# --------------------------------------------------------------------------
# Graph analysis
# --------------------------------------------------------------------------

def strongly_connected(nodes, edges):
    """Iterative Tarjan. Returns components as sorted lists, in stable order."""
    index = {}
    low = {}
    on_stack = set()
    stack = []
    result = []
    counter = 0
    for root in sorted(nodes):
        if root in index:
            continue
        work = [(root, iter(sorted(edges.get(root, ()))))]
        index[root] = low[root] = counter
        counter += 1
        stack.append(root)
        on_stack.add(root)
        while work:
            current, children = work[-1]
            advanced = False
            for child in children:
                if child not in nodes:
                    continue
                if child not in index:
                    index[child] = low[child] = counter
                    counter += 1
                    stack.append(child)
                    on_stack.add(child)
                    work.append((child, iter(sorted(edges.get(child, ())))))
                    advanced = True
                    break
                if child in on_stack:
                    low[current] = min(low[current], index[child])
            if advanced:
                continue
            work.pop()
            if work:
                parent = work[-1][0]
                low[parent] = min(low[parent], low[current])
            if low[current] == index[current]:
                component = []
                while True:
                    member = stack.pop()
                    on_stack.discard(member)
                    component.append(member)
                    if member == current:
                        break
                result.append(sorted(component))
    return sorted(result)


def cycles(model: Model):
    nodes = {n for n, node in model.nodes.items() if node.is_open and not node.is_pr}
    return [c for c in strongly_connected(nodes, model.edges) if len(c) > 1]


class Chains:
    """Longest blocking chains over a node subset (cycles collapsed)."""

    def __init__(self, nodes, edges):
        nodes = set(nodes)
        self.components = strongly_connected(nodes, {n: {m for m in edges.get(n, ()) if m in nodes}
                                                     for n in nodes})
        self.of = {m: i for i, c in enumerate(self.components) for m in c}
        successors = {i: set() for i in range(len(self.components))}
        predecessors = {i: set() for i in range(len(self.components))}
        for n in nodes:
            for m in edges.get(n, ()):
                if m in nodes and self.of[n] != self.of[m]:
                    successors[self.of[n]].add(self.of[m])
                    predecessors[self.of[m]].add(self.of[n])
        indegree = {i: len(p) for i, p in predecessors.items()}
        ready = sorted(i for i, d in indegree.items() if d == 0)
        self.depth = {}
        self.previous = {}
        while ready:
            current = ready.pop(0)
            best = None
            for pred in sorted(predecessors[current]):
                key = (-self.depth[pred], self.components[pred][0])
                if best is None or key < best[0]:
                    best = (key, pred)
            self.depth[current] = len(self.components[current]) + (-best[0][0] if best else 0)
            self.previous[current] = best[1] if best else None
            for nxt in sorted(successors[current]):
                indegree[nxt] -= 1
                if indegree[nxt] == 0:
                    ready.append(nxt)
            ready.sort()

    def path_ending_in(self, members):
        candidates = {self.of[m] for m in members if m in self.of}
        if not candidates:
            return []
        end = min(candidates, key=lambda i: (-self.depth[i], self.components[i][0]))
        return self.path_to(end)

    def path_to(self, end):
        path = []
        while end is not None:
            path.append(self.components[end])
            end = self.previous[end]
        return list(reversed(path))

    def longest(self):
        if not self.components:
            return []
        return self.path_ending_in([m for c in self.components for m in c])


def chain_length(path):
    return sum(len(component) for component in path)


# --------------------------------------------------------------------------
# Rendering
# --------------------------------------------------------------------------

def milestone_label(model: Model, number):
    if number is None:
        return "unscheduled"
    return short_label(model.milestones[number]["title"]) if number in model.milestones else f"m{number}"


def issue_ref(number):
    return f"#{number}"


def render_chain(model: Model, path):
    parts = []
    for component in path:
        if len(component) == 1:
            number = component[0]
            node = model.nodes[number]
            parts.append(f"#{number} [{milestone_label(model, node.milestone)}] {clean(node.title)}")
        else:
            parts.append("cycle {" + ", ".join(f"#{n}" for n in component) + "}")
    return parts


def blocker_text(model: Model, node: Node):
    items = []
    for number in node.blockers:
        other = model.nodes.get(number)
        if other is None:
            items.append(f"#{number} (missing)")
        elif other.is_pr:
            items.append(f"#{number} (pull request)")
        elif not other.is_open:
            items.append(f"#{number} (closed)")
        elif other.milestone != node.milestone:
            items.append(f"#{number} [{milestone_label(model, other.milestone)}]")
        else:
            items.append(f"#{number}")
    return items


def fmt_numbers(numbers):
    return ", ".join(f"#{n}" for n in numbers)


def render(model: Model) -> str:
    out = []
    add = out.append
    add("# Generated roadmap and dependency map")
    add("")
    add("This file is generated. Do not edit it by hand.")
    add("")
    add("Regenerate it from live GitHub data with:")
    add("")
    add("```")
    add(REGENERATE_COMMAND)
    add("```")
    add("")
    add("Verify that it is current with `" + REGENERATE_COMMAND + " --check`. "
        "The hand-written [coordinated roadmap](roadmap.md) records objectives and "
        "release state; this file records the dependency structure declared in issue "
        "bodies (\"Depends on\", \"Blocked by\", \"Requires\", \"After\", \"Stacked on\"; "
        "\"Part of\" is a parent link and never blocks). Closed blockers are satisfied "
        "and do not count. A milestone with little dependency information shows a short "
        "critical path because the edges are undeclared, not because the work is independent.")
    add("")

    chains = Chains({n for n, node in model.nodes.items() if node.is_open and not node.is_pr},
                    model.edges)

    # ---- milestone table
    add("## Milestones")
    add("")
    add("Chain columns count issues: \"inside\" uses only blockers in the same milestone; "
        "\"ending here\" is the longest chain, across milestones, that finishes in this one.")
    add("")
    add("| Milestone | Kind | Open | Closed | No dependency info | Chain inside | Chain ending here |")
    add("| --- | --- | ---: | ---: | ---: | ---: | ---: |")
    inside = {}
    ending = {}
    for number in model.order:
        members = set(model.open_issues(number))
        inner = Chains(members, model.edges)
        inside[number] = inner.longest()
        ending[number] = chains.path_ending_in(members)
        kind = "version" if number in model.rank else "track"
        add("| {} | {} | {} | {} | {} | {} | {} |".format(
            clean(model.milestones[number]["title"]), kind, len(members),
            model.closed_count(number), len(model.no_info(number)),
            chain_length(inside[number]) or "-", chain_length(ending[number]) or "-"))
    add("")

    # ---- milestone graph
    add("## Milestone dependency map")
    add("")
    add("Each edge points from the milestone holding a blocking open issue to the "
        "milestone holding the blocked issue; the label is the number of issue edges. "
        "Dotted edges are inversions (the blocker is in a later version). Edges inside one "
        "milestone are not drawn.")
    add("")
    counts = {}
    for blocker, blocked in sorted(model.edges.items()):
        for target in sorted(blocked):
            source_ms = model.nodes[blocker].milestone
            target_ms = model.nodes[target].milestone
            if source_ms != target_ms:
                counts[(source_ms, target_ms)] = counts.get((source_ms, target_ms), 0) + 1

    def sort_key(number):
        return (model.order.index(number),) if number in model.order else (len(model.order),)

    add("```mermaid")
    add("graph LR")
    used = {m for pair in counts for m in pair}
    for number in model.order:
        label = clean(short_label(model.milestones[number]["title"])).replace('"', "'")
        add(f'  m{number}["{label} ({len(model.open_issues(number))} open)"]')
    if None in used:
        add('  unscheduled["unscheduled"]')
    for (source, target), count in sorted(counts.items(), key=lambda kv: (sort_key(kv[0][0]),
                                                                          sort_key(kv[0][1]))):
        s = "unscheduled" if source is None else f"m{source}"
        t = "unscheduled" if target is None else f"m{target}"
        inverted = source in model.rank and target in model.rank and model.rank[source] > model.rank[target]
        add(f"  {s} -.->|{count}| {t}" if inverted else f"  {s} -->|{count}| {t}")
    add("```")
    add("")
    if counts:
        add("| From | To | Edges |")
        add("| --- | --- | ---: |")
        for (source, target), count in sorted(counts.items(), key=lambda kv: (sort_key(kv[0][0]),
                                                                              sort_key(kv[0][1]))):
            add(f"| {milestone_label(model, source)} | {milestone_label(model, target)} | {count} |")
        add("")
    else:
        add("No cross-milestone blocking edges are declared.")
        add("")

    # ---- critical path
    add("## Critical path")
    add("")
    longest = chains.longest()
    if chain_length(longest) <= 1:
        add("No blocking chain longer than one issue is declared.")
    else:
        add(f"The longest open blocking chain has {chain_length(longest)} issues. "
            "Each issue is blocked by the one above it.")
        add("")
        for index, line in enumerate(render_chain(model, longest), 1):
            add(f"{index}. {line}")
    add("")
    versions = model.versioned
    if versions:
        last = versions[-1]
        add(f"Latest version milestone: {milestone_label(model, last)} "
            f"({len(model.open_issues(last))} open issues).")
        if not model.open_issues(last):
            add("It holds no open issues, so no chain can end in it. The longest chain among "
                "version milestones is the one above (or the deepest entry below).")
        add("")
    add("### Deepest chain ending in each milestone")
    add("")
    for number in model.order:
        path = ending[number]
        if chain_length(path) <= 1:
            continue
        add(f"- **{clean(model.milestones[number]['title'])}**: {chain_length(path)} issues")
        for line in render_chain(model, path):
            add(f"  - {line}")
    add("")

    # ---- per-milestone sections
    add("## Milestone details")
    add("")
    for number in model.order:
        milestone = model.milestones[number]
        issues = model.open_issues(number)
        add(f"### {clean(milestone['title'])}")
        add("")
        add(f"{len(issues)} open, {model.closed_count(number)} closed.")
        add("")
        if not issues:
            add("No open issues.")
            add("")
            continue
        for issue in issues:
            node = model.nodes[issue]
            line = f"- #{issue} {clean(node.title)}"
            details = []
            if node.blockers:
                details.append("blocked by " + ", ".join(blocker_text(model, node)))
            if node.parents:
                details.append("part of " + fmt_numbers(node.parents))
            dependants = sorted(model.edges.get(issue, ()))
            if dependants:
                details.append("blocks " + fmt_numbers(dependants))
            if details:
                line += " (" + "; ".join(details) + ")"
            add(line)
        missing = model.no_info(number)
        add("")
        add(f"No dependency info ({len(missing)} of {len(issues)}): "
            + (fmt_numbers(missing) if missing else "none") + ".")
        add("")

    # ---- problems
    add("## Problems")
    add("")
    problems = 0

    def section(title, rows):
        nonlocal problems
        add(f"### {title}")
        add("")
        if rows:
            problems += len(rows)
            out.extend(rows)
        else:
            add("None.")
        add("")

    rows = []
    for issue, blocker in sorted(set(model.inversions)):
        node, other = model.nodes[issue], model.nodes[blocker]
        rows.append(f"- #{issue} [{milestone_label(model, node.milestone)}] is blocked by "
                    f"#{blocker} [{milestone_label(model, other.milestone)}], which is in a later "
                    "version milestone.")
    section("Inversions", rows)
    section("Cycles", [f"- {fmt_numbers(c)} block each other." for c in cycles(model)])
    section("Blocked by an issue closed as not planned",
            [f"- #{i} is blocked by #{b}, which was closed as not planned."
             for i, b in sorted(set(model.not_planned))])
    section("Blockers outside every open milestone",
            [f"- #{i} is blocked by #{b}, which is open but not in an open milestone."
             for i, b in sorted(set(model.unscheduled))])
    section("Dangling references",
            [f"- #{i} references #{r}, which is not in the snapshot."
             for i, r in sorted(set(model.dangling))])
    section("Open pull requests named as blockers",
            [f"- #{i} names #{b}, an open pull request; it is not tracked as an issue edge."
             for i, b in sorted(set(model.pr_blockers))])
    add(f"Total problems: {problems}.")
    return "\n".join(out) + "\n"


# --------------------------------------------------------------------------
# Input
# --------------------------------------------------------------------------

def run_gh(args):
    try:
        done = subprocess.run(["gh", "api", *args], check=True, capture_output=True,
                              text=True, encoding="utf-8")
    except FileNotFoundError:
        raise SystemExit("error: gh is not installed")
    except subprocess.CalledProcessError as error:
        raise SystemExit(f"error: gh api {' '.join(args)} failed: {error.stderr.strip()}")
    return done.stdout


def gh_list(path):
    decoder = json.JSONDecoder()
    text = run_gh(["--paginate", path, "--jq", ".[]"]).strip()
    items = []
    position = 0
    while position < len(text):
        item, position = decoder.raw_decode(text, position)
        items.append(item)
        while position < len(text) and text[position].isspace():
            position += 1
    return items


def fetch_live(repo):
    milestones = gh_list(f"repos/{repo}/milestones?state=open&per_page=100")
    snapshot = {"repo": repo, "milestones": [], "issues": [], "external": []}
    for item in sorted(milestones, key=lambda m: m["number"]):
        snapshot["milestones"].append({"number": item["number"], "title": item["title"],
                                       "state": item["state"]})
        for issue in gh_list(f"repos/{repo}/issues?milestone={item['number']}&state=all&per_page=100"):
            if "pull_request" in issue:
                continue
            snapshot["issues"].append({
                "number": issue["number"], "title": issue["title"], "state": issue["state"],
                "state_reason": issue.get("state_reason"), "milestone": item["number"],
                "body": issue.get("body") or ""})
    snapshot["issues"].sort(key=lambda i: i["number"])
    known = {i["number"] for i in snapshot["issues"]}
    wanted = set()
    for issue in snapshot["issues"]:
        if issue["state"] == "open":
            blockers, parents = parse_links(issue["body"])
            wanted.update(blockers + parents)
    for number in sorted(wanted - known):
        try:
            text = subprocess.run(["gh", "api", f"repos/{repo}/issues/{number}"], check=True,
                                  capture_output=True, text=True, encoding="utf-8").stdout
        except subprocess.CalledProcessError:
            continue  # missing: reported as a dangling reference
        item = json.loads(text)
        snapshot["external"].append({
            "number": number, "title": item.get("title", ""), "state": item.get("state", "open"),
            "state_reason": item.get("state_reason"),
            "milestone_title": (item.get("milestone") or {}).get("title"),
            "is_pull_request": "pull_request" in item})
    return snapshot


def load_snapshot(path):
    with open(path, encoding="utf-8") as handle:
        data = json.load(handle)
    if not isinstance(data, dict) or "milestones" not in data or "issues" not in data:
        raise SystemExit(f"error: {path} is not a roadmap snapshot")
    return data


def write_snapshot(path, snapshot):
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        json.dump(snapshot, handle, indent=1, sort_keys=True)
        handle.write("\n")


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--snapshot", help="read this JSON snapshot instead of calling gh")
    parser.add_argument("--write-snapshot", help="save the live fetch to this JSON file")
    parser.add_argument("--output", default=None,
                        help=f"markdown file to write (default {DEFAULT_OUTPUT} under the repo root)")
    parser.add_argument("--repo", default=REPO)
    parser.add_argument("--check", action="store_true",
                        help="exit 1 if the output file differs from a fresh render")
    args = parser.parse_args(argv)

    if args.snapshot:
        snapshot = load_snapshot(args.snapshot)
    else:
        snapshot = fetch_live(args.repo)
        if args.write_snapshot:
            write_snapshot(args.write_snapshot, snapshot)
    text = render(Model(snapshot))
    output = Path(args.output) if args.output else ROOT / DEFAULT_OUTPUT

    if args.check:
        try:
            current = output.read_bytes().decode("utf-8")
        except FileNotFoundError:
            current = None
        if current == text:
            return 0
        print(f"{output} is out of date. Regenerate with: {REGENERATE_COMMAND}", file=sys.stderr)
        if current is not None:
            diff = list(difflib.unified_diff(current.splitlines(), text.splitlines(),
                                             "current", "fresh", lineterm="", n=0))
            for line in diff[:40]:
                print(line, file=sys.stderr)
        return 1

    output.parent.mkdir(parents=True, exist_ok=True)
    with open(output, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
