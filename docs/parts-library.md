# Atlas parts library

The Blender producer's kits, part libraries and lore are game content. They
belong to [luminumbra-game](https://github.com/d-addison/luminumbra-game), a
prop kit that covers every game asset, and ship as its versioned releases. The
engine keeps only this admission, fetch and verification tooling, the synthetic
`atlas-fixture-v1` kit and the reviewed pins, so it builds and runs with game
content absent ([boundary](engine-game-boundary.md)). Kits cross as exported
manifests and GLBs only; the generator stays with the private producer.
Published kits use the MIT licence. The [content plan](plans/world-content-layers.md)
defines the Atlas join and exporter qualification. Admission is a build and
test operation with no startup, simulation or save dependency.

## Stored inputs

Each version has a distinct key such as `atlas-v1.0.0`. Its manifest still
uses `kit_id` of `atlas` to match `data/common/atlas_content.json`.

| Path | Reviewed contents |
| --- | --- |
| `parts-library/manifests/<key>.json` | Exact LF bytes of the closed `luminumbra.asset_kit.v1` manifest |
| `parts-library/bundles.json` | Per-key luminumbra-game release URL ending in `/releases/download/parts-<key>/<key>.zip`, byte size and SHA-256 |
| `parts-library/pins.json` | Independent `world_content_sha256` and a `members` map of relative names to byte sizes and SHA-256 values |

A ZIP contains only `manifest.json` and its GLBs, including nested producer
paths. Omit directory entries. Both the ZIP and the sum of member sizes must
fit the existing 512 MiB asset limit. Keep payloads out of Git and Git LFS.
The unpublished `atlas-fixture-v1` uses the same URL convention on the
engine repository; `parts_library.py` refuses any other host for either kind.
Its local source is generated from `test/fixtures/world_content/` without
network access.

## Fetch and test

From the checkout with a configured release tree, run

```sh
python3 -B tools/assets/parts_library.py fetch atlas-fixture-v1
python3 -B tools/assets/parts_library.py fetch atlas-fixture-v1 --offline
cmake --build --preset release --target world_content_kit_test --parallel 2
ctest --preset release -R '^WorldContentKit' --no-tests=error --output-on-failure
```

Omit the key to fetch every pinned kit. The tool checks `--cache` (default
`.asset-cache/`) for `<sha256>.zip`, then the read-only
`$LUMINUMBRA_DEPS_CACHE/parts-library/` if configured. A miss with `--offline`
fails unless an explicit `--archive` supplies the ZIP. Each hit is verified.
Extraction stages under `--root` (default `build/parts-library/`) and publishes
`<key>/<sha256>/` only after the exact inventory and hashes pass.

CTest runs the bundle controls and admits every kit. It validates each distinct
GLB with `tools/blender/validate_glb.py`, calls `LoadWorldContentKit` with the
shipping Atlas table, bindings and reviewed pin, then reads back the mesh and
any clips produced by `asset_processor`. No Blender installation is required.

## Publish a production version

1. Qualify the producer profile under #2246. Review the Atlas surface and
   scatter joins, sound IDs, LOD paths and individual byte hashes. Published
   parts use the repository's MIT licence (owner decision, 2026-12-15). Each
   part's producer record must name MIT and list any third-party input; a part
   with an input that MIT cannot cover is not published. Keep licence fields
   outside the closed v1 schema.
2. Stage exactly `manifest.json` and the GLBs in `build/producer/`. Use a new
   key for each delivery. From the repository root, package the bytes and
   copy the reviewed manifest.

   ```sh
   key=atlas-v1.0.0
   tool=tools/assets/parts_library.py
   python3 -B "$tool" pack build/producer "build/$key.zip"
   cp build/producer/manifest.json "parts-library/manifests/$key.json"
   ```

3. Follow the fixture entries. In `bundles.json` substitute the key in both
   URL positions and record the ZIP size and SHA-256 printed by `pack`.
   In `pins.json` transcribe the independently reviewed member measurements
   and world content digest. The latter covers compact key-sorted UTF-8 JSON
   of `[atlas.schema, ordered_rows, bindings, approved_manifest]` with rows
   `[id, name, surface, vegetation.scatter]` in file order. Never take expected
   pins from the incoming manifest, failure output or CI. Admit the exact ZIP
   locally, even if the cache already holds a copy.

   ```sh
   python3 -B "$tool" admit "$key" --offline --archive "build/$key.zip" \
     --checker build/release/bin/world_content_kit_test \
     --processor build/release/bin/asset_processor
   ```

4. The orchestrator sets `revision` to the approved luminumbra-game commit
   SHA and puts the licence and attribution in `build/release-notes.md`.
   Publish the tested bytes as a luminumbra-game release, check the public
   download with an empty cache, then land the three reviewed metadata changes
   in this repository together.

   ```sh
   gh release create "parts-$key" "build/$key.zip" -R d-addison/luminumbra-game \
     --target "$revision" \
     --latest=false --title "$key" --notes-file build/release-notes.md
   check=$(mktemp -d build/check.XXXXXX)
   LUMINUMBRA_DEPS_CACHE= python3 -B "$tool" fetch "$key" --cache "$check" --root "$check/tree"
   ctest --preset release -R '^WorldContentKit' --no-tests=error --output-on-failure
   ```

Retain earlier releases and their matching metadata for rollback. Never
overwrite a published asset or refresh pins automatically.
