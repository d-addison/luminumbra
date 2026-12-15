#!/usr/bin/env python3
"""Build the extra horizon-smoke poses from the same seeded world as auto-create."""
import argparse
from pathlib import Path
import subprocess
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import station_discovery_contract as discovery
from far_ladder_oracle import MANIFEST_SCHEMA, validate_manifest

ROOT = HERE.parents[1]
PRESETS = ("default", "mountains", "archipelago", "cave_dense")
SEED = 424242
# Search window centre (metres, X then Z) for the default preset's mouth station.
# Surface sampling revision 4 seals each shaft under two metres of rock, so the
# thin-roof shaft cavities that revision 3 reported as mouths no longer exist.
# A portal still exists here on the revision 4 world; the same constant is
# pinned by StationDiscovery.DefaultPresetHasTheManifestMouth.
DEFAULT_MOUTH_ORIGIN_M = (672, -8756)


def queries(preset):
    # Search windows, not camera coordinates. The sparse portal catalogue has
    # positive controls here at the smoke seed. Every requested kind must land.
    def query(kind, radius, distance, x=0, z=0):
        return dict(kind=kind, radius_m=radius, view_distance_m=distance,
                    origin_mm=[x * 1000, z * 1000], y_range_m=[-128, 128], limit=1)

    yield query("horizon-16km", 1, 16384)
    yield query("deep-interior", 128, 256)
    if preset == "default":
        yield query("mouth", 128, 8, *DEFAULT_MOUTH_ORIGIN_M)
    if preset == "cave_dense":
        yield query("mouth", 256, 12)
        yield query("arch", 128, 8, -5600, 1200)


def discover(executable, preset, query):
    command = [executable, "--preset-json", ROOT / "worlds/atlas/presets" / (preset + ".json"),
               "--data-root", ROOT / "data", "--seed", str(SEED), "--kind", query["kind"],
               "--origin-mm", *map(str, query["origin_mm"]), "--radius-m", str(query["radius_m"]),
               "--y-range-m", *map(str, query["y_range_m"]),
               "--view-distance-m", str(query["view_distance_m"]), "--limit", str(query["limit"])]
    return discovery.loads(subprocess.check_output(command))


def build_manifest(preset, documents):
    requests = list(queries(preset))
    if len(documents) != len(requests):
        raise ValueError("incomplete discovery set")
    stations = []
    revision = inputs = None
    for query, document in zip(requests, documents):
        discovery.validate(document, expected_engine_revision=revision, expected_inputs_sha256=inputs)
        revision, inputs = document["engine_revision"], document["inputs_sha256"]
        if document["seed"] != SEED or document["query"] != query:
            raise ValueError("station discovery seed or query mismatch")
        if not document["candidates"]:
            raise ValueError(f"{preset} lacks required {query['kind']} station")
        candidate = document["candidates"][0]
        stations.append(dict(name=candidate["id"], kind=query["kind"], pose=candidate["pose"]))
    manifest = dict(schema=MANIFEST_SCHEMA, world_preset=preset, seed=SEED, stations=stations)
    validate_manifest(manifest)
    return manifest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--discovery", type=Path, required=True)
    parser.add_argument("--preset", choices=PRESETS, required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    try:
        documents = [discover(args.discovery, args.preset, q) for q in queries(args.preset)]
        manifest = build_manifest(args.preset, documents)
        args.out.parent.mkdir(parents=True, exist_ok=True)
        # Retain the queries, candidate anchors and input hashes alongside the capture.
        args.out.with_suffix(".discovery.json").write_bytes(discovery.canonical(documents))
        args.out.write_bytes(discovery.canonical(manifest))
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"station manifest refused: {error}\n")


if __name__ == "__main__":
    main()
