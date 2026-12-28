#!/usr/bin/env python3
"""Re-encode a reviewed parts-library delivery into a new candidate ZIP."""

import argparse
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import parts_library as parts
from luminumbra_author.contracts import canonical, file_digest, parse_json
from validate_glb import report_for_path


def identity(path):
    return {"size": path.stat().st_size, "sha256": file_digest(path)}


def encode(kit, source, output, processor):
    """Keep the approved tree, pins and optional sound sidecar untouched."""
    parts.acquire.verify_install(source, kit.members)
    manifest = parse_json((source / parts.MANIFEST).read_bytes())
    plants = parts.plant_files(manifest, source, processor=processor)
    with tempfile.TemporaryDirectory(dir=output.parent) as work:
        stage = Path(work) / "candidate"
        for name in sorted(manifest["glbs"]):
            original, encoded = source / name, stage / name
            encoded.parent.mkdir(parents=True, exist_ok=True)
            if name in plants:
                # The plant reader consumes the original streams for both sway and growth.
                shutil.copyfile(original, encoded)
                continue
            # The sidecar binds the exact fragment mesh, including rest transforms.
            sidecar = name.removesuffix(".glb") + ".fracture.json"
            if sidecar in manifest.get("fracture_sidecars", {}):
                data = (source / sidecar).read_bytes()
                parts.asset_kit.check_fracture_bytes(
                    sidecar, data, manifest["fracture_sidecars"][sidecar], file_digest(original))
                shutil.copyfile(original, encoded)
                (stage / sidecar).write_bytes(data)
                continue
            profile = "morph" if name in kit.morphs else "kit"
            subprocess.run([processor, original, encoded, "--encode-kit"], check=True)
            report, status = report_for_path(encoded, profile=profile, processor=processor)
            if status:
                raise ValueError(f"{name}: {report['findings']}")
            # A material or geometry failure after rounding must stop publication.
            with tempfile.TemporaryDirectory(dir=work) as scratch:
                compiled = Path(scratch) / ("part.lmorph" if profile == "morph" else "part.lmesh")
                subprocess.run([processor, encoded, compiled, "--kit"], check=True,
                               stdout=subprocess.DEVNULL)
            manifest["glbs"][name] = file_digest(encoded)
        (stage / parts.MANIFEST).write_bytes(canonical(manifest) + b"\n")
        members = {name: identity(stage / name) for name in sorted(kit.members)}
        archive = Path(work) / "candidate.zip"
        parts.pack(stage, archive, compression=zipfile.ZIP_DEFLATED)
        result = identity(archive)
        if max(result["size"], sum(m["size"] for m in members.values())) > parts.acquire.MAX_PACK_BYTES:
            raise ValueError("candidate exceeds the parts-library size limit")
        # Check the real ZIP against its candidate pins before creating the output.
        parts.extract(archive, Path(work) / "readback", members)
        with archive.open("rb") as src, output.open("xb") as dest:
            shutil.copyfileobj(src, dest)
    return {"source": kit.name, "before_bytes": kit.archive["size"], "after_bytes": result["size"],
            "sha256": result["sha256"], "members": members}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bundle", help="versioned source key in the reviewed catalog")
    parser.add_argument("output", type=Path, help="new ZIP to review")
    parser.add_argument("--processor", type=Path, required=True)
    parser.add_argument("--library", type=Path, default=parts.LIBRARY)
    parser.add_argument("--archive", type=Path, help="local copy of the pinned source ZIP")
    parser.add_argument("--cache", type=Path, default=parts.ROOT / ".asset-cache")
    parser.add_argument("--offline", action="store_true")
    args = parser.parse_args()
    kit = parts.catalog(args.library)[args.bundle]
    with tempfile.TemporaryDirectory() as directory:
        source = parts.fetch(kit, Path(directory), args.cache, offline=args.offline,
                             archive=args.archive, processor=args.processor)
        report = encode(kit, source, args.output, args.processor)
    print(json.dumps(report, sort_keys=True, indent=2))


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, KeyError, TypeError, zipfile.BadZipFile, subprocess.CalledProcessError) as error:
        sys.exit(f"Kit encoding refused: {error}")
