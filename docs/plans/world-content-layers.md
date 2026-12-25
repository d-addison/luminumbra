# World content layers for Atlas

Start with a verified snapshot, then qualify the most expensive path, instanced
vegetation, before increasing variety. Keep a playable route through the same
world at every release. The [filed issues](world-content-issues.md) use the
numbers below. The interchange, synthetic producer checks, capture recipe and
pinned bundle admission run on a small test snapshot. All new limits below are
**proposed acceptance criteria**, separate from
existing engine limits and measurements.

## Release sequence

| Suggested milestone | Deliver in order | Exit evidence |
| --- | --- | --- |
| v0.3.3 | 1. Kit interchange, 2. Exporter comparison and baseline captures | Resolve the real atlas offline. Identify the supported exporter and freeze the reference workloads before admitting production kits. |
| v0.3.4 | 3. Sound admission, 4. Ground cover, 5. Tree LODs and impostors, 6. Biomass, 7. Terrain layers | Bind the first production set. Pass the forest, ground-cover and traversal gates with all layers enabled. |
| v0.3.5 | 8. Night lighting, 9. Liquid bodies, 10. Waterfalls, 11. Cave routes, 12. Cave dressing | Read the path at night, at shores and below ground. Invalidate dressing correctly after an edit or dam. |
| v0.4.0 | 13. Creature rigs and gaits, 14. Habitat populations, 15. Particle sets, 16. Combined qualification | Admit gameplay changes only with replay and compatibility evidence. Keep the combined frame and sound costs within budget. |

The ordering sets release priority. Dependencies below allow parallel authoring.
A missed budget keeps the new set out of the release. Retain previous approved
snapshots and pins as a unit for rollback. Never roll back a saved simulation
by swapping visual assets.

## Common evidence and ownership

Paths beginning with `common/` and `client/` below abbreviate
`src/luminumbra_common/` and `src/luminumbra_client/`. Lum owns the mappings,
admission, simulation, render and audio consumers and all engine gates.
Everything the Blender producer lane makes becomes part of Luminumbra's
[parts library](../parts-library.md) (#2370). The producer owns geometry,
sockets, material and sound bindings, LOD exports, profile validation and
review sheets. **Only immutable manifests and GLBs cross the boundary today.**
The generator sources stay with the private producer. Keep review images and
tool installations in their respective evidence stores. Lum needs no live
Blender dependency or shared source checkout. It compiles approved assets
through `tools/asset_processor.cpp`, uses its own runtime formats and keeps
optional recordings outside the tree.

For every change, commit a failing control first or record its failure against
the old path. Run that exact detector again on corrected input and retain the
mutation as a negative test. Require a diagnostic naming the failed invariant,
positive sample counts and independent repeat runs. A refusal for an unrelated
missing dependency proves nothing. Record the content pin, build and renderer
identity, preset dependency hash, seed, input recipe, counts, digests and worst
sample with coordinates. Reject missing, empty, non-finite or incomparable
evidence. Review intentional pin changes manually. Never regenerate them in CI.

### Terrain and compatibility baseline

* Use `test/diagnostics/terrain_report.cpp` and `TerrainAnalysis.{h,cpp}` on
  all nine presets and seeds 424242, 8675309 and 1337. Sample the 97 × 97 grid
  at 8 m pitch. Keep the 50° limit, dry 5 × 5 spawn footprint with >0.25 m
  clearance, viable support, ≥8 biomes per run, ≤30% dominance and all nine
  reached across the matrix. Preserve **every** regional and biome bound in
  `test/shield/terrain_contract_test.cpp`, including mainland, flat-land and
  island connectivity floors of 90%, 99% and 30%. Keep the distinct climate
  responses, the old-world fixture and the fixed eight-chunk pins. Repeat
  generated data forward, reversed and with four workers in coordinate order.
* The report measures sampled terrain. It cannot certify individual steps,
  waterfalls, cave passages or visual occlusion. Add separate, versioned
  per-site evidence beside it. Replay fixed routes at controller scale through
  spawn, a biome boundary, a bank, a cave and an edited chunk. Test both sides
  of zero and every near/far handoff. Reserve the spawn footprint and the swept
  controller capsule along accepted routes. No new blocker, damage, required
  jump, concealed edge or loss of a return route. Use independent masks for
  surface, obstacle, water and creature visibility.
* Keep `common/world/TerrainPresetLoader.h` schema 9, sampling 3 in
  `common/systems/SHIELD_WorldSystem.h`, old selectors and resolved dependency
  paths intact. The new content mapping is **outside** worldgen dependencies.
  Presentation keys can invalidate derived caches only. Verify unchanged
  terrain pins, save bytes and replay hashes with visuals on/off. For any
  future generation change, add a scoped selector, update the appropriate
  preset schema, `common/world/TerrainSettings.h`, response tests in
  `test/shield/terrain_settings_test.cpp`, far identity in
  `common/world/FarLodStore.cpp` and new goldens. Preserve historical readers.
  Mesher output changes use `kTerrainMesherRevision` in `MarchingCubes.h`.
* A change in authoritative membership or advancement needs a scoped
  `SimulationIdentityValues::kAuthorityRulesRevision` change in
  `common/core/SystemConfig.h` and replay/network admission tests. Version
  changed persistence records at their owning codec, prove save/reopen and
  old-format handling, and refuse incompatible peers before mutation.
  Keep container, terrain and gameplay revisions independent. Follow the
  [engine guide](../engine-guide.md) (section "World format compatibility").

### Performance comes first

Use the [performance procedure](../performance.md) with the same pinned
machine, driver, build flags, quality, camera path and weather. Record native
CPU and GPU costs separately. Software GL checks image correctness only.
Compare the last accepted pack and candidate in alternating order, three pairs,
120 warm-up frames followed by 600 measured frames per route at 1920 × 1080.
Include ground-level and oblique forest, aerial coast, rain over falls and a
dark cave. Record the worst pair's p95 and p99, overdraw, submitted triangles,
draws, instances, uploads, queue depth and peak resident bytes. Match GPU
queries to source frames. Reject missing samples and any synchronous readback
introduced on the normal path.

Propose a combined p95 frame ≤16.67 ms and p99 ≤20 ms, with neither percentile
regressing by >2% against the paired baseline. If the baseline misses the cap,
recover headroom first. Per-area costs below are additional p95 ceilings on
that same workload unless an existing gate specifies a different statistic.
They overlap and cannot be summed into permission to miss the frame target.
Keep the existing `tools/perf/check_sim_budgets.py --require-complete` stage
limits. Control overflow by deterministic priority and stable IDs for cosmetic
work. Never vary simulation admission with frame rate.

`client/rendering/RenderGraph.h` and its executor must agree on resources,
depth and order. Preserve reversed-Z occlusion and temporal history on motion
and LOD swaps. In the legacy far path, respect
`client/rendering/FarLodIntegrationBudget.h` for terrain and water together
(6 uploads, 4 MiB per frame, backlog 64, existing single oversized-head
exception). In the ladder path, key work to immutable observations, discard
stale completions and test the same edits under both modes.

## 1. Kit interchange and sound

**Today.** `common/world/BiomeTable.cpp` reads four surface slots, vegetation
density and keys, and reverb. `data/common/atlas_biomes.json` is first-match
ordered, with Plains (ID 4) last. The legacy scatter set covers only `fern`
and `grass_tuft` by the same names. Existing `tools/blender/geonodes_bake.py`
and `geonodes_bake_core.py` handle parameterized bakes. The vegetation family
fixture is a bake request. `tools/blender/authoring/README.md` distinguishes
mock probes from native compilation. None supplies a biome join.

**Implemented boundary.** [Kit schema](https://github.com/d-addison/luminumbra/blob/devel/docs/schemas/asset-kit.v1.schema.json)
and [binding schema](https://github.com/d-addison/luminumbra/blob/devel/docs/schemas/biome-content.v1.schema.json) describe the
Lum v1 subset proposed to the producer. `client/app/WorldContentKit.cpp`
accepts a biome table, `data/common/atlas_content.json`, one kit manifest, a
map of profile-validated GLB byte spans and an independently reviewed SHA-256.
It builds a candidate in memory, throws on failure and returns owned metadata
only after every check. No startup hook, game asset replacement or preset edit.
The existing biome loader still owns climate, density and reverb validation.

| Input | Required semantics beyond JSON shape |
| --- | --- |
| `luminumbra.asset_kit.v1` | Same `kit_id` as the mapping. Material and acoustic versions must be integer tokens equal to 1. Unique part and sound IDs, one sound binding per part shared across all levels. One to four contiguous levels from zero, distinct GLB names per chain. Each safe relative path names one exact hashed payload. Sharing files between parts is allowed. |
| `luminumbra.biome_content.v1` | Every case-sensitive surface **value** and scatter key maps to a matching kind of part. Resolve all four slots per row and ordered, nonempty, unique scatter lists. Reject duplicate JSON keys, ambiguous biome IDs or names, unknown fields in the two contracts, orphan mappings, parts and files. |
| `luminumbra.biome_table.v1` | Preserve the file order of `[id, name, surface, vegetation.scatter]` rows. Nine rows yield 36 slot uses across Stone, Soil, Grass, Sand and Deepslate, plus 18 uses of nine scatter keys. Never index rows by biome ID. |

Hash compact, key-sorted UTF-8 JSON of
`[atlas.schema, ordered_rows, bindings, manifest]`. Keep array order and use
integer tokens. The manifest covers every GLB digest. The reviewed fixture pin
is `c7f79e0a84ea88d24f9db2980492fa20715744bec93fcfda2514d55e2be03b34`.
Review the producer's manifest, sorted join diff and byte hashes before
changing a pin. Never derive the expected value from the incoming manifest.
`test/fixtures/world_content/atlas_kit.json` deliberately shares geometry.
`make_glbs.py` uses `tools/blender/fixtures/make_fixtures.py` and
`validate_glb.py` to generate and validate a card and triangle locally.
The fixture proves interchange, cache replay and compiled mesh readback.
Commit only kit manifests, the bundle index and reviewed SHA-256 pins under
`parts-library/`. Production kits are game content: versioned
[luminumbra-game](https://github.com/d-addison/luminumbra-game) release assets
carry their ZIPs, and lore and authored content stay in that repository. Only
the synthetic fixture is an engine release.
Keep GLB bytes out of Git and Git LFS. Admission verifies the complete ZIP and
each member before validating GLBs, resolving Atlas and reading compiled meshes.
Require a separate production pin and the exporter qualification in #2246.
New kinds and profiles need versioned sidecars or a new kit schema.
Do not add fields to closed v1 objects.

**Work and proof**

1. **Interchange** has no dependencies. Build `world_content_kit_test` and
   run `ctest --preset release -R "^WorldContentKit" --no-tests=error` in
   a configured release tree. Renaming part `tuft` fails with
   `unresolved grass_tuft part tuft`. Restore it and require 54 resolved
   references and the reviewed pin. Test wrong kinds, versions, LOD gaps,
   sound drift, missing and corrupt bytes, row order and harmless formatting.
   Hash each distinct GLB once at admission. Zero per-frame I/O, parses or
   lookups in simulation. No save, traversal or lighting change.
2. **Producer qualification** depends on 1. This repo's pin is **5.2.5 LTS**;
   5.2.4 is recorded as not qualified. Export the same prop, plant and rig
   twice on 5.2.5, recording exporter build,
   input hashes, transforms, materials, sockets, clips, weights, sound IDs and
   file hashes. Reject a mismatched exporter receipt and a shifted socket.
   Require repeatability within the profile and Lum importer readback.
   Freeze the
   [visual capture routes](@ref atlas-world-content-routes) here. Build
   `asset_processor`, then run
   `python3 -B tools/blender/qualify_exports.py out --processor build/lane/bin/asset_processor`.
   Review `out/STATUS.md` and `out/VERDICT.json` against the
   [producer handoff contract](@ref atlas-producer-qualification).
   No shipping runtime cost or save impact.
3. **Sound admission** depends on 1 and 2 and applies to all later work.
   `client/app/FrameAudio.cpp` already consumes biome reverb, creature calls
   and waterfall roar. `client/audio/MiniaudioManager.cpp` has a delay-based
   reverb proxy, `AudioSpatialCluster.h` and `AudioPropagationSystem.cpp`
   handle spatial work, and `NullAudioManager.h` supports silent operation.
   Have Blender supply `luminumbra.part_sound.v1` rows keyed by kit and
   `sound_id` with material/acoustic versions, acoustic class and event keys.
   Lum resolves events against `data/audio/sfx_main.bank.json`, separates
   dynamic wetness from optical roughness and applies biome/room response.
   A binding ID is distinct from a bank event. Many parts can share an event.
   Reject orphan IDs, swapped LOD bindings and unknown versions. Missing
   optional recordings remain silent. Test a dry/wet pair at equal roughness,
   an LOD crossing without retrigger and null-device replay parity.
   Target 48 kHz, 480-frame callbacks, ≤64 rendered voices of ≤1,024 logical,
   binaural positioning in the first mix, p99 callback ≤5 ms, zero underruns
   and no callback allocation. Overload with 65 audible sources and require
   a stable priority/ID winner set, retaining footsteps and warning cues.
   All spatial and mix state stays presentation-only.

For each later delivery include the same binding checks, an overload replay
and a silent run. Use one source identity per live object or site across LODs.
A particle, leaf or duplicated mesh instance must never create an unbounded
voice stream.

## 2. Biomass and vegetation

**Today.** `client/WorldScatter.cpp` computes tree, rock and bush placements
per 128 m cell from the world seed, by biome. `client/WorldScatterStreamer.cpp`
loads and unloads the cells around the camera.
`client/rendering/passes/FoliagePass.cpp`, `FoliageSurface.cpp` and
`res/shaders/grass_scatter.comp` use cached ground support, deterministic
candidates and GPU or CPU scatter. `data/common/foliage/scatter_set.json`
is a global list of six archetypes. `GBufferPass.cpp`, `TreeLod.h`,
`ImpostorBake.cpp` and `ImpostorCoverage.h` already support mesh selection,
octahedral atlases and coverage checks. The authored path switches at
30/50/65 m with impostors. Tree fill and overdraw dominate. Cutting triangles
alone failed to move G-buffer time in the experiment recorded in `TreeLod.h`.

Living plants are a separate system. See `common/foliage/SpeciesRegistry.h`,
`common/systems/PlantGrowthSystem.h`, `RegionalFoliage.h`,
`common/fields/FoliageFieldPages.h` for soil and irrigation,
`common/ai/WildlifeFoliageSystem.h` for grazing and regrowth and
`client/rendering/passes/PlantProcgenPass.cpp` for procedural visuals.

**Target and work**

4. **Ground cover** follows 2 and 3. Blender produces at least two variations
   per scatter key with rooted wind weights, species profile and rustle
   bindings. Lum stages the production snapshot, validates it and compiles
   `luminumbra.cover.v1` rows (part ID, variant weights, metre bounds, slope,
   wetness, wind attribute and sound ID) into compact tables per biome.
   Sample only that biome's ordered keys. Keep density separate from relative
   weights. Use a domain-separated hash of seed, signed chunk, candidate
   and variant. Invalidate on support, content or edit changes. Batch by
   material and LOD, compact deterministically and keep ground cover non-solid.
   Remove a wind attribute, translate a support triangle or force tundra keys
   into desert. Require rejection or a changed affected-chunk digest, then
   equal CPU/GPU choices and stable unrelated chunks on rebuild and eviction.
   Check calm roots move ≤1 mm and displaced tips stay within blade height.
   Preserve grass at 12–20 cm before size variation. Mask dense cover on the
   spawn route and keep tall plants clear of foot placement.
5. **Canopy and distance** follows 4. For non-atlas mesh roles introduce a
   versioned kit extension with explicit role bindings and its own pin.
   Keep the same part, LOD and sound rules. Blender supplies leaf-preserving
   mesh variants, bake views and proxy geometry. Lum owns atlas acceptance,
   runtime baking, cache identity, mesh/impostor handoff, shadows and motion
   vectors. `luminumbra.canopy.v1` records triangles, maximum deviation in
   metres, switch distance, wind bounds and atlas grid per part.
   For new trees start at ≤12,000/6,000/2,000 triangles per full tree and
   a two-triangle impostor. Count the compiled indices. Require non-increasing
   triangles, non-decreasing geometric error and ≤2 px projected deviation
   at each switch (1080p, 60° vertical FOV). Sweep distance in both directions.
   Compare alpha masks per view to the reference at the same pose and scale,
   intersection over union ≥0.90. A blank tile, flipped view, inverted error
   chain or duplicate far draw must fail. Re-bake, check every tile and
   repeat `test/rendering/{tree_lod,octa_impostor,forest_perf_budget}_test.cpp`.
6. **Biomass response** follows 4. Blender supplies healthy, grazed and
   recovering variants. Lum maps stable species IDs and quantized biomass
   bands to cover variants and contact sounds in `luminumbra.plant_visual.v1`.
   Consume a read-only tick snapshot. Simulate only existing plants.
   Freeze the visual at full mass to fail a fixed graze/rest trace, then
   require visible depletion, bounded recovery, same band after reload and
   the same simulation hash with rendering disabled. Leave harvestable
   silhouettes and forage paths clear. Batch dirty changes, ≤256 updates per
   frame, ≤0.15 ms CPU and no new field pages for visual cover.

**Release limits.** Retain the 8,192 candidate ceiling per chunk and 262,144
global 36-byte instances from `FoliagePass.h`. Preserve the
[ground-cover qualification](../foliage-visual-validation.md) with ≥100,000
in-ring instances and **maximum 0.6 ms GPU across 32 ordinary draws per
phase**. Keep the pinned 16,000-tree stand ≤24 draws and ≤60 million triangles.
Require no p95 growth in foliage G-buffer time or shaded fragments in oblique
and aerial views. Count the entire instanced path separately from the grass
pass. Defer variety if batching, alpha clipping and culling cannot pay for it.
No save changes. Adding simulated plants or changing grazing rates would
require separate authority and persistence review.

### Landmark sightlines and trails

Build a `World::LandmarkVolumes` snapshot from
`src/luminumbra_common/world/LandmarkVolumes.h` in world XZ metres. Publish it
twice after world entry clears previous terrain and before world dressing dispatch:
`SHIELD_WorldSystem::set_landmarks` covers trees, rocks and bushes, and
`FoliagePass::set_landmark_volumes` covers grass. Trees can be tended, so every
peer must publish the same rules to the world system. Keep
authored instances in the scene and reserve their sites before scattering.
These rules operate independently of camera position, light selection and LOD.

```cpp
Luminumbra::World::LandmarkVolumes rules;
rules.protect_radius({40, 0}, 4, 0);
rules.protect_cone({{0, 0}, {40, 0}, 0.1f}, 0.5f);
rules.frame({{0, 0}, {40, 0}, 0.3f});
foliage.set_landmark_volumes(rules);
world.set_landmarks(std::make_shared<const Luminumbra::World::LandmarkVolumes>(rules));
```

The radius and finite cone include their boundaries. A cone's slope gives
its half-width per metre along the eye-to-landmark axis. Protection rejects
anchors whose height above support exceeds the ceiling. Cover uses the
jittered card height, trees always count as tall because meshes differ between
peers, and rocks and bushes use the settled palette top. Missing bounds count as tall.
Framing retains a fraction equal to lateral distance divided by local
half-width, capped at one. Overlapping frames use the lowest fraction and
one stable rank per candidate.

Passing `{}` retires cached cover and outstanding worker results on the next
rebuild. Trees, rocks and bushes take the snapshot once per dressing pass.
Recompute dressing with no snapshot to restore the original placement stream.
Neither filter advances the scatter generator or changes structure stamps,
wildlife, saved state or authority hashes.

For cosmetic markers call `rules.attract(path, corridor, per_segment, seed, height)`.
Order the polyline toward the landmark. The result contains XZ anchors for
the caller to ground and bind to parts. Each segment gets evenly spaced
candidates with seeded perpendicular offsets inside the corridor distance.
Filtering a candidate leaves later positions unchanged. Invalid dimensions,
nonfinite inputs, coincident adjacent points and requests outside 1–4096
total candidates throw `std::invalid_argument`.

An authority placement rule may explicitly call
`rules.allows_prop(prop, world_contact, height)` with an admitted kit v2
prop at unit scale. The query conservatively encloses its footprint around
the contact centroid for any yaw and applies only protection. The caller
owns site admission and any resulting authority changes.

## 3. Terrain layers and materials

**Today.** `common/world/MaterialRegistry.h` bridges names to bytes and
reserves IDs 0–7. `common/systems/SHIELD_WorldSystem.cpp` assigns terrain
materials. `data/common/materials.json` supplies texture and normal layers,
tiling and calibrated albedo. `res/shaders/g_buffer.vert` decodes weights,
`g_buffer.frag` samples the terrain and
`client/core/scenarios/MaterialLodAnalysis.cpp` provides a comparison point.
A surface kit part is a material reference. It never spawns a mesh per column.

**7. Material readback and blending** follows 1–3 and 5 for the combined
fill budget. Blender supplies metre-scaled material samples, channel
semantics and acoustic classes. Lum joins `luminumbra.terrain_layer.v1`
(part, material name/byte, texture layers, linear albedo, normal convention,
roughness, repeat metres, target texels/m and sound ID) to all four slots.
Keep the five current bytes stable. Blend existing weights in world space
across LODs, including edits, exposed filler, depth and submerged beds.
Route footfalls by support material and independent wetness. Avoid sparkling
normal detail and dry surfaces that look submerged.

Swap Soil and Grass IDs, perturb a repeat scale by 20% and shift a border UV.
Require the correct failures. On corrected fixtures read back compiled
layers, probe dry and wet columns, cliffs, cuts and the same world point on
adjacent chunks and far tiles. Resolve 36/36 slots against the registry.
Require measured texels/m within 5% of the declared target, same-position
seam error ≤2/255 per linear channel and normal dot ≥0.99 in matched LOD
fixtures. Keep base colors within `data/common/albedo_calibration_reference.json`
bands. Budget ≤4 blended contributors per pixel, ≤0.25 ms added GPU and
≤64 MiB additional resident textures. Preserve original material bytes,
collision, saves and far authority. Changed material classification needs
the generation revision path.

## 4. Luminescence and night readability

**Today.** LuminCrystal has intensity 3 in `data/common/materials.json`.
`res/shaders/lighting_pass.frag` rescales the emissive LUT by 8, gates
aether by material response and zeros this lookup for the authored path.
`common/systems/AetherFieldSystem.cpp` owns the field.
`client/app/CaveFlourishes.cpp` already places roof-checked crystal lights.
There is no corresponding kit material channel for imported luminous parts.

**8. Emission and night routes** follows 3 and 7. Blender supplies masks,
linear color, intensity, LOD consistency and optional hum. Lum adds
`luminumbra.emission.v1` keyed by part and material version, with finite
RGB in [0,1], intensity in [0,8] engine units, bounded aether response,
light radius, pulse profile and sound ID. Carry authored emission explicitly
through the G-buffer and `client/rendering/passes/LightingPass.cpp`.
Reserve actual lights for nearby landmarks, ≤8 unshadowed lights of radius
≤6 m, ≤0.25 ms added GPU. Keep ambient hum below traversal cues and smooth
pulses within ±10% at ≤0.5 Hz. No effect on the simulation field or saves.

Inject intensity 9, remove a mask and make ordinary soil emit. Require
contract or pixel failure. At fixed exposure, camera, weather and tick, sweep
0/1/3/8 and field off/on. Require monotone HDR response, zero ordinary-ground
emission and ≤10% integrated emission jump at LOD changes. Mark step and
adjacent ground patches in night and cave routes. After tone mapping, use
linear relative luminance Y and require (brighter Y + 0.05)/(darker Y + 0.05)
≥1.5 on ≥95% of sampled edge pairs in every view, with <1% clipped route
pixels. Fail a washed-out or black route even if the crystal is visible.

### Emission handoff {#atlas-emission-handoff}

Keep kit and sound schemas closed. Supply the glow separately for each part.
The first admitted optical role is `LuminCrystal` on a kit prop with physical
material `glass`. Each GLB needs an sRGB `emissiveTexture` in its compiled
material. Lum resolves these to immutable mask identities in kit LOD order
before calling `AdmitEmission` in `src/luminumbra_client/rendering/AtlasEmission.h`.
The generated example in `test/rendering/AtlasGlowFixture.h` shows the full
`luminumbra.emission.v1` row and a synthetic bank. A single linear RGB factor,
intensity, aether response, radius in metres, pulse amplitude and frequency
in Hz cover the whole chain. Omit the hum object for silence. A supplied hum
requires acoustic version 1, a binding ID and a dedicated spatial event in
`sfx_main`. Supply the optional recordings separately.

For a presentation snapshot, call `material(lod, seconds)` with the same
presentation clock for all levels and retain the instance ID across switches.
The deferred pass reads the linear masked radiance and the field response
from attachment 5. The game selects eight nearby landmarks across authored
draws and cave crystals. It ducks the nearest hum on player footsteps.
The `atlas_features_test` target checks admission, field identity, sound and
selection. With `LUMINUMBRA_ENABLE_STATIC_PREVIEW` enabled, the
`StaticPreviewSoftwareGL` test also checks HDR readback and tone-mapped
step patches under fixed night and cave lighting. These generated patches
cover the rendering contract. A production pack still needs route captures.

## 5. Liquids, bodies and waterfalls

**Today.** `SHIELD_WorldSystem::WaterLevelAt` supplies generated levels.
`common/systems/WaterSystem.cpp` runs live fixed-point water and
`RegionalWater.h` bounds participation. `client/rendering/passes/WaterPass.cpp`
handles forward shading and caustics. `client/rendering/FarWorldWaterMesh.h`
samples immutable terrain/water identity. `common/world/WaterfallSites.cpp`
detects generated lips and outlets independently of edits.
`client/rendering/WaterfallDetect.cpp` and `passes/WaterfallPass.cpp`
cache, stage and update sheets and live dressing. Spray and roar already
have consumers. `terrain_report` reports water fractions, not per-column
levels or a waterfall list.

**Target and work**

9. **Bodies** follows 7 and 8. Lum derives `luminumbra.liquid_body.v1`
   observations with liquid kind, source identity, connected component key,
   signed cell, bed, level and depth in mm, finite XZ flow in m/s, boundary
   ownership, material and sound ID. Start with water (sea, lake, river and
   edited pool). Reserve other liquid kinds until separate gameplay review.
   Use generated observations for pristine terrain and current depth grids
   for resident changes. Build a closed wet volume for queries and render
   only exposed surfaces. Weld by grid edge, cap the survey boundary explicitly,
   stitch neighbouring tiles once and invalidate by terrain and water identity.
   Blender supplies reference material, shoreline shape and flow convention.
   Lum owns geometry, flow, visibility, bank loops and immersion.
   Extend the diagnostic export with a coordinate-keyed level/bed table
   alongside the existing report. Compare like-for-like generated levels
   within 1 mm after quantization, then compare live edits to live cells.
   Remove a boundary face, reverse a flow vector or offset a level by 2 mm.
   Require failure, then two oppositely oriented faces per closed edge,
   positive volumes, finite flow aligned with known downhill fixtures,
   seam agreement and a dry cave below sea level. Underwater effects require
   the camera between bed and water surface. Preserve readable banks,
   crossings and spawn. Budget ≤2 dirty tiles rebuilt per frame, ≤0.25 ms
   CPU and ≤0.6 ms GPU added for water.
10. **Falls** follows 9. Blender supplies sheet/foam materials, splash
    profiles and acoustic bindings. Lum derives `luminumbra.fall.v1` from
    site key, crest, foot, width, run, drop, flow, source kind, support
    and live factor. Join sheet, spray and roar to one site. Pin a sorted
    generated-site digest and survey parameters. The prior Mountains report
    gives **99 sites and a 10.77 m largest drop**. Reproduce the survey with
    the default lattice and the 424242 fixture in
    `test/rendering/waterfall_visual_test.cpp` before accepting that pair as
    a golden. Record any seed or footprint discrepancy for review. Test lake
    outlets and a dry control too. Delete a site and decouple the roar from
    the live factor to prove red. Restore, dam, reopen, then remove support.
    Require stable generated identity, coordinated extinction/recovery and
    no stale sheets, spray or sound after an edit. Keep landing zones
    legible. Cull to ≤32 visible sheets with stable ties, ≤0.2 ms GPU
    beyond water. Account for spray in the particle pool.

Both are derived views. Keep the fixed-point solver, scheduled crests, water
records and hazard rules unchanged. New fluids, buoyancy, damage or new
authoritative sources require the scoped rules and codec review above.

### Liquid survey and waterfall handoff {#atlas-liquid-handoff}

Running `terrain_report OUTPUT.json` also writes `OUTPUT.json.liquid.jsonl`.
Key each row by preset, seed and signed XZ metres. The pitch is 8 m, with
component roots in signed lattice indices. A null root identifies dry land.
Bed and level are millimetres, including negative elevations. Live observations
read resident fixed-point depth even when it is zero. The generated river
current is a downhill direction at a reference speed of 1 m/s. A live
column uses its flow mirror. Supply reference water materials, shore shapes
and a matching positive XZ convention.

The diagnostic builds a closed volume. Its exposed-face visitor omits beds,
buried banks and boundary caps. The existing near and far draws still own
their surface uploads. Stream audio caches one listening tile and positions
the loop at the nearest wet-to-dry edge within 14 m. Changes to the resident
depth invalidate the tile even when the edit epoch stays constant. Run the
`AtlasLiquid` tests for seam, edit, immersion and topology controls.

`AtlasFall.MountainsDefaultLattice` uses the visual test's Mountains loader
and seed 424242. On the inclusive square from −768 to +768 m, the default
4 m spacing yields 385 × 385 samples per pass. The 99 sites include 38
perched outlets. The largest drop measures 10.7685 m, which rounds to the
reported 10.77 m. The sorted `HashWaterfallSites` digest is
`1234813006662172798`. Turning off rivers and lakes yields no sites.
The live selection keeps up to 32 wet, supported crests in distance order,
breaking ties by crest coordinates. Only those sites drive the sheet draws,
shared spray pool and nearest audible roar.

Supply distinct compiled sheet and foam IDs, an alpha-blended splash
profile without secondary splashes and a spatial roar event. The generated
example in `test/rendering/atlas_fall_test.cpp` checks the binding contract.
Keep maximum pool opacity at or below the current shader's 0.86 so the
landing remains visible. The shipped shader and sound continue to serve
as the defaults until a production pack is available.

## 6. Caves and dressing

**Today.** `common/systems/SHIELD_WorldSystem.{h,cpp}` combines cheese,
spaghetti and Worley fields with a surface cap and local openings.
`common/world/TerrainCollision.h` supplies the slope rule. Near underground
streaming already retains full SDF within a budget (up to 128 m horizontal
and 64 m vertical). `client/rendering/FarWorldCaveSelection.h` distinguishes
band-limited and box-filtered far caves. The enclosed scans and point lights
in `client/app/CaveFlourishes.cpp` establish neither a traversable cave graph
nor fitted dressing.

**Target and work**

11. **Route survey** follows 9. Lum samples the same signed distance field
    and collision surface used by the controller, including water and edits.
    Build `luminumbra.cave_route.v1` with terrain identity, opening key,
    walkable nodes, dry exits, clearance, surface normal and candidate sockets.
    Use fixed 0.5 m samples in bounded entrance windows, then sweep the
    actual capsule along each edge with controller step limits, slope ≤50°
    and ≥0.10 m extra headroom. Flood from outside and verify a return path.
    Separate scenic shafts from advertised entrances. Disconnect one edge
    in a narrow tunnel and submerge another. Both must disappear from the
    reachable set. Restore and pin the sorted graph, with at least one dry
    out-and-back route of ≥20 m in each of Caverns and Cave Dense across
    the seed matrix, and **every** promoted entrance reachable. Keep
    openings and support consistent across near/far transitions. If no
    viable samples exist, report the failing seed and design a scoped
    generation revision before altering carving. Blender receives only
    local socket frames and clearance envelopes in manifests.
12. **Fitted dressing** follows 8 and 11. Blender supplies ceiling, wall
    and floor sets, attachment frames in metres, bounds, drip/impact IDs
    and luminous variants. Lum binds `luminumbra.cave_dressing.v1` by role,
    site, socket, part, exclusion volume, light and sound. Place from the
    snapshot, recheck support at admission and retire placements when edits
    remove it. Rotate a socket, place a stalactite across the return route
    and remove a roof. Require refusal or removal. Correct fixtures need
    ≤2 cm socket error, ≤5° normal error, intact route edges and no dangling
    lights or sound. Check room reverb against the outdoor control. Avoid
    glowing decoys at impassable drops.

Survey off-thread, ≤1 new 32 m cube per scheduling step, ≤32 visible
clusters, ≤0.2 ms combined main-thread adoption and ≤0.25 ms added GPU.
No synchronous world scan. Derived routes and cosmetic sockets are disposable.
Any change to SDF, collision or persistent resources follows the appropriate
generation, mesher or authority path, with old saves preserved.

### Entrance survey and producer handoff {#atlas-cave-collision-prerequisite}

The [layered controller](@ref terrain-layer-contacts) now uses
`World::BuildTerrainLayers` for the full-resolution SDF crossings. The
historical single-heightfield probe found no support under a roof.
`CaveCollision.RoofedFloorProbe` repeats the original six windows and
requires collision support for every dry candidate. In order of seeds
424242, 8675309 and 1337 the expected counts are 0, 102 and 15 for
Caverns and 0, 23 and 10 for Cave Dense. An isolated contact says nothing
about access from outside.

Use one `World::CaveRouteSurvey` per scheduling clock. At the frozen
collision barrier call `schedule` with the signed lower corner of a 32 m
window. The survey copies the intersecting columns, immutable layer handles,
solid descriptors and resident water grids. It admits one job per step and
keeps at most one in flight. Poll `ready` and call `take` with the current
world and view. Missing coverage refuses admission. Changes to the terrain,
solids or water invalidate pending evidence. Resurvey after edits or a change
to local water. Render LOD has no vote in collision selection.

Each exterior start lies on the outer half-metre ring. The worker searches
from the rim to a floor under a downward-facing rock facet. It checks the
standing capsule with 10 cm of extra height on each leg in both directions.
Rejected contacts and edges are removed before searching again. The survey
counts horizontal travel conservatively, requiring at least 10 m each way.
A scenic result carries no route, dry exit or sockets.

Keep `CaveRouteManifest` inside Lum. The first node is the dry exit and
each edge connects successive nodes in both directions. Send the producer
the clearance envelope in `CaveSocketManifest` (`luminumbra.cave_sockets.v1`). Join on the opaque
opening key. All positions are metres relative to the window corner, with
world axis directions. Floor sockets use right-handed frames with local Y
along the support normal. Each free capsule stands vertically at its base
point. Keep the same capsule clear along the entire piecewise linear base
path, including vertical step segments. Recheck fitted parts against the
current route before placement.

The `AtlasCaveRoute` tests in `surface_query_test` pin the straight tunnel
and replay the exported envelope in both directions. Each preset and seed
case searches up to 192 windows in distance order from the surface-break
catalogue, then repeats the first passing graph with reversed columns and
coarse and full render residency. Record the window, preset hash, collision
hash, graph digest and distance from GoogleTest properties. A missing route
fails the seed gate. Keep any proposed carving change in a separate terrain
revision.

### Fitted cave parts

For the same opening send `CaveMountManifest` (`luminumbra.cave_mounts.v1`).
Each row gives a `socket` index into the floor export, a `role` of `floor`,
`ceiling` or `wall`, an `origin_m` relative to the window and three unit
`axes` in X, Y, Z order. Y points into the cave. The survey worker casts
from inside the cleared volume to find the underside and a nearby wall.
Use only exported pairs. Scenic shafts offer none.

Return one closed `luminumbra.cave_dressing.v1` sidecar per opening. Its
fields are `schema`, the unchanged string `opening_key`, `kit_id` and a
nonempty `clusters` array. Each cluster describes one cosmetic instance.

- Give each cluster a unique, stable kit identifier in `id`. Lum selects
  the first 32 instances in ascending ID order.
- Copy an exported unsigned `socket` index and `role`. Use each pair once.
- Set `part` to the admitted kit prop ID and `attachment` to a named socket
  in its bench frame. Supply a single rigid attachment across LODs.
- Set `placement` to the proposed bench transform with window-local
  `origin_m` and three right-handed orthonormal `axes` as columns.
  Composing this with the named socket must reproduce the mount within
  2 cm and 5° including twist.
- Supply bench-space `min_m` and `max_m` triples in `exclusion`. Enclose
  every transformed primitive at every level plus any extra clearance.
- For luminous parts, include a complete `luminumbra.emission.v1` object
  in `light`. Use one shared luminous material per level, a compiled mask
  for each GLB and an optional spatial hum.
- For audible parts, include `sound` with `sound_id`, `drip` and `impact`
  naming the part sound and its two event markers. Bind the Drip and
  Impact recipes to distinct spatial loop stems in `sfx_main`.

The client host supplies the reviewed kit, compiled local draw snapshots
keyed by GLB, the pinned sound revision and part sound rows, and the sound
bank. Run `Client::App::FitCaveDressing` off-thread on a consumed survey.
Lum snaps the attachment to the measured frame and tests its transformed
box against the swept capsule on both vertical legs and the crossing of
every bidirectional edge. Any bad row refuses the candidate.

Publish the immutable result to `FrameAudioState::caves.fitted` on the owner
thread. The slot holds one opening and defaults to empty. The client checks
the world, edit revisions, local water and resident anchor support before
submitting draws. A stale survey drops the opening until a fresh fit arrives.
The nearest drip and impact share the ambient room path. Draws supply the
existing landmark light and hum selection. Clearing the slot disables the
effect. No game objects, save records, terrain selectors or production packs
are installed by this path.

`cave_dressing_test` uses the surveyed tunnel, the existing prism fixture
and a recording audio backend. `StaticPreviewSoftwareGL` checks the same
pendant profile at both levels with the existing night and cave step masks.
Production captures and listening review still require the authored pack.

## 7. Fauna

**Today.** Ten species files in `data/common/creatures/species/` feed
`common/ai/CreatureSpeciesRegistry.h`. Empty habitat lists mean generalists.
`client/WorldDressing.cpp` samples an anchor ring, skips water, can place
drinking spots and delegates species choice. The legacy path can fall back
to the full roster. `client/main_client.cpp` gates ambient placement on
the interactive path and rig availability. `common/systems/CreatureProcgen.h`
maps build genes to proportions. See `common/ai/CreatureBrainSystem.h`,
`CreatureTickAdmission.h`, `CreatureReproductionSystem.h` and
`CreaturePersistence.cpp` for existing simulation and persistence.
`common/animation/AnimationRuntime.cpp` handles clips. The producer reports
walk and idle exports, but the current gait has not passed motion review.

**Target and work**

13. **Bodies, animation and calls** follows 2, 3 and 5. Blender owns the
    species body generator, rig variations, looped idle/walk clips, contact
    markers, reference measurements and synchronized sounds. Lum imports
    `luminumbra.creature_visual.v1` keyed by species and kit part with rig,
    clip hashes, locomotion speed, stride, stance windows, gait reference
    (source, units, speed range and bounds), call and contact bindings.
    Compare exported and compiled joint transforms, including extreme body
    proportions. Respect the stricter 128-joint input profile in
    `tools/blender/validate_glb.py` even though
    `common/animation/SkinnedMeshFormat.h` permits 256. Count required
    ancestors. Require ≤4 influences, finite nonnegative weights summing to
    1 ±0.0001, no invalid indices and ≤12k/6k/2k triangles per near/mid/far
    creature. Reject a sliding foot, a missing gait source, a badly weighted
    vertex and a 129-joint fixture. Sample two strides at 120 Hz with
    commanded root travel. Require maximum horizontal stance drift ≤2 cm,
    vertical ground error ≤2 cm, cadence and duty factor inside the cited
    species and speed bounds, and one sound per contact through LOD changes.
    Use an explicit flight profile for non-walkers. Require motion review
    after numeric admission. Cosmetic rigs never determine entity existence.
14. **Habitat populations** follows 6, 9, 11 and 13. Lum joins
    `luminumbra.habitat.v1` to registry IDs, biome allowlists, substrate,
    water, light window, group size and local caps. Explicit generalists
    only when the habitat lacks a specialist. Skip unmatched habitats.
    Seed proposals by world, cell and species, arbitrate adjacent cells in
    stable order and count existing residents, migrations and births.
    Separate cosmetic sightings from authoritative entities. For gameplay,
    the common fixed tick owns admission independently of camera, audio,
    installed pack and client. Preserve the legacy selector for old worlds.
    Test a foreign species, overlapping border herds, a flooded nest and
    predators at spawn. Restore fixtures, permute activation, replay and
    reload. Require identical sorted identities, counts and hashes in
    `test/ai/` and `test/persistence/creature_persistence_test.cpp`.
    Require at least one eligible positive fixture per biome, no creatures
    inside 12 m of spawn, no predator inside 64 m, ≤6 individuals and ≤1
    predator per 64 × 64 m cell, ≤24 active within 96 m of a player.
    Leave a capsule-width passing lane at banks and entrances. Retain audible
    approach cues without continuous calls.

Budget ≤32 detailed rig evaluations per frame, ≤0.5 ms CPU per tick for
added population work and ≤0.75 ms GPU for additional fauna. Thin visual
detail first. Keep clips out of saves. The authoritative population change
requires the scoped rules revision and persistence decision **before**
enabling it. Verify playback with no rig and a headless peer.

## 8. Effects and particles

**Today.** `client/rendering/passes/ParticlePass.{h,cpp}` owns a 65,536
instance pool with 24-byte records and 256 emitters. Descriptors have seeds
derived from world seed, tick and emitter ID. Motion is presentation-time.
`data/common/particles/` includes motes, rain, snow, splashes and waterfall
spray. `test/rendering/particle_determinism_test.cpp` covers descriptors
and live traversal against reference bytes. `client/rendering/RenderGraph.h`
composites particles and lightning after temporal resolve.

**Target and work**

15. **Bounded effects** follows 8, 10, 12 and 14. Blender supplies effect
    anchors, profile meshes, atlas references and grouped event bindings.
    Lum maps `luminumbra.effect_set.v1` rows (biome, site or contact key,
    existing `luminumbra.particle_emitter.v1` template, rate, lifetime,
    wind, light mask, blend, priority, quota and sound) to pooled emitters.
    Assign IDs from stable site order. Coalesce contact bursts and retire
    spray with the parent fall. Keep grouped audio independent of particle
    count. Reserve 32,768 instances for weather and 8,192 for contact/spray.
    Cap ambient effects at 4,096 per visible biome and 24,576 combined.
    Use stable priority then ID for overflow. Keep total emitters ≤256,
    p95 ≤0.2 ms CPU and ≤0.5 ms GPU. Cosmetic effects have no damage,
    persistent state or authority. Limit opaque-looking effects (alpha
    ≥0.5) to ≤5% of the route mask. Keep night and edge contrast gates.
    Change the seed input, keep an extinct spray source alive and flood
    quotas to force separate failures. Fix and replay 120 frames twice at
    1/60 s with fixed seed, tick, exposure, camera, wind and history reset.
    Require identical ordered descriptor and packed instance hashes and
    identical per-frame RGBA hashes on the pinned software renderer.
    A second seed must change a populated frame. Compare other GPUs by
    masks and budgets, never by cross-driver byte equality.
16. **Combined qualification** follows 1–15. Lum publishes
    `luminumbra.content_evidence.v1` tying each gate to the same snapshot,
    dependencies, route and renderer. Blender supplies the final approved
    manifest and GLB set. Run the whole matrix, then one continuous journey
    from a sunny woodland through rain, waterfall, cave and occupied night
    shore. Include return travel, load/unload, dam and reopen, visual toggle,
    null audio and save/reopen. Deliberately omit a contributing pass,
    exceed the frame ceiling and use a stale pack digest. Each must refuse
    qualification. Require complete correlated timings, no capacity overflow,
    repeatable decisions, all route, night and audio checks, and no change
    in authoritative state from cosmetic toggles. Store manual visual and
    listening review separately. A passing render cannot waive a failed
    detector. The evidence format has no save impact.
