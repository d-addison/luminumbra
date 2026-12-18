"""Reproduce the game repository handoff and offline archive from pre-split engine blobs."""

import argparse
import gzip
import io
import json
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))

import acquire

ROOT = Path(__file__).resolve().parents[2]
SOURCE = "fd114a78c413af07996812d2bc2bf1e69b1589c5"
PREFIX = "data/common/foliage/"


def archive_bytes(files):
    # Fixed tar metadata and stored gzip blocks avoid host/time/compressor tuning drift.
    raw = io.BytesIO()
    with tarfile.TarFile(fileobj=raw, mode="w", format=tarfile.USTAR_FORMAT) as output:
        for name, data in sorted(files.items()):
            info = tarfile.TarInfo(name)
            info.size = len(data)
            output.addfile(info, io.BytesIO(data))
    compressed = io.BytesIO()
    with gzip.GzipFile(fileobj=compressed, mode="wb", compresslevel=0, mtime=0) as output:
        output.write(raw.getvalue())
    return compressed.getvalue()


def stage(destination):
    pack = json.loads((ROOT / "config/game-asset-packs.json").read_bytes())["packs"]["foliage-profiles"]
    files = {}
    for name in acquire.validate_pack(pack):
        if not name.startswith(PREFIX):
            raise ValueError(f"Unexpected foliage path {name}")
        files[name] = subprocess.check_output(["git", "show", f"{SOURCE}:{name}"], cwd=ROOT)
    destination.mkdir(parents=True)
    archive = destination / pack["archive"]["url"].split("/")[-1]
    with io.BytesIO(archive_bytes(files)) as stream:
        acquire.copy_verified(stream, archive, pack["archive"])
    # Use the same complete member and expansion checks as an offline install.
    with tempfile.TemporaryDirectory() as temp:
        acquire.extract_verified(archive, Path(temp), pack, acquire.validate_pack(pack))
    game = destination / "luminumbra-game"
    content = game / "content/foliage"
    for name, data in files.items():
        path = content / name.removeprefix(PREFIX)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
    receipt = game / "assets/foliage/runtime-manifest.json"
    receipt.parent.mkdir(parents=True)
    receipt.write_text(json.dumps(pack, indent=2) + "\n", encoding="utf-8")
    validator = game / "tools/validators/foliage.py"
    validator.parent.mkdir(parents=True)
    validator.write_bytes(Path(__file__).with_name("foliage_validator.py").read_bytes())
    print(archive)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("destination", type=Path, help="A new directory outside tracked engine data")
    stage(parser.parse_args().destination)
