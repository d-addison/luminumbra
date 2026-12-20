# Offline prop kit checker {#prop-kit-check}

The producer can pin one file, `lum-kit-check.pyz`. It runs offline with
Python 3.10 or newer and the standard library. Build it from the engine root
or use the CMake target `kit_sdk` and install component `KitSDK`. The archive
includes the original `tools/blender/validate_glb.py`. The checker never
imports code from a kit.

```sh
python3 -I -B tools/blender/kit_check.py --bundle lum-kit-check.pyz
sha256sum lum-kit-check.pyz
python3 -I -B lum-kit-check.pyz --capabilities
python3 -I -B lum-kit-check.pyz --offline --input export --report candidate.json
python3 -I -B lum-kit-check.pyz --offline --input export --mode release --pins review.json --report result.json
python3 -I -B lum-kit-check.pyz --input piece.glb --profile static_morph
```

Copy only the archive to the producer machine. Compare its SHA-256 against
the independently reviewed file before running it. Keep pins and reports
outside the export. The default candidate mode reports `reviewed=false`.
A release requires the [review records](@ref prop-check-review). Exit 0
means admission, 1 a contract refusal and 2 a usage, tooling or I/O failure.
Reports contain the first failing rule and member location or the input
hashes, counts, normalized readback and its SHA-256. The capability list
identifies this version's checks and module digests.

## Selecting the input {#prop-check-input}

* A v1 directory contains one manifest tagged `luminumbra.asset_kit.v1`
  and exactly its GLB inventory. The manifest file itself can also be
  the input. The kit checker validates the bytes as ordinary GLBs in
  addition to the legacy metadata checks. Supply
  `--world BIOMES BINDINGS SHA256` to check the ordered v1 biome join.
  The atlas fixture has 36 surface uses and 18 scatter uses.
* A `luminumbra.asset_kit.v2` delivery supplies its inventory and, for
  props, a `materials.json` array of physical material IDs. Each prop may
  select its [detail budgets](@ref prop-kit-detail-budgets). Each authored
  LOD row may include `max_deviation_m`. The checker measures supplied levels.
* The `asset_kit.v2` profile accepts an unsplit surface and scatter kit.
  The [vegetation contract](prop-kit-contract.md#prop-kit-variety) requires
  one ordered group of three to five part IDs per species. World bindings
  use the first ID. Use `tools/assets/asset_kit.py` for props and split kits.
  V1 scatter parts produce report warnings. Supply `--strict` to refuse them.
* For the [rig profile](@ref prop-check-rig), supply one
  `luminumbra.prop_rig.v1` sidecar as the entry document, its GLBs and
  `materials.json`. The sidecar hash appears separately in the report.
  This isolated profile leaves the v1 inventory closed. Unknown kit
  schemas fail admission.
* A single GLB defaults to `ordinary`. Select `rigid` for unique node
  names or `skinned` for a single deforming piece. All joint lanes must
  resolve even at weight zero. The joint cap of 128 includes ancestors.
  Select `static_morph` explicitly for the [LMOR format](static-morph-assets.md).
  Ordinary import always refuses targets. Kit morphs require indexed
  triangles and UV0. The checker reads dense position and normal deltas,
  retains vertex order and checks the default pose and each unit target.
  The result includes the LMOR v1 byte digest and endpoint bounds.

## Rig sidecar revision 1 {#prop-check-rig}

The executable example is `example()` in `tools/blender/test_kit_check.py`.
It generates a crank, a deforming attachment and a morph piece using tiny
triangles. The companion has closed fields. All contract IDs match
`^[a-z][a-z0-9_]{0,63}$`. GLB node names are case-sensitive strings.
Every frame contains `translation` in metres and unit XYZW `rotation` in
the [local frame convention](@ref prop-frames). The report sorts ID sets,
keeps ordered tracks, normalizes quaternion signs and represents measured
sidecar values in integer micro-units. LOD deviations retain their authored
metre values. File hashes still cover exact bytes.

| Field | Contract |
| --- | --- |
| `schema`, `revision`, `kit_id`, `part_id`, `glbs` | The rig tag, integer 1, two IDs and a relative GLB path to SHA-256 map. |
| `detail_role`, `detail_tier` | Optional. Choose `placed` (default) or `held`, and `default` or `hero`, for the whole part. |
| `pieces` | Each has `id`, `profile`, `parent_role`, `surface`, `mask` and four ordered `lods` with `level`, `glb` and optional `max_deviation_m`. One rigid carrier scene supplies the motion tree. Other pieces use separate skinned or static morph files. Every instance contributes triangles to the selected budget. |
| Morph piece | Each LOD also supplies the same ordered `target_ids`. Supply 1–32 `recipes` with `id` and one weight in [0,1] per target, at most eight nonzero. Defaults come from node, mesh or zero in that order. |
| `surfaces` | Each `id` binds one `material_id`. A piece has a uniform surface across all its draws. Mask source is `plain`, `texture` or normalized four-byte `vertex` data. Morph pieces require `texture`. |
| `mass_g`, `roles` | Up to eight positive shares sum to the integer total. Each role has `role_id`, nullable `parent_role`, four `node_by_lod` names, `frame`, `swept_bounds` as min and max vectors, `mass_g` and `center_m`. Each carrier is an empty with a mesh descendant. |
| `sockets` | Each `id` has a `role`, `frame` and four `node_by_lod` names. Check the entire ancestry and relative rest pose at every level. |
| `proxies` | Each has `id`, `role`, `surface`, `frame`, Boolean `query` and `shape`. Use `kind` box with `size_m`, sphere with `radius_m`, capsule with `radius_m` and `length_m`, or hull with `vertices` and triangular `faces`. Caps are eight solids including four hulls and 32 queries. |
| `joints` | One writer per non-root carrier. Supply `id`, `parent_role`, `carrier_role`, `pivot_parent`, `pivot_child`, `kind` revolute or prismatic, unit `axis`, `min`, `max`, `rest`, nullable `period`, `drive`, `detents`, nullable `pawl` and role `filters`. At rest the two pivot transforms must agree after joint displacement. |
| Drive and stops | Drive has `mode` free, hold, return or powered, `stiffness`, `damping`, `effort`, `speed` and `preload`. Ordered detents have `q`, `capture`, `release`, `effort`, `click` and `stop`. Pawls have `pitch`, signed `direction` and `release_port`. |
| `couplings` | Each has `id`, joint `driver` and `follower`, signed `numerator`, positive `denominator`, `offset`, `phase`, `backlash`, `efficiency`, stall or slip `policy` and `table`. Use an empty table or up to 256 ordered phase and displacement pairs with a return stroke. |
| `paths` | Up to two line records with `id`, `plane`, two `ends`, up to eight `guides`, revolute `drum`, left or right `wind_side`, `radius_m`, `length_m`, `slack_m` and `load_n`. Points have `role` and plane-local `point_m`. Guides add `radius_m`. |
| `contacts` | Each `id` binds `joint`, `role`, `surface`, `point_m`, engagement coordinate `q`, `event_id`, `effect_id` and `layer`. Every joint needs a covered contact. Dressing can have empty mechanism and feedback lists. |
| `clips` | Each has `id`, `joint`, rational `rate` as [p,q], integer `frames` including both endpoints, Boolean `loop`, sampled coordinate array `q`, `sha256` and `markers`. Hash compact sorted-key UTF-8 JSON of that clip excluding `sha256` and `markers`. |
| Markers | Supply `clip_id`, `marker_id`, `role`, `event_id`, `sample`, `frame`, `contact_id`, forward or reverse `direction` and `layer`. Sort by sample then ID. Sample is the ties-to-even rounding of frame × 48000 × q / p. |

Bake a key at every crossed contact. The crossing interval excludes the old
coordinate and includes the new one. A loop closes at the first pose and
addresses its final contact at frame zero. A hold produces no second
engagement. Each detent needs matching visible and audible IDs. At 60 Hz
frame 8 resolves to sample 6400. The checker audits authored references.
Actual loaded crossings, mixer output and listening review belong to the
[feedback qualification](@ref prop-feel).

For integration, `prop_rig.profiles` returns the per-member import jobs.
Pass their compiled readbacks and a `resolve_material(material_id) -> bool`
callback to `prop_rig.validate`. The standalone adapter uses a unique JSON
array of IDs in `materials.json`. Full material rows, placeable manifests,
fracture data and container semantics belong to their own profiles.

## Review and split delivery {#prop-check-review}

The optional `receipt.json` becomes mandatory for release. Its schema is
`luminumbra.prop_receipt.v1`. Supply `exporter_build` as the reviewed
SHA-256, `licence` as `MIT` and `files` mapping every other payload path
including the entry document to its SHA-256. Review pins use schema
`luminumbra.kit_pins.v1` with `manifest_sha256`, `receipt_sha256`,
`exporter_build`, `licence_reviewed=true` and `set_sha256` (null for
a directory). Source these pins separately from the delivery.

For split delivery put `parts_set.json` beside one to eight ZIP files.
The checker accepts the `luminumbra.parts_set.v1` subset with `kit_id`,
numeric three-component `version`, `manifest`, `manifest_sha256` and
ordered `archives`. Each archive declares `path`, `bytes`,
`expanded_bytes` and `sha256`. Include the receipt inside the set.
Use stored or deflated regular files, unique across all shards. The
limits are 512 MiB packed and expanded per archive, 4096 members, 1 MiB
per JSON file, 256 MiB per GLB and 4096 nodes per GLB.

## Engine comparison {#prop-check-parity}

Build `kit_loader` and run CTest `OfflineKitParity`. The same offline
driver verifies delivery, joins and rig semantics in both modes. Passing
`--native` with the trusted engine loader path selects C++ member parsing,
stream decoding and the existing LMOR compiler and evaluator. The standalone
SDK uses Python and encodes the LMOR layout for byte comparison. The tests
compare exit status, rule, location, complete normalized records and hashes
on positive and mutated inputs. `RigContractRoundTrip` and `PieceReadback`
run in the same suite.

This version checks one held or placed view per rig, structural line records and mask
source selection. Full solver travel, LTEX compilation, additional views
and variants, mesh quality and silhouette qualification, atlas baking,
and production visual approval remain outside the advertised checks.
No save format, authority profile or game installation is activated.
