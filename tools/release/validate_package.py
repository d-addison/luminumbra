#!/usr/bin/env python3
"""Reject restricted entries and undiscoverable binary runtime layouts."""

from __future__ import annotations

import argparse
import ntpath
import re
import stat
import tarfile
import zipfile
from pathlib import Path, PurePosixPath


FORBIDDEN = re.compile(
    r"^(?:[^/]+/)?references(?:/|$)|"
    r"(?:^|/)(?:\.banso|assets/audio|res/audio|vendor/steamworks)(?:/|$)|"
    r"\.(?:aac|flac|m4a|mp3|ogg|opus|wav|wma)$",
    re.IGNORECASE,
)


def is_forbidden(name: str) -> bool:
    return FORBIDDEN.search(name.replace("\\", "/")) is not None


def entries(path: Path) -> list[tuple[str, str]]:
    # Inspect metadata only, through one open archive handle; never extract or run it.
    with path.open("rb") as stream:
        if zipfile.is_zipfile(stream):
            with zipfile.ZipFile(stream) as archive:
                result = []
                for member in archive.infolist():
                    kind = stat.S_IFMT(member.external_attr >> 16)
                    directory = member.filename.replace("\\", "/").endswith("/")
                    if directory:
                        entry_kind = "dir" if kind in (0, stat.S_IFDIR) else "other"
                    else:
                        entry_kind = "file" if kind in (0, stat.S_IFREG) else "other"
                    result.append((member.filename, entry_kind))
                return result
        stream.seek(0)
        try:
            with tarfile.open(fileobj=stream) as archive:
                return [(member.name, "file" if member.isfile() else
                         "dir" if member.isdir() else "other") for member in archive]
        except tarfile.ReadError as error:
            raise ValueError(f"unsupported archive: {path}") from error


def names(path: Path) -> list[str]:
    return [name for name, _ in entries(path)]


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


def relative_path(name: str) -> PurePosixPath | None:
    portable = name.replace("\\", "/")
    if ntpath.splitdrive(portable)[0] or portable.startswith("/") or ".." in portable.split("/"):
        return None
    return PurePosixPath(portable)


def runtime_layout_errors(members: list[tuple[str, str]]) -> list[str]:
    # Work is bounded by archive metadata: one index, then executable depth times
    # sentinel count and path depth. No member payloads or host filesystem lookups.
    indexed: dict[PurePosixPath, str] = {}
    windows_indexed: dict[PurePosixPath, str] = {}
    executables = []
    for name, kind in members:
        path = relative_path(name)
        if path is not None:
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

    def regular_file(path: PurePosixPath, windows: bool) -> bool:
        selected = windows_indexed if windows else indexed
        lookup = PurePosixPath(path.as_posix().lower()) if windows else path
        return selected.get(lookup) == "file" and all(
            selected.get(parent, "dir") == "dir" for parent in lookup.parents)

    errors = []
    for name, executable in executables:
        windows = name.lower().endswith(".exe")
        if executable is None or not regular_file(executable, windows) or not any(
                all(regular_file(root / sentinel, windows) for sentinel in sentinels)
                for root in executable.parents):
            errors.append(f"{name}: no packaged runtime root containing " + ", ".join(sentinels))
    return errors


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("archives", type=Path, nargs="+")
    args = parser.parse_args()
    failed = False
    for archive in args.archives:
        members = entries(archive)
        offenders = [name for name, _ in members if is_forbidden(name)]
        if offenders:
            failed = True
            for name in offenders:
                print(f"{archive}: forbidden package entry: {name}")
        for error in runtime_layout_errors(members):
            failed = True
            print(f"{archive}: {error}")
    if not failed:
        print("release package validation: PASS")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
