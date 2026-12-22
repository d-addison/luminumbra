# Atlas producer qualification {#atlas-producer-qualification}

Blender **5.2.5 LTS** is the qualified and pinned version. Blender 5.2.4 is
recorded as **not qualified**: the owner dropped it, so no 5.2.4 exports exist
and there is no cross-version comparison to make. The checks run offline
without starting Blender or the game. The synthetic tests establish detector
coverage. Production readback and native views are still open.

## Check a delivery

Build the `asset_processor` target. Run the following command from the
repository root, adjusting the binary path for the configured build.

```sh
python3 -B tools/blender/qualify_exports.py out --processor build/lane/bin/asset_processor
```

The qualified versions are the single constant `QUALIFIED_VERSIONS` in
`tools/blender/qualify_exports.py`, currently `("5.2.5",)`. The `--versions`
option overrides it. The build hash and exporter ID of each qualified version
are pinned in `PINNED_PROFILES`. A version without a pin must at least repeat
its own first run.

Supply a writable `out/` holding `MANIFEST.json` and one tree per qualified
version. Each tree has `prop`, `plant` and `rig`, each containing `run1` and
`run2`. That is six runs for 5.2.5. Every run has `receipt.json`,
`blender.json`, `export.log` and a contiguous set of `lod0.glb`, `lod1.glb`
and so on. Qualification is run1 against run2 for each asset, plus every
check below on every GLB.

Cross-version parity compares the first qualified version with each later one.
It applies only when two or more versions are qualified. With one version the
verdict reports parity as "not applicable" and that is not a failure.

One rule covers every file in `out/`. Each file the manifest lists in
`outputs` is verified for exact bytes and SHA-256. Every file in a run
directory must be listed, and so must any top-level file other than
`MANIFEST.json`, so a listed `STATUS.md` is verified too. The only exception
is a producer note named in `PRODUCER_NOTES` (`COVER.md`). It may be present,
is never read and is never trusted. Any other unlisted file or directory is
refused, as is a link or a listed file that is missing. The checker writes
only `out/VERDICT.json` and `out/QUALIFICATION.md`, both replaced on each
attempt, and never touches the producer's `STATUS.md`. Temporary compiler
files stay inside `out/`. Exit 0 means the checks passed, 1 means
qualification failed and 2 indicates a usage or report I/O problem.

`tools/blender/export_manifest.v1.schema.json` is the strict closed layout of
the producer's `MANIFEST.json`:

* `builds`: an object keyed by Blender version, each holding `version`,
  `build_hash` and `build_date`. Its keys must equal the qualified versions.
* `inputs`: rows of `path`, `sha256` and an optional 40-hex `engine_commit`
  naming the engine revision of a vendored input such as `validate_glb.py`.
  Every receipt input must appear here unchanged. The sources themselves stay
  with the producer.
* `launcher`: `name`, `version`, `sha256` and `exit_code`, equal to every
  receipt's launcher.
* `outputs`: rows of `path`, `sha256` and `bytes`, relative to `out/`.
* `runs`: one row per run with `path` such as `5.2.5/prop/run1`, `blender`,
  `launcher`, `export_exit_code` (zero), and `validate_glb`, a map from each
  LOD file to its `exit_code` and captured `output`. The exit codes must equal
  the receipt's, and a zero exit must carry a clean `valid: true` result.
* `operator_decision`: an optional note, never checked.

Paths in `inputs` and `runs` name the producer's tree and are relative labels.
The checker still reruns `validate_glb.py` itself on every GLB.

Use the [receipt conventions](@ref atlas-export-receipt) below with
**world-space** node and socket transforms in glTF axes after conversion.
Set `units` to `meters`, `up_axis` to `+Y` and `forward_axis` to `-Z`.
The checker composes the node hierarchy and checks the socket parent.
It reruns `tools/blender/validate_glb.py` in process for every LOD, checks
each recorded code and verifies the bytes, triangles, materials, weights
and clips. Check the pinned build and exporter ID in the verdict against
the installation independently before approving support.

For each LOD0 the checker compiles the original bytes and reads the indexed
positions and triangle count from LMSH or LMS2. It checks the compiled
joint hierarchy and rest pose for rigs. Flat meshes discard empty nodes
and pivots. A second temporary GLB preserves the same hierarchy and puts
four labeled points at each node's origin and basis vectors. Compiling
and reading those points back tests placement for every node and socket.

The verdict distinguishes byte-identical repeats from semantic matches.
Repeated transforms allow an absolute difference of 0.000001 per component.
When more than one version is qualified, both run pairs must also agree across
versions on input and part identity, axes, units, sockets, material and sound
IDs, LODs, skin and clips. Socket positions may differ by at most 1 mm in
world space. A receipt's claimed world transforms may differ from the
transforms composed from the GLB's float32 locals by up to `CLAIM_TOLERANCE`
(0.00005 per matrix component) in `export_compiled.py`. The delivered rig
drifts by 1.4e-5 down a bone chain nine deep. Compiled readbacks of the GLB
itself keep the tight bound. The verdict leaves the pin unchanged.

## Earlier local-space snapshots

The following procedure applies to archived local-space receipts with
byte-stable repeats. Use `qualify_exports.py` above for the world-space delivery.

Collect the producer's build hash and bundled exporter ID independently from
the candidate installation. Keep the evidence directory outside the source
tree. Run from the repository root.

```sh
python3 -B tools/blender/check_export_parity.py "$EXPORT_ROOT" \
  --candidate-build-hash "$BLENDER_525_BUILD_HASH" \
  --candidate-exporter-id "$BLENDER_525_EXPORTER_ID" \
  --report "$EVIDENCE/export-parity.json"
```

This older checker accepts a nonempty manifest object and records its raw
SHA-256 for review. It derives the twelve runs independently of its contents.

The checker uses the reference Blender build and glTF exporter ID documented
in `tools/blender/authoring/README.md`. Each version
must have one build hash, build date and exporter ID across all six runs.
Omitting both candidate options performs a consistency check only. The
report then marks the candidate's `independent_identity` false. A consistent
mislabel across all candidate receipts requires the independent pins to detect.
Check the launcher, source and exporter provenance against the producer's
records during review. The immutable handoff excludes the original files.

Exit 0 means all comparisons passed. Exit 1 records a refusal and prints
the failing runs, files and fields. Exit 2 indicates usage or report I/O failure.
Keep the `luminumbra.export_parity.v1` report, original receipts, GLBs and
manifest together for each attempt, including failures. Review the reported
identities, per-run fields and decoded bindings before making any support or
repository pin change.

## Receipt and binary conventions {#atlas-export-receipt}

`tools/blender/export_receipt.v1.schema.json` defines
`luminumbra.export_receipt.v1`. Load a path with `load_receipt` in
`tools/blender/export_receipt.py`. Every declared member is required.
Only `exporter.settings` is an open JSON object. The loader also checks
duplicate keys, finite values, integer tokens, unique names, paths and levels,
and positive clip rates. Hashes use lowercase hexadecimal SHA-256. The shared
authoring reader bounds each JSON file to 1 MiB and each GLB to 256 MiB.

The following conventions make the field list testable. Confirm them with
the first producer sample before interpreting a refusal as an exporter defect.

* `asset` is the directory role and `asset_id` is the stable part identifier.
  Use the bare Blender version and a text build date. The launcher and
  `validate_glb` exit codes must both be zero. Validator output is captured text.
  Lum reruns the profile on **every** GLB from the bytes it hashes.
* Use compact UTF-8 JSON with sorted object keys, no trailing newline and
  `ensure_ascii=False` for the weight and channel digests. Use the
  decoded numeric values and preserve array order. `exporter.settings_sha256`
  is the SHA-256 of the producer's settings file. The receipt must list that
  file as an input named `gltf_settings.json` with the same digest. An input
  may also carry `engine_commit`, a 40-hex engine revision. Input paths are stable
  source labels. Output paths are run-local basenames in increasing LOD order.
  Count indexed triangles per mesh instance in the selected scene. The
  earlier checker counts each mesh primitive once.
* List every named node in glTF order, including sockets. Supply world-space
  translation in metres, XYZW quaternion and scale, filling omitted values
  in the source with zero translation, identity rotation and unit scale before
  composing the hierarchy. The earlier checker uses local transforms throughout.
  List nodes prefixed `socket_` or `socket/` (case insensitive) as sockets with the exact
  node name, immediate parent name or null, and the same translation and
  rotation. At least one socket must be exercised across the set.
* List bound material names in glTF material order and stable sound IDs in
  producer order. Each LOD must reproduce the run's one shared set of nodes,
  sockets, materials, `skin.joints`, `skin.max_influences` and clips. The
  one reviewed exception is the skin weights. Decimated LODs have different
  vertices and weights, so `skin.weights_sha256` is an array of SHA-256
  digests with one entry per LOD output, in increasing LOD order. Its length
  must equal the output count, and the scalar form is refused. The checker
  matches entry N against `lodN.glb` alone, so a swapped, reordered, missing
  or extra digest fails. Clip `channels_sha256` stays one digest per clip,
  and every LOD must give the same value.
* Static exports use null skin and null or empty clips. The rig exercises both.
  `skin.joints` counts skin 0 joints. `max_influences` counts the largest
  number of positive lanes per vertex. For each LOD GLB hash an array per
  primitive in mesh order, each containing the vertex pairs
  `[JOINTS_0, WEIGHTS_0]` in order, and list the digests by LOD.
  Keep all four lanes and decode normalized integer weights.
  `python3 -B tools/blender/qualify_exports.py --print-digests lod0.glb lod1.glb ...`
  reads the GLBs in the order given, changes nothing and prints these digests
  and the clip channel digests as JSON. Producers copy
  `receipt.skin.weights_sha256` and `receipt.clips.channels_sha256` from it.
* For each animation hash the ordered array of channels, each represented by
  `[target_node_name, path, interpolation, seconds, output_vectors]`. Default
  interpolation is `LINEAR`. Include spline tangents. The sorted union of key
  times must form a uniform baked grid of at least two samples. Count both
  endpoints in `frames`. Recover `fps` as intervals divided by duration,
  allowing relative error of one part per million for float32 time storage.
  A single key cannot establish an independent rate.

The earlier checker compares the entire validated receipt apart from validator
stdout, including input and output hashes, settings and transforms. Across
versions compare part and input identity, units, axes, material and sound IDs,
LODs, skin, clips and sockets. Compare decoded per-primitive bindings, joint
order and pose, inverse binds and socket ancestors too. Only cross-version
socket transforms use `SOCKET_TOLERANCE` of 0.00001 per component. GLB
file hashes may differ between Blender versions.

Run `python3 -B tools/blender/test_qualify_exports.py` for the Python checks.
CTest `BlenderQualifyExportsPython` also runs the native processor on generated
fixtures. CTest `WorldContentKit` admits a separately pinned static fixture
and uses the asset processor's cgltf reader to check its socket, parent,
translation and bound material. This test covers admission and import of the
source bytes. The kit API returns metadata only.

## Visual capture routes {#atlas-world-content-routes}

Review `tools/rendering/acceptance/world_content_routes.v1.json` and its
independent digest in `tools/rendering/acceptance/test_scene_matrix.py`
together. Run `python3 -B tools/rendering/acceptance/test_scene_matrix.py`
after a deliberate change. The pins describe ordered stills. They make no
claim about movement between endpoints or native visual approval.

Use the Windows 11, Ryzen 7 9800X3D, RTX 5070 Ti and driver 595.97 profile
from the [historical visual receipts](../visual-baselines.md). Use the pinned
Release compiler, OpenGL 4.5 core, High revision 4, no overrides, full layers
and 1920 × 1080 at native scale. Record the actual GL vendor, renderer and
version, build commit, executable and content hashes, preset dependency hash,
settings and world seed. A changed machine, missing subject or unmatched
settings require review before comparison.

| Route | World and camera sequence | Review |
| --- | --- | --- |
| Forest | Default, ground → elevated → ground | Check ground cover and canopy. At the oblique elevated pose also retain separate RenderDoc Quad Overdraw (Draw) overlays for ground cover and instanced trees with event IDs, legend and pose, following the [GPU capture guide](../gpu-capture-recipe.md). |
| Coast | Archipelago, elevated → high → elevated | Require both land and water, a readable shoreline and continuous distant coverage in the aerial view. |
| Falls | Mountains, waterfall_0, clear → rain → clear | Keep the same crest and foot. Require a live sheet, landing, foam and spray, with rain present in the middle image. |
| Cave | Default, ground → cave_air → ground at night | Confirm live dry air, visible roof and floor and a readable return edge. Record flooding or a blocked view as a failure. |

1. Use a clean settings directory and the recipe arguments. The client implies
   seed 424242. Keep the requested windowed resolution and verify the actual
   framebuffer in the manifest. Leave benchmark and profiling options off.
2. For fixed views use the named camera from
   `tools/rendering/acceptance/scene_matrix.json`. The file-only generator
   `python3 -B tools/rendering/acceptance/scene_matrix.py --out "$EVIDENCE/scenes"`
   supplies the templates. Apply the route's preset, time and endpoint weather.
   For each endpoint write `scene.json` with only `camera`, `time_of_day`,
   `weather` and a unique `screenshot` path ending in `original.ppm`.
3. For falls first retain the Mountains `--survey` output. Use the
   `waterfall_0` row of `survey.json` and matching `SceneSurveyWaterfall`
   record. The live selector ranks crests at least 0.25 m deep first, then
   largest drop, then baked order. Record the site index, crest, foot and
   live factor. Take `cam`, yaw and pitch from that downstream view and use
   the pinned 55° FOV. Freeze this numeric pose for both runs and both packs.
   Refuse missing or changed site evidence. The local `WaterfallVisual`
   dressing test does not supply the rainy world image.
4. Capture every endpoint twice in route order with fresh worlds and separate
   output directories. The scene path settles for 55 frames, waits for uploads
   and captures the back buffer before UI. Keep the original lossless PPM,
   its SHA-256, the scene file, log and matching complete
   `original.manifest.json`. Check the observed camera, tick, seed, weather,
   time and resolved settings using the [capture manifest](../visual-regression.md).
   Review the same endpoints for the accepted and candidate packs. Store the
   evidence externally. Native timing belongs to the v0.8.0 profiling work.

## Frozen reference workloads {#atlas-reference-workloads}

Issue #2659 (Refs #2246, v0.8.0) freezes the headless reference workload
contract in `tools/perf/qualification/reference-workloads.v1.json` (schema
`docs/schemas/reference-workloads.v1.schema.json`) for all four canonical
environments: `forest`, `coast`, `falls`, and `cave`.

* **Machine, renderer, and settings pin:** Matches the Windows 11, Ryzen 7
  9800X3D, NVIDIA GeForce RTX 5070 Ti, driver 595.97, Release OpenGL 4.5 core
  baseline with `high` graphics preset revision 5, empty overrides, `quality`
  profile (`render_scale: 1.0`), `1920x1080` framebuffer, full isolation layers,
  vsync off, and uncapped frames. Hardware OpenGL is mandatory; software GL and
  Mesa D3D12 translation layers are refused.
* **Routes, viewpoints, and deterministic seed:** Pins seed `424242` across
  `forest` (`default`, `ground -> elevated -> ground`), `coast` (`archipelago`,
  `elevated -> high -> elevated`), `falls` (`mountains`, `waterfall_0`
  `clear -> rain -> clear`), and `cave` (`default`, `ground -> cave_air -> ground`
  at night `time_of_day: 0.5`).
* **Oblique foliage overdraw:** Pins separate `RenderDoc Quad Overdraw (Draw)`
  captures for `ground_cover` and `instanced_trees` at the oblique `forest`
  `elevated` viewpoint (and references diagnostic view mode 37), kept separate
  from native GPU timing runs per [gpu-capture-recipe.md](../gpu-capture-recipe.md).
* **Source-frame GPU timings:** Pins `luminumbra.render_benchmark.v3` with
  three alternating pairs of 120 warmup frames and 600 measured frames, exact
  `frame == gpu_frame` source-frame joins, zero missing samples, companion
  `--gpu-pass-timing` / `--frame-attribution-csv` pass attribution, and
  [render-benchmark.md](../render-benchmark.md) validation.

Validate the frozen manifest, verify its canonical UTF-8 SHA-256 digest pin, or
emit reproducible `--hidden-window --no-audio` capture plans without launching
the client:

```sh
python3 -I -B tools/perf/reference_workloads.py validate
python3 -I -B tools/perf/reference_workloads.py digest
python3 -I -B tools/perf/reference_workloads.py plan --client <client-path> --out "$EVIDENCE/reference-workloads"
python3 -I -B -m unittest tools/perf/test_reference_workloads.py
```
