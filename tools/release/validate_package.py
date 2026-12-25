#!/usr/bin/env python3
"""Reject restricted entries and undiscoverable binary runtime layouts."""

from __future__ import annotations

import argparse
from contextlib import contextmanager
import json
import ntpath
import re
import stat
import tarfile
import zipfile
from pathlib import Path, PurePosixPath


FORBIDDEN = re.compile(
    r"(?:^|/)(?:\.banso|assets/audio|res/audio|vendor/steamworks|worlds/saves)(?:/|$)|"
    r"\.(?:aac|flac|m4a|mp3|ogg|opus|wav|wma)$",
    re.IGNORECASE,
)
AUDIO_TREES = re.compile(r"(?:^|/)(?:\.banso|assets/audio|res/audio|vendor/steamworks|worlds/saves)(?:/|$)",
                         re.IGNORECASE)
AUDIO_FILE = re.compile(r"\.(?:aac|flac|m4a|mp3|ogg|opus|wav|wma)$", re.IGNORECASE)
# The one place recordings may ship: the installed sounds pack (CC0 and public domain, pinned
# by hash in config/game-asset-packs.json), directly under the archive root or under one
# leading package directory. Audio anywhere else stays refused.
SOUNDS_PACK_AUDIO = re.compile(
    r"^(?:(?!game-assets/)[^/]+/)?game-assets/sounds/[0-9A-Za-z.-]+/(?:[^/]+/)*[^/]+$",
    re.IGNORECASE,
)
REFERENCES_SEGMENT = re.compile(r"(?:^|/)references(?:/|$)", re.IGNORECASE)
# The only tree allowed to contain a `references` segment: the shader scene
# fixtures, directly under the archive root or under one leading package
# directory (the `git archive --prefix` layout of source archives).
SHADER_FIXTURE_REFERENCES = re.compile(
    r"^(?:(?!references/)[^/]+/)?test/rendering/shader_scenes/references(?=/|$)",
    re.IGNORECASE,
)


def is_forbidden(name: str) -> bool:
    name = name.replace("\\", "/")
    if FORBIDDEN.search(name) is not None:
        # Recordings are allowed inside the sounds pack only, never in a banned tree.
        if (AUDIO_TREES.search(name) is not None or AUDIO_FILE.search(name) is None
                or SOUNDS_PACK_AUDIO.match(name) is None or ".." in name.split("/")):
            return True
    fixture = SHADER_FIXTURE_REFERENCES.match(name)
    # Inside the allowed fixture tree, a further `references` segment is still banned.
    scanned = name[fixture.end():] if fixture else name
    return REFERENCES_SEGMENT.search(scanned) is not None


@contextmanager
def open_archive(path: Path):
    # Keep metadata and the bounded manifest read on the same open archive handle.
    with path.open("rb") as stream:
        if zipfile.is_zipfile(stream):
            with zipfile.ZipFile(stream) as archive:
                yield archive
        else:
            stream.seek(0)
            try:
                with tarfile.open(fileobj=stream) as archive:
                    yield archive
            except tarfile.ReadError as error:
                raise ValueError(f"unsupported archive: {path}") from error


def archive_entries(archive) -> list[tuple[str, str]]:
    if isinstance(archive, zipfile.ZipFile):
        result = []
        for member in archive.infolist():
            # ZipInfo replaces os.sep in .filename when it reads an archive on
            # Windows; orig_filename keeps the archive's own spelling, so a
            # hostile backslash name is judged as written on every host.
            name = member.orig_filename
            kind = stat.S_IFMT(member.external_attr >> 16)
            directory = name.replace("\\", "/").endswith("/")
            if directory:
                entry_kind = "dir" if kind in (0, stat.S_IFDIR) else "other"
            else:
                entry_kind = "file" if kind in (0, stat.S_IFREG) else "other"
            result.append((name, entry_kind))
        return result
    return [(member.name, "file" if member.isfile() else
             "dir" if member.isdir() else "other") for member in archive]


def entries(path: Path) -> list[tuple[str, str]]:
    with open_archive(path) as archive:
        return archive_entries(archive)


def names(path: Path) -> list[str]:
    return [name for name, _ in entries(path)]


WILDLIFE_TABLE = "data/common/creatures/presentation.json"
# Without its founder list a new world has no persistent animals.
WILDLIFE_POPULATION = "data/common/sim/distant_policy.json"


def runtime_sentinels() -> tuple[str, ...]:
    """Read discovery's paths and refuse drift between automatic and explicit roots."""
    source = (Path(__file__).resolve().parents[2] /
              "src/luminumbra_client/app/RuntimeRoot.cpp").read_text(encoding="utf-8")
    function = re.search(r"bool HasRuntimeAssets\([^\n]+\) \{(.*?)\n\}", source, re.DOTALL)
    paths = tuple(re.findall(r'path / "([^"\n]*)"', function[1])) if function else ()
    explicit = re.search(r'for \(const char\* sentinel : \{(.*?)\}\)', source, re.DOTALL)
    overrides = tuple(re.findall(r'"([^"\n]*)"', explicit[1])) if explicit else ()
    if (not paths or paths != overrides or
            any(not path or relative_path(path) in (None, PurePosixPath(".")) for path in paths)):
        raise ValueError("cannot read runtime-root sentinels from RuntimeRoot.cpp")
    return paths


def wildlife_model_paths() -> tuple[str, ...]:
    """Read the model files the client loads for animals from its own table."""
    data = Path(__file__).resolve().parents[2]
    table = json.loads((data / WILDLIFE_TABLE).read_text(encoding="utf-8"))
    kinds = {path.stem for path in (data / "data/common/creatures/species").glob("*.json")}
    models, species = table.get("models"), table.get("species")
    if not isinstance(models, dict) or not models or not isinstance(species, dict):
        raise ValueError(f"{WILDLIFE_TABLE}: needs 'models' and 'species'")
    for name in sorted(kinds ^ species.keys()):
        problem = "has no entry" if name in kinds else "is not a registered species"
        raise ValueError(f"{WILDLIFE_TABLE}: species '{name}' {problem}")
    for name, row in species.items():
        if row.get("model") not in models:
            raise ValueError(f"{WILDLIFE_TABLE}: species '{name}' names an unknown model")
        if row.get("coat") not in ("fur", "feathers", "none"):
            raise ValueError(f"{WILDLIFE_TABLE}: species '{name}' names no coat")
    paths = [WILDLIFE_TABLE, WILDLIFE_POPULATION]
    for name, row in models.items():
        for key in ("mesh", "idle_clip", "walk_clip", "albedo", "normal", "orm", "gait"):
            path = row.get(key)
            if key == "orm" and path is None:
                continue  # optional: without it the surface is plain
            if (not isinstance(path, str) or not path.startswith("data/") or
                    relative_path(path) is None):
                raise ValueError(f"{WILDLIFE_TABLE}: model '{name}' has no usable '{key}'")
            paths.append(path)
    return tuple(paths)


def relative_path(name: str) -> PurePosixPath | None:
    portable = name.replace("\\", "/")
    if ntpath.splitdrive(portable)[0] or portable.startswith("/") or ".." in portable.split("/"):
        return None
    return PurePosixPath(portable)


def manifest_paths(archive, member, release: bool = False) -> list[PurePosixPath]:
    # Only the manifest payload is read: at most 1 MiB, matching acquire.py.
    limit = 1024 * 1024
    if isinstance(archive, zipfile.ZipFile):
        size = member.file_size
    else:
        size = member.size
    if not 0 < size <= limit:
        raise ValueError("asset manifest must be nonempty and at most 1 MiB")
    stream = archive.open(member) if isinstance(archive, zipfile.ZipFile) else archive.extractfile(member)
    with stream:
        payload = stream.read(limit + 1)
    if len(payload) != size:
        raise ValueError("asset manifest size mismatch")
    manifest = json.loads(payload.decode("utf-8"))
    if (not isinstance(manifest, dict) or
            manifest.get("schema") != "luminumbra.game.asset-packs.v1" or
            not isinstance(manifest.get("packs"), dict)):
        raise ValueError("unsupported game asset manifest")

    def asset_path(value) -> PurePosixPath:
        path = relative_path(value) if isinstance(value, str) else None
        if (path is None or path == PurePosixPath(".") or path.as_posix() != value or
                ":" in value or "\x00" in value):
            raise ValueError("invalid game asset path")
        return path

    paths = []
    for pack_name, pack in manifest["packs"].items():
        if not isinstance(pack, dict) or not isinstance(pack.get("required"), bool):
            raise ValueError(f"pack {pack_name} must set required to true or false")
        if not isinstance(pack.get("release", False), bool):
            raise ValueError(f"pack {pack_name} must set release to true or false")
        # A release package also carries the packs marked "release": the game runs without
        # them, a shipped build does not.
        if not pack["required"] and not (release and pack.get("release", False)):
            continue
        if not isinstance(pack.get("files"), list) or not pack["files"]:
            raise ValueError(f"invalid files in required pack {pack_name}")
        directory = asset_path(pack.get("install_dir"))
        for item in pack["files"]:
            if not isinstance(item, dict):
                raise ValueError(f"invalid file in required pack {pack_name}")
            paths.append(directory / asset_path(item.get("path")))
    if not paths:
        raise ValueError("asset manifest has no required packs")
    return paths


def runtime_layout_errors(members: list[tuple[str, str]], archive,
                          release: bool = False) -> list[str]:
    # Work is bounded by archive metadata: one index, then executable depth times
    # sentinel count and path depth. Manifest work is bounded by its 1 MiB size;
    # no other member payloads, extraction, execution or host filesystem lookups.
    indexed: dict[PurePosixPath, str] = {}
    windows_indexed: dict[PurePosixPath, str] = {}
    executables = []
    original_names = {}
    windows_original_names = {}
    for name, kind in members:
        path = relative_path(name)
        if path is not None:
            original_names[path] = name
            windows_original_names[PurePosixPath(path.as_posix().lower())] = name
            indexed[path] = kind if path not in indexed else "other"
            windows_path = PurePosixPath(path.as_posix().lower())
            windows_indexed[windows_path] = kind if windows_path not in windows_indexed else "other"
        if PurePosixPath(name.replace("\\", "/")).name.lower() in (
                "luminumbra_client_app", "luminumbra_server_app",
                "luminumbra_client_app.exe", "luminumbra_server_app.exe"):
            executables.append((name, path))
    if not executables:
        return []  # Source archives have no packaged applications.
    sentinels = runtime_sentinels()
    # Policy uses archive spellings, while payload reads retain member identity.
    # ZipInfo.filename (and NameToInfo) can differ from orig_filename on Windows.
    # One metadata index keeps each later lookup O(1) for both archive formats.
    archive_members = ({member.orig_filename: member for member in archive.infolist()}
                       if isinstance(archive, zipfile.ZipFile) else
                       {member.name: member for member in archive.getmembers()}) if archive else {}

    def regular_file(path: PurePosixPath, windows: bool) -> bool:
        selected = windows_indexed if windows else indexed
        lookup = PurePosixPath(path.as_posix().lower()) if windows else path
        return selected.get(lookup) == "file" and all(
            selected.get(parent, "dir") == "dir" for parent in lookup.parents)

    errors = []
    checked_roots = set()
    for name, executable in executables:
        windows = name.lower().endswith(".exe")
        roots = [root for root in executable.parents
                 if all(regular_file(root / sentinel, windows) for sentinel in sentinels)] if executable else []
        if executable is None or not regular_file(executable, windows) or not roots:
            errors.append(f"{name}: no packaged runtime root containing " + ", ".join(sentinels))
            continue
        # Runtime discovery uses the nearest ancestor with the sentinels.
        root = roots[0]
        key = (root.as_posix().lower() if windows else root.as_posix(), windows)
        if key in checked_roots:
            continue
        checked_roots.add(key)
        required = [PurePosixPath("config/game-asset-packs.json"),
                    PurePosixPath("tools/assets/acquire.py"),
                    *map(PurePosixPath, wildlife_model_paths())]
        manifest = root / required[0]
        if regular_file(manifest, windows):
            lookup = PurePosixPath(manifest.as_posix().lower()) if windows else manifest
            try:
                names_index = windows_original_names if windows else original_names
                required.extend(manifest_paths(archive, archive_members[names_index[lookup]],
                                               release))
            except (OSError, EOFError, ValueError, KeyError, TypeError, RuntimeError, RecursionError,
                    tarfile.TarError, zipfile.BadZipFile) as error:
                errors.append(f"{manifest}: invalid packaged asset manifest: {error}")
        for relative in required:
            path = root / relative
            if not regular_file(path, windows):
                errors.append(f"{path}: missing or non-regular required package member")
    return errors


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("archives", type=Path, nargs="+")
    parser.add_argument("--release", action="store_true",
                        help="Also require the packs marked \"release\" (sounds); "
                             "the release workflows pass this")
    args = parser.parse_args()
    failed = False
    for archive in args.archives:
        with open_archive(archive) as opened:
            members = archive_entries(opened)
            # ZIP consumers truncate at NUL; refuse before layout checks or payload reads.
            layout_errors = [f"NUL in package entry: {name!r}"
                             for name, _ in members if "\x00" in name]
            if not layout_errors:
                layout_errors = runtime_layout_errors(members, opened, args.release)
        offenders = [name for name, _ in members if is_forbidden(name)]
        if offenders:
            failed = True
            for name in offenders:
                print(f"{archive}: forbidden package entry: {name}")
        for error in layout_errors:
            failed = True
            print(f"{archive}: {error}")
    if not failed:
        print("release package validation: PASS")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
