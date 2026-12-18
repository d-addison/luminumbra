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
| `parts-library/manifests/<key>.sound.json` | Optional producer bindings with a separate `part_sound` byte size and SHA-256 in `parts-library/pins.json` |
| `parts-library/bundles.json` | Per-key luminumbra-game release URL ending in `/releases/download/parts-<key>/<key>.zip`, byte size and SHA-256 |
| `parts-library/pins.json` | Independent `world_content_sha256` and a `members` map of relative names to byte sizes and SHA-256 values |

A ZIP contains only `manifest.json` and its GLBs, including nested producer
paths. Omit directory entries. Both the ZIP and the sum of member sizes must
fit the existing 512 MiB asset limit. Keep payloads out of Git and Git LFS.
The unpublished `atlas-fixture-v1` uses the same URL convention on the
engine repository; `parts_library.py` refuses any other host for either kind.
Its local source is generated from `test/fixtures/world_content/` without
network access.

## Part sounds

Keep the sound file beside the reviewed manifest, outside the ZIP and the
world content digest. A key without sound metadata omits both the file and
its pin. The `luminumbra.part_sound.v1` schema in
`docs/schemas/part-sound.v1.schema.json` uses the kit's `kit_id` and integer
material and acoustic versions. Both versions are currently 1. Supply one
binding per kit `sound_id`, shared across the part's visual levels. Surfaces
use `contact` and scatter uses `rustle`. The `event` must name a spatial event
with recording metadata in `data/audio/sfx_main.bank.json`. Several sound IDs
can share one event. The fixture uses existing footsteps and forest ambience
as stand-ins. Missing optional recordings leave the site silent.

After admission, callers pass the resolved binding, a stable site ID, visual
level, position and dynamic wetness to `IAudioManager::PlayPart`. A live site
keeps its handle and playback cursor across levels. Wetness damps gain
independently of optical roughness. Rustles loop on the ambient bus and
receive the current biome and weather response. Stop the handle when the
site leaves. Spatial playback admits up to 1,024 logical sources and connects
up to 64 to the stereo mix. Contacts, footsteps, warnings and events take
priority, then lower site IDs win ties. Other spatial calls use their handle
as the ID. A displaced loop can resume when capacity returns.

## Living plant variants

The pinned `atlas-fixture-v1` shares `near.glb` and `far.glb` across scatter
parts. Both describe distance levels. Blender still needs to supply **18
silhouettes**, one grazed, one recovering and one healthy variant for each
of the six species below. Keep the root fixed across bands and preserve a
visible harvest cue on mature plants even when fully grazed. Reuse a single
patch rustle across bands and distance levels.

| Species | Fixture tint and rustle source |
| --- | --- |
| `frostberry` | `heath` |
| `maize` | `reed` |
| `moonpetal` | `flower` |
| `oak` | `fern` |
| `sungourd` | `scrub` |
| `wheat` | `tuft` |

The client uses procedural stand-ins from `plant_visual` in the selected
`scatter_set.json`. The [optional foliage pack](@ref optional-foliage-profiles)
supplies authored mappings. The engine palette maps two synthetic species. Each
`luminumbra.plant_visual.v1` row names a species and a cover profile.
Its three scale factors apply to the plant's current growth stage. Standing
biomass below 25% selects grazed, 25% to below 75% selects recovering, and
75% or more selects healthy. Set `plant_visual.enabled` to `false` before
world entry to compare against the original stage alone. Plants without
grazing state always use their original stage. The renderer reconstructs
the band from saved biomass where persistent plant identities are enabled.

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
GLB against the [kit GLB profile](@ref prop-kit-glb-profiles) with
`tools/blender/validate_glb.py --profile kit`, calls `LoadWorldContentKit` with the
shipping Atlas table, bindings and reviewed pin, then reads back the mesh and
any clips produced by `asset_processor` with `--kit`. No Blender installation is required.
For each pinned sound file, the checker joins the candidate to the shipping
bank and runs `PartAudio.*` against those bindings. The suite uses temporary
mono PCM and the null device at 48 kHz with 480 frames per callback. It
checks both ears on the first mix, LOD continuity, wetness, biome response,
overload in both submission orders, complete allocation-free callbacks,
missing clips and replay hashes with playback disabled.

## Canopy qualification {#parts-canopy}

A tree uses a separate `luminumbra.canopy.v1` document and a reviewed SHA-256
of its exact bytes. The example is `test/fixtures/world_content/canopy.json`.
Keep this extension outside the closed kit ZIP. The content owner supplies
the pin, the admitted Atlas kit and its sound table to `Canopy::Compile`,
then passes the result to `RenderPipeline::set_canopy` before startup.
A binding covers one species and replaces geometry under the existing trunk,
branches and leaves placement and material keys. The default tree pack stays
active until a replacement is supplied.

For each delivery the producer supplies the following inputs.

- Provide leaf-preserving GLBs for each role at levels 0 through 2 with
  common coordinates, root at local Y zero, compatible UVs, opacity and
  materials, and the corresponding proxy geometry. Validate the GLBs under
  the static profile and process each into `<role stem>_<level>.lmesh`.
  Record full-tree triangle counts and maximum deviation in metres.
  The mesh digest covers each role's vertex bytes followed by its 32-bit
  indices in trunk, branches, leaves order. Lum measures the indices again.
  The caps are 12,000, 6,000 and 2,000 triangles, followed by a single quad.
- Supply switch distances in metres, wind strength and a displacement
  bound. At 1080 rows and a 60° vertical field of view, multiply deviation
  by 540 times the square root of three and divide by switch distance.
  Allow at most two pixels, including the wind bound at the static quad.
- Supply `views.alpha` and its digest. Pack one unsigned byte per texel,
  lower-left row first, at the specified square grid and tile resolution.
  Use the full-sphere directions in `OctaImpostor.h`, a common orthographic
  square of side twice the given radius, and the declared centre. Each
  mesh bake must match every corresponding reference silhouette at IoU
  0.90 or higher. Lum also checks adjacent masks in both directions for
  overlap and projected displacement. Only the level 0 bake is retained.
- Supply a tree rustle recording, its bank event and the matching pinned
  part sound binding. One site keeps the same loop through all four levels.

The pinned Atlas kit supplies a fern rustle binding and two generic test
meshes. The canopy fixture borrows the binding, synthesizes PCM and builds
an asymmetric tree and independent ray-cast masks locally. Its switches at
28, 48 and 80 metres apply only to the fixture. Lum submits the nearer
mesh levels first, then one cropped quad per far tree. Position and UV
use the same crop, with a texel of filter margin. Run
`world_content_kit_test` for admission and playback and `canopy_render_test`
on software GL for bake, wind, history and submission checks. The latter
renders 16,000 trees from ground, aerial and oblique poses at 256 × 256.
It compares fragment shader invocations with the existing selector on the
same assets where pipeline statistics are available. Repeat qualification
with production inputs before enabling a replacement.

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
   and world content digest. For sound deliveries, also copy the producer
   sound file and record its independently reviewed `part_sound` pin.
   The world content digest covers compact key-sorted UTF-8 JSON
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
   download with an empty cache, then land all reviewed metadata changes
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

## Shared library handoff and release {#parts-matlib}

The [material and trim contract](@ref prop-kit-matlib) defines the exported
bytes, UVs and [catalogue targets](@ref prop-kit-matlib-catalogue). A library
is a separate release dependency. Keep every kit ZIP, its GLB pins and its
world content digest intact. No game library is pinned yet.

### Blender producer handoff

1. Deliver a directory containing only `matlib.json` and the named raw maps.
   Export RGB base colour in sRGB and normal, ORM and optional R height as
   non-colour data. Pack roughness into green, metallic into blue and AO into
   red. Check opposing tile edges at the authored repeat distance. For trims,
   review the full strip layout and a rail crossing the U seam. Supply sample
   measurements, intended physical and acoustic joins, MIT licence review,
   input attribution and exporter receipts outside the directory.
2. Once the manifest digest is reviewed, assign the reference and explicit
   class on **each** glTF material. Use the same material name as the prop's
   physical slot, or its default physical ID when no slot overrides it. Strip
   Blender's embedded images, PBR factors and unused material blocks. Export
   separate GLBs for legacy materials. Check all LODs and put the final GLB
   hashes in the kit manifest. Re-export any kit moving to another library pin.
3. Run the following checks with the reviewed digest in `pin` and
   `lib=build/producer-matlib`. Use the physical registry from the target
   engine, never a replacement supplied by the library. The GLB validator
   needs the sibling `tools/assets` and `tools/blender` modules for this profile.

   ```sh
   registry=data/common/physical_materials.json
   python3 -B tools/assets/matlib.py "$lib" "$pin" "$registry"
   python3 -B tools/blender/validate_glb.py --profile kit build/producer/part.glb \
     --matlib "$lib" "$pin" "$registry"
   python3 -B tools/assets/asset_kit.py build/producer/manifest.json \
     --glb-dir build/producer --materials "$registry" --matlib "$lib" "$pin"
   build/release/bin/asset_processor build/producer/part.glb build/part.lmesh \
     --kit --matlib "$lib" "$pin" "$registry"
   ```

   For the Atlas qualification command also append
   `--matlib "$lib" "$pin" "$registry"` to `parts_library.py admit`.
   Legacy parts retain the existing finish checks. For multi-material
   reduction, compile each primitive separately with `--primitive` before
   setting a triangle budget that would merge material ranges.

### Publish and acquire

1. Use a fresh numeric version, for example `version=1.0.0`, and set
   `key=matlib-v$version`. Stage the exact checked directory and run
   `python3 -B tools/assets/matlib.py "$lib" "$pin" "$registry" --pack "build/$key.tar.gz"`.
   The tool uses sorted, regular USTAR members and a fixed gzip header.
   Inspect the printed measurements against the independent review. Record
   the approved entry under `packs` in `config/game-asset-packs.json` using
   the versioned key. Keep `kind` equal to `luminumbra.matlib.v1`. Verify
   the archive and expanded sizes, URL, version, install directory and all
   member sizes and SHA-256 values including the manifest. Both sizes must
   fit 512 MiB. Never derive the expected pin from an incoming GLB.
2. Test the candidate with a clean cache before publishing. The reviewed
   `files` entry for `matlib.json` supplies the pin used throughout.

   ```sh
   check=$(mktemp -d build/matlib-check.XXXXXX)
   python3 -B tools/assets/acquire.py --pack "$key" --offline --archive "build/$key.tar.gz" \
     --root "$check" --cache "$check/cache"
   python3 -B tools/assets/matlib.py "$check/game-assets/matlib/$version" "$pin" "$registry"
   ```

3. The game release owner publishes the tested archive as the asset
   `matlib-v<version>.tar.gz` on the matching `matlib-v<version>` tag of
   luminumbra-game. Use the approved revision, attribution and release
   procedure above. Reacquire by key into a second empty cache, repeat
   qualification and land the reviewed pins together. Retain older
   generations for rollback. Keep production bytes out of the engine tree.

### Runtime and deterministic qualification

Distribute the compiled `.lmesh` and its `.lmesh.matlib.json` together.
The companion records the library digest, mesh digest and ordered index
counts with a material and optional strip per range. Use a fresh output
directory and publish only a successful conversion. Load one
`Rendering::MaterialLibrary` per pinned generation with `Load(directory,
manifest_sha256, physical_registry)`. Call `LoadPart(mesh, instance)` to
obtain identity-placed static draws and retain those draws for reuse.
Apply placement, bounds and inverse transpose as for any static snapshot.
`Resolve(id, strip)` exposes the shared material, finish and physical ID.
No file access takes place during draw submission. The first use uploads
one linear array and subsequent snapshots reuse it while resident. A
generation switch can require another binding. Base colour is decoded to
linear RGBA8 like the other roles, which costs some precision in dark tones;
issue #2764 tracks a separate sRGB base-colour array. The existing placement
system remains responsible for submitting the snapshot, and kit placement
does not route parts through the library yet; issue #2763 tracks that.

To reproduce offline with synthetic content, use a clean working directory
under `build` and the fixture-only pin in the `fixtures` section.

```sh
python3 -I -B tools/assets/make_matlib_seed.py build/seed-source --archive build/seed.tar.gz
python3 -I -B tools/assets/acquire.py --pack matlib-seed --offline --archive build/seed.tar.gz
python3 -I -B tools/assets/test_matlib.py --processor build/release/bin/asset_processor
```

With testing and `LUMINUMBRA_ENABLE_STATIC_PREVIEW` enabled on Linux, build
`matlib_render_test` and run `MaterialLibrarySoftwareGL` under CTest.
The test compiles a generated GLB, counts the driver's array uploads and
bindings for 16 parts and reads mean linear colour and roughness from the
production G-buffer under llvmpipe. Repeat the producer and appearance
checks on real art before promotion.
