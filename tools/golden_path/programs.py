"""Checks written as programs. A node names one; it runs when the work is recorded and can only
refuse. Each reads documents the node delivered, plus earlier results the journal holds.

Nothing here knows a game, an engine or a language: a program compares what the documents say."""

from pathlib import Path

from .common import digest, identifier, local, normalized_sha, note, portable, read, require, sha


def document(journal, results, role):
    """The JSON document delivered under `role` by the node being recorded."""
    ref = next((row for row in results if row["role"] == role), None)
    require(ref is not None, f"missing {role}")
    data = read(local(journal.root, ref["path"]))
    require(isinstance(data, dict), f"{role} must be an object")
    return data


def earlier(journal, step, role, part=None):
    """The document an earlier, accepted node delivered."""
    result = journal.done.get((step, part))
    require(result is not None, f"{step} has not been recorded")
    ref = next(row for row in result["outputs"] if row["role"] == role)
    return read(local(journal.root, ref["path"]))


def text(value, what):
    require(isinstance(value, str) and value.strip(), f"supply {what}")
    return note(value)


def names(value, what):
    require(isinstance(value, list) and all(isinstance(item, str) and item for item in value)
            and len(set(value)) == len(value), f"{what} must be a list of unique names")
    return value


def size(journal, task, results):
    data = document(journal, results, "job_size")
    choices = journal.path.get("sizes", ["small", "normal", "large"])
    require(data.get("size") in choices, f"size must be one of {', '.join(choices)}")
    text(data.get("reason"), "the reason for the size")
    return 1


def profile(journal, task, results):
    from . import addons
    return addons.PROFILE.verify(journal.root, document(journal, results, "project_profile"))


def agree(sections, kind):
    """One word means one thing in every contract which uses it."""
    seen = {}
    for name, section in sections.items():
        for key, value in section.get(kind, {}).items():
            text(value, f"a value for {key}")
            if key in seen and seen[key][1] != value:
                raise ValueError(f'"{key}" is "{seen[key][1]}" in {seen[key][0]} but '
                                 f'"{value}" in {name}')
            seen.setdefault(key, (name, value))


def events(data):
    """Every event with its sender and receivers, checked against the sections that use it."""
    sections = data.get("sections")
    require(isinstance(sections, dict) and sections, "supply the contract sections")
    for name, section in sections.items():
        require(isinstance(section, dict), f"section {name} must be an object")
    agree(sections, "terms")
    agree(sections, "units")
    declared = {socket for section in sections.values()
                for socket in names(section.get("sockets", []), "sockets")}
    for name, section in sections.items():
        for socket in names(section.get("uses_sockets", []), "uses_sockets"):
            require(socket in declared, f"{name} uses socket {socket} which no contract declares")
    rows = data.get("events", [])
    require(isinstance(rows, list), "events must be a list")
    ids = [row.get("id") for row in rows]
    require(len(set(ids)) == len(ids), "an event id is used twice")
    for row in rows:
        event = row["id"]
        sender = row.get("sender")
        receivers = names(row.get("receivers", []), "receivers")
        require(sender in sections, f"event {event} has no known sender")
        require(receivers and set(receivers) <= set(sections),
                f"event {event} has no known receiver")
        require(event in sections[sender].get("emits", []), f"{sender} does not emit {event}")
        for receiver in receivers:
            require(event in sections[receiver].get("handles", []),
                    f"{receiver} does not handle {event}")
    for name, section in sections.items():
        for kind in ("emits", "handles"):
            for event in names(section.get(kind, []), kind):
                require(event in ids, f"{name} {kind[:-1]}s {event} which no event names")
    return rows


def crosscheck(journal, task, results):
    data = document(journal, results, "contracts")
    return len(events(data)) + len(data["sections"])


def wiring(journal, task, results):
    rows = events(earlier(journal, "contracts", "contracts"))
    wanted = {(row["id"], row["sender"], receiver) for row in rows for receiver in row["receivers"]}
    links = document(journal, results, "wiring").get("links")
    require(isinstance(links, list), "list the links")
    found = set()
    for link in links:
        key = (link.get("event"), link.get("sender"), link.get("receiver"))
        text(link.get("place"), "where the link is made")
        require(key in wanted, f"link {key[0]} from {key[1]} to {key[2]} is not in the contracts")
        found.add(key)
    missing = sorted(wanted - found)
    require(not missing, "missing link " + ", ".join(f"{e} {s} to {r}" for e, s, r in missing))
    return len(found)


def savepath(journal, task, results):
    data = document(journal, results, "saved_path")
    ids = [step["id"] for step in journal.path["steps"]]
    require(data.get("path_version") == journal.path["hash"] and data.get("nodes") == ids[:-1],
            "the saved path must name this path version and every node before acceptance")
    for key in ("answers", "costs", "failures"):
        require(isinstance(data.get(key), list), f"list the {key}")
    return len(ids)


def tests_needed(journal, task, results):
    data = document(journal, results, "test_need")
    if data.get("decision") == "none":
        text(data.get("reason"), "why no test is needed")
        return 1
    require(data.get("decision") == "test" and isinstance(data.get("tests"), list)
            and data["tests"], "answer test or none")
    for row in data["tests"]:
        for field in ("requirement", "mistake", "place", "why_missed"):
            text(row.get(field), f"{field} for every test")
    return len(data["tests"])


def run(journal, results, role, failing):
    data = document(journal, results, role)
    require(type(data.get("tests_run")) is int and data["tests_run"] > 0,
            "zero tests ran: a filter which matches nothing is not a pass")
    log = data.get("log")
    require(isinstance(log, dict) and set(log) == {"path", "sha256"}, "attach the log")
    path = local(journal.root, log["path"])
    require(path.stat().st_size and log["sha256"] in (sha(path), normalized_sha(path)),
            "the report or log is empty")
    require(type(data.get("exit_code")) is int and isinstance(data.get("command"), str)
            and data["command"].strip(), "record the command and its exit code")
    failures = data.get("failures", [])
    if failing:
        require(data["exit_code"] != 0 and failures and not data.get("compile_error"),
                "a compile error or a pass is not a failing run")
        for row in failures:
            text(row.get("test"), "the failing test")
            text(row.get("reason"), "the reason it failed")
    else:
        require(data["exit_code"] == 0 and not failures, "the tests did not pass")
    return data["tests_run"]


def failing_run(journal, task, results):
    return run(journal, results, results[0]["role"], True)


def passing_run(journal, task, results):
    return run(journal, results, results[0]["role"], False)


def fold(name):
    """The key two spellings of one file share, also on a file system which ignores case."""
    return portable(name).casefold()


def locked(rows, root):
    require(isinstance(rows, list) and rows, "list the locked tests")
    for row in rows:
        path = local(root, portable(row["path"]))
        require(row["sha256"] in (sha(path), normalized_sha(path)),
                f"locked test {row['path']} has changed")
    return {fold(row["path"]) for row in rows}


def freeze_tests(journal, task, results):
    return len(locked(document(journal, results, "locked_tests").get("tests"), journal.root))


def scope(journal, task, results):
    data = document(journal, results, "scope_report")
    slices = earlier(journal, "slices", "slices")["slices"]
    allowed = next(row for row in slices if row["id"] == task["part"])
    frozen = locked(earlier(journal, "freeze_tests", "locked_tests", task["part"])["tests"],
                    journal.root)
    changed = {fold(name): name for name in names(data.get("changed"), "changed")}
    require(not frozen & set(changed), "a frozen test was changed")
    own = {fold(name) for name in names(allowed["files"], "files")}
    outside = sorted(name for key, name in changed.items() if key not in own)
    require(not outside, "files outside the slice: " + ", ".join(outside))
    return len(changed)


def slices(journal, task, results):
    rows = document(journal, results, "slices").get("slices")
    require(isinstance(rows, list) and rows, "list the slices")
    owner = {}
    for row in rows:
        require(isinstance(row, dict) and set(row) >= {"id", "files"}, "every slice has an id and files")
        identifier(row["id"])
        for name in names(row["files"], "files") or [None]:
            require(name is not None, f"slice {row['id']} has no files")
            name = fold(name)
            require(owner.setdefault(name, row["id"]) == row["id"],
                    f"file {name} belongs to slices {owner[name]} and {row['id']}")
    require(len({row["id"] for row in rows}) == len(rows), "slice ids repeat")
    return len(rows)


def strength(journal, task, results):
    data = document(journal, results, "strength_report")
    breaks = [row for row in data.get("breaks", []) if row.get("visible") is True]
    require(breaks, "make at least one break which changes visible behaviour")
    for test in names(data.get("tests"), "tests"):
        alone = [row for row in breaks if test in row.get("caught_by_new", [])
                 and not row.get("caught_by_old")]
        require(alone, f"test {test} catches no break which the older tests miss")
    return len(data["tests"])


REGISTRY = {name: value for name, value in dict(
    size=size, profile=profile, crosscheck=crosscheck, wiring=wiring, savepath=savepath,
    tests_needed=tests_needed, failing_run=failing_run, passing_run=passing_run,
    freeze_tests=freeze_tests, scope=scope, slices=slices, strength=strength).items()}

# Programs that inspect only hash-pinned outputs and earlier journal documents; safe to re-run
# at replay without touching live repository files.
PURE = frozenset({"size", "crosscheck", "wiring", "savepath", "tests_needed", "strength", "slices"})


def fingerprint(root, name):
    """What a file, or a folder with everything in it, holds now: one digest, None if absent.
    Text files are hashed with CRLF normalised to LF so checkouts across platforms agree."""
    base = Path(root).resolve()
    path = base / portable(name)
    if path.resolve() != path:
        return None
    if path.is_dir():
        rows = [[file.relative_to(path).as_posix(), normalized_sha(file)]
                for file in sorted(path.rglob("*"))
                if file.is_file() and not file.is_symlink() and file.resolve() == file]
        return digest(rows)
    return normalized_sha(path) if path.is_file() and not path.is_symlink() else None


def read_paths(journal, step, results):
    """The sorted portable paths, beyond the node's own outputs, which the program looks at."""
    name = step.get("program")
    if name == "profile":
        from . import addons
        found = addons.PROFILE.reads(document(journal, results, "project_profile"))
    elif name in ("failing_run", "passing_run"):
        found = [document(journal, results, results[0]["role"])["log"]["path"]]
    elif name == "freeze_tests":
        found = [row["path"] for row in document(journal, results, "locked_tests")["tests"]]
    else:
        return []
    return sorted(set(map(portable, found)))


def reads(journal, step, results):
    """The files, beyond the node's own outputs, which the program looked at. They are stored
    with their digests so that a change makes the node outdated instead of the record unreadable."""
    return [dict(path=path, sha256=fingerprint(journal.root, path))
            for path in read_paths(journal, step, results)]


def run_program(journal, step, task, results):
    """The count the program checked and what it read, or None for a node without one."""
    name = step.get("program")
    if name is None:
        return None
    return dict(program=name, counted=REGISTRY[name](journal, task, results),
                reads=reads(journal, step, results))
