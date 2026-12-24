#!/usr/bin/env python3
"""Stage the pinned Steam Audio release and SADIE II filters for a build (#2433).

Reads vendor/audio-dependencies.json, checks each archive's size and sha256, then
copies only the recorded files, checking each one. Nothing is downloaded unless
--fetch is given; archives already in --archives are used as they are.
Configure with -DLUMINUMBRA_STEAM_AUDIO_ROOT=<output>.
"""

import argparse
import hashlib
import json
import os
import pathlib
import shutil
import sys
import tempfile
import urllib.request
import zipfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
PLATFORMS = ("linux-x64", "windows-x64")


class StageError(ValueError):
    pass


def sha256(path):
    value = hashlib.sha256()
    with path.open("rb") as stream:
        while block := stream.read(1 << 20):
            value.update(block)
    return value.hexdigest()


def releases(record):
    return [e for e in record["libraries"] + record["data"] if e.get("obtained") == "release"]


def archive_name(entry):
    return f"{entry['name'].lower().replace(' ', '-')}-{entry['version']}.zip"


def verify_archive(path, entry):
    archive = entry["archive"]
    if not path.is_file():
        raise StageError(f"{path} is missing; download {archive['url']} or pass --fetch")
    if path.stat().st_size != archive["bytes"] or sha256(path) != archive["sha256"]:
        raise StageError(f"{path} does not match the recorded size and sha256")


def fetch(path, entry):
    """Download to a temporary name, so a broken transfer never looks complete."""
    path.parent.mkdir(parents=True, exist_ok=True)
    partial = path.with_name(path.name + ".partial")
    limit = entry["archive"]["bytes"]
    try:
        with urllib.request.urlopen(entry["archive"]["url"], timeout=120) as source, \
                partial.open("wb") as target:
            size = 0
            while block := source.read(1 << 20):
                size += len(block)
                if size > limit:
                    raise StageError(f"{entry['name']}: the download is larger than recorded")
                target.write(block)
        verify_archive(partial, entry)
        partial.replace(path)
    finally:
        partial.unlink(missing_ok=True)


def stage(root, archives, output, platform, allow_fetch=False):
    record = json.loads((root / "vendor/audio-dependencies.json").read_text(encoding="utf-8"))
    if output.exists():
        raise StageError(f"{output} already exists")
    output.parent.mkdir(parents=True, exist_ok=True)
    work = pathlib.Path(tempfile.mkdtemp(prefix=output.name + ".", dir=output.parent))
    try:
        for entry in releases(record):
            path = archives / archive_name(entry)
            if allow_fetch and not path.is_file():
                fetch(path, entry)
            verify_archive(path, entry)
            files = {**entry["platforms"].get("any", {}), **entry["platforms"].get(platform, {})}
            with zipfile.ZipFile(path) as archive:
                for name, item in files.items():
                    target = work / name
                    target.parent.mkdir(parents=True, exist_ok=True)
                    with archive.open(item["member"]) as source, target.open("wb") as out:
                        shutil.copyfileobj(source, out)
                    if sha256(target) != item["sha256"]:
                        raise StageError(f"{name} does not match its recorded sha256")
            for notice in entry["notices"]:
                source = root / notice
                folder = work / "notices"
                folder.mkdir(exist_ok=True)
                name = "STEAM_AUDIO_LICENSE.md" if source.name == "LICENSE.md" else source.name
                shutil.copyfile(source, folder / name)
        os.chmod(work, 0o755)
        work.rename(output)
    finally:
        shutil.rmtree(work, ignore_errors=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--archives", type=pathlib.Path, required=True,
                        help="directory holding the release archives")
    parser.add_argument("--output", type=pathlib.Path, required=True)
    parser.add_argument("--platform", choices=PLATFORMS,
                        default="windows-x64" if os.name == "nt" else "linux-x64")
    parser.add_argument("--fetch", action="store_true", help="download missing archives")
    args = parser.parse_args()
    try:
        stage(ROOT, args.archives.absolute(), args.output.absolute(), args.platform, args.fetch)
    except (OSError, KeyError, ValueError, zipfile.BadZipFile) as error:
        print(f"stage steam audio: {error}", file=sys.stderr)
        return 1
    print(f"staged {args.platform} at {args.output}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
