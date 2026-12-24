#!/usr/bin/env python3
"""Check the audio dependency record: versions, content hashes and licences (#2433)."""

import argparse
import hashlib
import json
import pathlib
import re
import sys

RECORD = "vendor/audio-dependencies.json"
SCHEMA = "luminumbra.audio_dependencies.v1"
CODE_LICENCES = {"Apache-2.0", "BSD-2-Clause", "BSD-3-Clause", "MIT", "MIT-0", "Unlicense", "Zlib"}
# Audio data is CC0 or US National Park Service work. SADIE II is the one exception.
DATA_LICENCES = {"CC0-1.0", "LicenseRef-US-NPS"}
DATA_EXCEPTIONS = {"SADIE II": "Apache-2.0"}
DATA_SUFFIXES = {".sofa"}
FIELDS = ("name", "role", "version", "commit", "source", "spdx", "redistribution")


def digest(path):
    """Hash text independently of the checkout's line endings."""
    data = path.read_bytes()
    if b"\0" not in data:
        data = data.replace(b"\r\n", b"\n")
    return hashlib.sha256(data).hexdigest()


def read(path):
    return path.read_text(encoding="utf-8") if path.is_file() else ""


def check_vendored(root, library, problem):
    directory = root / library.get("path", "")
    if not library.get("path") or not directory.is_dir():
        problem("vendored directory is missing")
        return
    recorded = library.get("files", {})
    present = {p.relative_to(root).as_posix() for p in directory.rglob("*") if p.is_file()}
    for name in sorted(present - set(recorded)):
        problem(f"{name} is not in the record")
    for name, expected in sorted(recorded.items()):
        if name not in present:
            problem(f"{name} is recorded but missing")
        elif digest(root / name) != expected:
            problem(f"{name} does not match its recorded sha256")
    for notice in library.get("notices") or [None]:
        if notice not in present:
            problem("a vendored library needs its licence text in its directory")


def check_fetched(root, library, problem):
    name = library.get("name", "")
    key = name.lower()
    declared = re.search(
        rf"FetchContent_Declare\(\s*{re.escape(key)}\s[^)]*?GIT_TAG\s+([^\s)]+)",
        read(root / "vendor/CMakeLists.txt"))
    if not declared or declared[1] != library.get("version"):
        problem("version does not match GIT_TAG in vendor/CMakeLists.txt")
    lock = read(root / "tools/ci/deps-lock.json")
    revision = json.loads(lock)["dependencies"].get(key, {}).get("revision") if lock else None
    if revision != library.get("version"):
        problem("version does not match tools/ci/deps-lock.json")
    pinned = re.search(rf"^{re.escape(key)}=([0-9a-f]{{40}})$",
                       read(root / "tools/ci/image/git.lock"), re.MULTILINE)
    if not pinned or pinned[1] != library.get("commit"):
        problem("commit does not match tools/ci/image/git.lock")


def check_release(root, entry, problem):
    """A pinned download: nothing of it is in the tree except its notices."""
    archive = entry.get("archive", {})
    if not archive.get("url", "").startswith("https://"):
        problem("archive url must use https")
    if not isinstance(archive.get("bytes"), int) or archive["bytes"] <= 0:
        problem("archive size is missing")
    hashes = [archive.get("sha256")]
    platforms = entry.get("platforms", {})
    if not any(platforms.values()):
        problem("no files are recorded")
    for files in platforms.values():
        for name, item in files.items():
            hashes.append(item.get("sha256"))
            for path in (name, item.get("member", "")):
                parts = pathlib.PurePosixPath(path).parts
                if not parts or path.startswith("/") or ".." in parts or "\\" in path:
                    problem(f"unsafe path: {path or '<none>'}")
    if not all(re.fullmatch(r"[0-9a-f]{64}", value or "") for value in hashes):
        problem("every archive and file needs a sha256")
    if not entry.get("notices"):
        problem("a redistributed release needs its licence text")
    for notice in entry.get("notices", []):
        if not (root / notice).is_file():
            problem(f"{notice} is missing")
        elif digest(root / notice) != entry.get("notice_sha256", {}).get(notice):
            problem(f"{notice} does not match its recorded sha256")


def check(root):
    problems = []
    try:
        record = json.loads((root / RECORD).read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        return [f"{RECORD}: {error}"]
    if record.get("schema") != SCHEMA:
        return [f"{RECORD}: schema must be {SCHEMA}"]
    notices = read(root / "THIRD_PARTY_LICENSES.md").splitlines()

    for library in record.get("libraries", []):
        name = library.get("name", "<unnamed>")

        def problem(message, name=name):
            problems.append(f"{name}: {message}")

        for field in FIELDS:
            if not library.get(field):
                problem(f"{field} is missing")
        if not re.fullmatch(r"[0-9a-f]{40}", library.get("commit", "")):
            problem("commit must be a full 40-digit hash")
        refused = set(library.get("spdx", "").split(" OR ")) - CODE_LICENCES
        if refused:
            problem(f"licence is not allowed: {library.get('spdx') or '<none>'}")
        if not any(line.startswith("|") and f"[{name}]" in line for line in notices):
            problem("has no row in THIRD_PARTY_LICENSES.md")
        obtained = library.get("obtained")
        if obtained == "vendored":
            check_vendored(root, library, problem)
        elif obtained == "fetched":
            check_fetched(root, library, problem)
        elif obtained == "release":
            check_release(root, library, problem)
        else:
            problem("obtained must be vendored, fetched or release")

    recorded = set()
    for entry in record.get("data", []):
        name, path = entry.get("name", "<unnamed>"), entry.get("path", "")
        if path:
            recorded.add(path)
        licence = entry.get("spdx")
        if licence not in DATA_LICENCES and (licence is None or DATA_EXCEPTIONS.get(name) != licence):
            problems.append(f"{name}: data licence is not allowed: {licence or '<none>'}")
        if not entry.get("source"):
            problems.append(f"{name}: source is missing")
        if entry.get("obtained") == "release":
            check_release(root, entry, lambda message, name=name: problems.append(f"{name}: {message}"))
            if not any(line.startswith("|") and f"[{name}]" in line for line in notices):
                problems.append(f"{name}: THIRD_PARTY_LICENSES.md has no row for it")
        elif not path or not (root / path).is_file():
            problems.append(f"{name}: data file is missing")
        elif digest(root / path) != entry.get("sha256"):
            problems.append(f"{name}: {path} does not match its recorded sha256")
    for top in ("data", "vendor"):
        for path in sorted((root / top).rglob("*")):
            relative = path.relative_to(root).as_posix()
            if path.suffix.lower() in DATA_SUFFIXES and relative not in recorded:
                problems.append(f"{relative}: audio data is not in the record")
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repository", type=pathlib.Path, default=pathlib.Path("."))
    problems = check(parser.parse_args().repository.resolve())
    for line in problems:
        print(f"audio dependency: {line}", file=sys.stderr)
    if not problems:
        print("audio dependencies recorded")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
