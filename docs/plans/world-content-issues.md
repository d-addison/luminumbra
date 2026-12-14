# Atlas world content issues

These are the filed issues for the [world content plan](world-content-layers.md),
in that plan's delivery order. The first issue has a reference implementation in this
change. All other work is proposed.

## 1. Validate Atlas palette and scatter bindings against a versioned kit (#2245)

**Suggested milestone** v0.3.3

Give Lum a headless snapshot loader for the Blender producer's stable parts,
per-part sound IDs, material/acoustic versions and ordered GLB chains. Keep
the mapping separate from worldgen. Include a synthetic kit that exercises
the real first-match atlas without installing assets.

**Acceptance criteria**

- [ ] Build `world_content_kit_test` and pass CTest `WorldContentKit`. All 9 rows, 36 surface slots and 18 scatter uses resolve by kind.
- [ ] A renamed tuft, missing or corrupt GLB, ambiguous JSON, bad version, LOD gap or sound override fails before publication. Restoring the reviewed snapshot passes.
- [ ] The independent SHA-256 covers row order, mappings, sound IDs and file hashes. Formatting changes preserve it. No startup work, preset diff or save change.

## 2. Qualify the producer exporter and freeze reference workloads (#2246)

**Suggested milestone** v0.3.3

After 1, compare repository Blender 5.2.4 LTS with the producer's 5.2.5 LTS
using identical inputs. The producer exports and validates snapshots. Lum
checks compiled readback and captures reference performance. Keep the
existing pin until a separate compatibility decision.

**Acceptance criteria**

- [ ] Two exports per profile of a prop, plant and rig reproduce within profile. Compare axes, units, sockets, material and sound IDs, LODs, skin and clips across profiles.
- [ ] An incorrect exporter receipt and displaced socket fail. Record build identities, corrected readback and the agreed supported profiles.
- [ ] Pin machine, renderer, settings, routes, camera, seeds and capture recipe for forest, coast, falls and cave. Include oblique foliage overdraw and source-frame GPU timings.

## 3. Admit part acoustics and bound spatial audio (#2247)

**Suggested milestone** v0.3.4

After 1–2, join producer sound bindings to Lum bank metadata and biome
response. Carry one voice identity across visual LODs. Test binaural
positioning in the first mix, optional recordings and the null backend.

**Acceptance criteria**

- [ ] Reject unsupported acoustic versions, orphan events and per-LOD sound changes. Preserve the voice across a valid swap. Wetness varies at fixed roughness.
- [ ] At 48 kHz and 480 frames per callback, cap 1,024 logical and 64 rendered sources. The 65th audible source exercises deterministic priority and retains traversal cues.
- [ ] Require p99 callback ≤5 ms, no underruns or callback allocations and unchanged replay with silent audio. Reuse this test for each content set.

## 4. Select ground cover from the active biome without increasing draw cost (#2248)

**Suggested milestone** v0.3.4

After 2–3, import at least two producer variations per scatter key. Compile
`cover.v1` tables once and drive GPU and CPU placement from the same keyed
candidates, terrain triangle support, density and wind data.

**Acceptance criteria**

- [ ] Wrong-biome plants, missing wind weights and stale support fail. Rebuilds, eviction and worker order preserve placements outside changed chunks.
- [ ] All nine keys appear in eligible fixtures. Roots drift ≤1 mm. Keep tall plants off the spawn route and group rustles by source.
- [ ] Keep ≤8,192 candidates per chunk, ≤262,144 instances and the ≥100,000 in-ring reference. Each of 32 measured draws per phase stays ≤0.6 ms GPU.

## 5. Gate canopy meshes, wind and impostors on silhouette and fill cost (#2249)

**Suggested milestone** v0.3.4

After 4, add versioned canopy role bindings. Blender supplies leaf-preserving
variants, bake views and sounds. Lum measures compiled meshes, bakes atlases,
batches impostors and handles temporal history and shadows.

**Acceptance criteria**

- [ ] Reject reversed error order, blank or flipped tiles and doubled far draws. New tree levels stay within 12k/6k/2k triangles and a two-triangle impostor.
- [ ] Projected switch error ≤2 px and per-view silhouette intersection over union ≥0.90. Check both travel directions, grounded wind and continuous sound.
- [ ] At 16,000 trees hold ≤24 draws and ≤60 million triangles. No p95 increase in G-buffer time or shaded fragments at ground, aerial or oblique poses.

## 6. Show biomass depletion and regrowth from existing plant state (#2250)

**Suggested milestone** v0.3.4

After 4, have Blender supply grazed, recovering and healthy variants. Lum
consumes a read-only plant snapshot and selects by species and biomass
band. Retain clear harvest cues and the existing simulation roster.

**Acceptance criteria**

- [ ] A constant full-growth visual fails a graze/rest trace. Corrected output follows depletion and recovery and matches after reload.
- [ ] The visual toggle leaves soil, irrigation, grazing and replay hashes unchanged. No field pages or additional contact voices per blade.
- [ ] Apply ≤256 dirty changes per frame and ≤0.15 ms p95 CPU. Preserve the forest and ground-cover limits.

## 7. Verify terrain layer identity and near-to-far continuity (#2251)

**Suggested milestone** v0.3.4

After 1–3 and 5, use producer material samples and acoustic classes to bind
the four Atlas surface roles to Lum registry bytes. Compile texture, normal
and repeat-scale metadata. Expose readback for cuts and underwater beds.

**Acceptance criteria**

- [ ] Swap two material IDs, rescale by 20% and shift a seam. Each fails its own check. Corrected readback resolves 36/36 slots with unchanged material bytes.
- [ ] Require texel density within 5%, linear seam error ≤2/255 and normal dot ≥0.99. Preserve calibrated albedo and dry/wet footfall selection.
- [ ] Cap blends at four contributors, extra textures at 64 MiB and added p95 GPU at 0.25 ms. Keep terrain pins and traversal unchanged.

## 8. Carry authored emission into lighting and measure readable nights (#2252)

**Suggested milestone** v0.3.5

After 3 and 7, accept producer emission masks, glow profiles and hum bindings.
Lum carries them through the authored material path, controls aether response
and selects nearby landmark lights.

**Acceptance criteria**

- [ ] Reject intensity 9, a missing mask and ordinary soil glow. A fixed 0/1/3/8 sweep is monotone and LOD emission jumps stay ≤10%.
- [ ] Every night and cave view retains ≥1.5 luminance contrast on ≥95% of marked step pairs and <1% clipped route pixels. Reject a washed-out route.
- [ ] Use ≤8 unshadowed lights within 6 m radius each, ≤0.25 ms added p95 GPU, restrained pulses and no hum masking footsteps. Preserve the field hash.

## 9. Derive watertight water bodies from generated and live levels (#2253)

**Suggested milestone** v0.3.5

After 7–8, add coordinate-level diagnostics beside the terrain report. Lum
derives sea, lake, river and edited pool volumes from the relevant source,
then renders exposed surfaces and locates bank sounds. Blender supplies
material samples and flow conventions.

**Acceptance criteria**

- [ ] Missing faces, reversed flow and a 2 mm level offset fail. Closed edges have two opposite uses, volume is positive and level error ≤1 mm against the matching observation.
- [ ] Cross near/far and edited tile seams. Verify a dry below-sea cave, correct immersion, readable crossings, independent wetness and no solver or save changes.
- [ ] Limit rebuilds to two dirty tiles per frame, added p95 CPU to 0.25 ms and GPU to 0.6 ms within the shared upload policy.

## 10. Synchronize waterfall sheets, spray and roar to one site (#2254)

**Suggested milestone** v0.3.5

After 9, bind producer sheet and foam profiles to Lum's generated waterfall
sites. Keep live water and support changes separate from the original
survey identity.

**Acceptance criteria**

- [ ] Record Mountains seed, lattice, sorted digest, count and maximum drop. Reconcile the reported 99 sites and 10.77 m before pinning. Include a perched outlet and dry control.
- [ ] A missing site and stale roar fail. Dam, reopen and remove support. Require synchronized sheet, spray and audio response without changing generated identity.
- [ ] Keep landing zones visible. Cap visible sheets at 32 with stable ties, added p95 GPU at 0.2 ms and spray inside the shared pool.

## 11. Prove cave entrances have a walkable way back (#2255)

**Suggested milestone** v0.3.5

After 9, have Lum derive a route and socket graph from existing cave density,
water and collision. Classify scenic shafts separately. Supply local frames
and free-space envelopes to the producer via manifests.

**Acceptance criteria**

- [ ] A blocked edge and flooded exit fail the advertised route. Repaired graphs reproduce in reverse order and across near/far handoff.
- [ ] Prove ≥20 m dry out-and-back travel in both Caverns and Cave Dense across the seed matrix. Every promoted entrance passes a controller sweep with ≤50° slope and ≥0.10 m extra headroom.
- [ ] Survey at most one new 32 m cube per scheduling step off-thread. Preserve old terrain pins. Any required carving change goes through a separately scoped generation revision.

## 12. Fit cave dressing without blocking passages (#2256)

**Suggested milestone** v0.3.5

After 8 and 11, Blender delivers ceiling, wall and floor assets with sockets,
clearance, drip sounds and luminous variants. Lum validates anchors, tests
the swept route and retires unsupported parts on edits.

**Acceptance criteria**

- [ ] A rotated socket, blocked return path and removed roof trigger refusal or retirement. Corrected attachment error ≤2 cm and ≤5° with every accepted edge intact.
- [ ] Verify room response against outdoor reverb, no orphan lights or voices and the same night thresholds. Keep cosmetic dressing out of saves.
- [ ] Bound visible clusters to 32, combined cave adoption to 0.2 ms p95 CPU and additional GPU to 0.25 ms.

## 13. Qualify creature bodies and gaits before habitat placement (#2257)

**Suggested milestone** v0.4.0

After 2, 3 and 5, the producer reworks body variations, rigging and gait
from published species measurements. Lum evaluates imported animation,
extreme proportions and sound markers. Keep motion approval separate from
successful export.

**Acceptance criteria**

- [ ] Sliding feet, missing gait sources, a bad weight and a 129-joint input fail. Count ancestors, require ≤4 influences with weight sums within 0.0001 of unity and ≤12k/6k/2k triangles.
- [ ] Sample two strides at 120 Hz. Horizontal drift and vertical error each ≤2 cm during stance. Cadence and duty factor match cited speed-specific bounds. Check idle, loops, flight profiles and one contact event per step.
- [ ] Require producer motion review, ≤32 detailed evaluations per frame and ≤0.75 ms p95 added GPU. Rig availability cannot control gameplay existence.

## 14. Bound authoritative wildlife by habitat and route clearance (#2258)

**Suggested milestone** v0.4.0

After 6, 9, 11 and 13, Lum separates cosmetic sightings from fixed-tick
admission. Resolve habitat allowlists, explicit generalists, time windows,
group budgets and cross-cell arbitration including births and migration.

**Acceptance criteria**

- [ ] Reject wrong-biome species, border crowding, submerged nests and spawn predators. Include positive fixtures for every biome and preserve approach sounds and a passing lane.
- [ ] Enforce 12 m spawn exclusion, 64 m predator exclusion, ≤6 individuals including ≤1 predator per 64 m square and ≤24 active within 96 m per player. Additional CPU ≤0.5 ms p95 per tick.
- [ ] Require scoped authority revision, persistence decision, historical-selector coverage, replay, save/reopen, reversed activation and headless parity before enabling gameplay.

## 15. Reproduce particle frames and enforce effect quotas (#2259)

**Suggested milestone** v0.4.0

After 8, 10, 12 and 14, bind producer anchors and grouped events to Lum's
existing emitter pool. Select by biome, site and contact with deterministic
overflow priority and parent retirement.

**Acceptance criteria**

- [ ] Catch a changed seed, stale spray and excess quota. Two 120-frame fixed-step runs match descriptor, instance and pinned software-renderer pixel hashes frame by frame. Different seeds change a populated frame.
- [ ] Stay within 256 emitters and 65,536 particles. Reserve 32,768 for weather and 8,192 for contacts/spray. Ambient ≤4,096 per visible biome and ≤24,576 total.
- [ ] Limit route coverage at alpha ≥0.5 to 5%, p95 CPU to 0.2 ms and GPU to 0.5 ms. Keep night contrast, grouped audio and replay parity.

## 16. Qualify the combined Atlas content snapshot (#2260)

**Suggested milestone** v0.4.0

After 1–15, join producer approvals and Lum evidence by digest. Compare the
combined pack to the approved baseline on the pinned routes and all preset
and seed combinations. Include an uninterrupted woodland-to-shore journey,
edits, weather, caves and a night return.

**Acceptance criteria**

- [ ] Missing pass timings, a stale digest and an over-budget frame distribution each refuse qualification. Keep terrain and replay checks green through load, unload, re-entry and cosmetic toggles.
- [ ] Run three paired 1080p captures per route with 120 warm-up and 600 measured frames. Worst p95 ≤16.67 ms and p99 ≤20 ms, neither regressing >2%. Preserve the individual CPU, GPU and audio limits.
- [ ] Attach traversal, night, overload, null audio, save/reopen and motion evidence. Record separate image and listening review and identify the previous approved snapshot for rollback.
