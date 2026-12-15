# Generated roadmap and dependency map

This file is generated. Do not edit it by hand.

Regenerate it from live GitHub data with:

```
python3 -B tools/roadmap/generate_roadmap.py
```

Verify that it is current with `python3 -B tools/roadmap/generate_roadmap.py --check`. The hand-written [coordinated roadmap](roadmap.md) records objectives and release state; this file records the dependency structure declared in issue bodies ("Depends on", "Blocked by", "Requires", "After", "Stacked on"; "Part of" is a parent link and never blocks). Closed blockers are satisfied and do not count. A milestone with little dependency information shows a short critical path because the edges are undeclared, not because the work is independent.

## Milestones

Chain columns count issues: "inside" uses only blockers in the same milestone; "ending here" is the longest chain, across milestones, that finishes in this one.

| Milestone | Kind | Open | Closed | No dependency info | Chain inside | Chain ending here |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| v0.3.3 — Distant creatures and far-world binding | version | 21 | 58 | 11 | 2 | 2 |
| v0.3.4 — Distant-world verification and hardening | version | 42 | 81 | 17 | 4 | 5 |
| v0.3.5 — Engine/SDK foundations and separation | version | 24 | 19 | 3 | 4 | 9 |
| v0.4.0 — Continuing-world multiplayer | version | 13 | 2 | 2 | 4 | 11 |
| v0.4.5 — Modding platform and authoring | version | 8 | 2 | 4 | 2 | 4 |
| v0.5.0 — Environmental audio | version | 16 | 0 | 1 | 5 | 8 |
| v0.6.0 — Dynamic motion history | version | 16 | 0 | 0 | 7 | 8 |
| v0.7.0 — Rendering foundation — provisional | version | 8 | 0 | 4 | 2 | 2 |
| v0.8.0 — Reconstruction, latency, profiling and optimization — provisional | version | 12 | 0 | 10 | 1 | 1 |
| v0.9.0 — Lighting and effects — provisional | version | 24 | 0 | 0 | 7 | 8 |
| v1.0.0 — Stable release | version | 15 | 0 | 2 | 5 | 8 |
| Body controller A — intent core, biped, combat handling, prediction | track | 9 | 0 | 8 | 1 | 1 |
| Body controller B — creature bodies, possession and mounting, active ragdoll | track | 7 | 0 | 6 | 1 | 1 |
| Engineering tooling & release automation | track | 25 | 30 | 24 | 1 | 1 |

## Milestone dependency map

Each edge points from the milestone holding a blocking open issue to the milestone holding the blocked issue; the label is the number of issue edges. Dotted edges are inversions (the blocker is in a later version). Edges inside one milestone are not drawn.

```mermaid
graph LR
  m11["v0.3.3 (21 open)"]
  m12["v0.3.4 (42 open)"]
  m2["v0.3.5 (24 open)"]
  m3["v0.4.0 (13 open)"]
  m13["v0.4.5 (8 open)"]
  m4["v0.5.0 (16 open)"]
  m5["v0.6.0 (16 open)"]
  m6["v0.7.0 (8 open)"]
  m7["v0.8.0 (12 open)"]
  m8["v0.9.0 (24 open)"]
  m14["v1.0.0 (15 open)"]
  m16["Body controller A (9 open)"]
  m17["Body controller B (7 open)"]
  m15["Engineering tooling & release automation (25 open)"]
  m11 -->|11| m12
  m11 -->|2| m2
  m11 -->|2| m3
  m12 -->|3| m2
  m12 -->|8| m3
  m12 -->|1| m14
  m2 -->|13| m3
  m2 -->|3| m13
  m2 -->|1| m4
  m2 -->|1| m5
  m2 -->|2| m8
  m2 -->|2| m14
  m3 -->|2| m14
  m13 -->|3| m14
  m5 -->|2| m8
  m6 -->|6| m8
  m16 -->|1| m14
  m17 -->|1| m14
```

| From | To | Edges |
| --- | --- | ---: |
| v0.3.3 | v0.3.4 | 11 |
| v0.3.3 | v0.3.5 | 2 |
| v0.3.3 | v0.4.0 | 2 |
| v0.3.4 | v0.3.5 | 3 |
| v0.3.4 | v0.4.0 | 8 |
| v0.3.4 | v1.0.0 | 1 |
| v0.3.5 | v0.4.0 | 13 |
| v0.3.5 | v0.4.5 | 3 |
| v0.3.5 | v0.5.0 | 1 |
| v0.3.5 | v0.6.0 | 1 |
| v0.3.5 | v0.9.0 | 2 |
| v0.3.5 | v1.0.0 | 2 |
| v0.4.0 | v1.0.0 | 2 |
| v0.4.5 | v1.0.0 | 3 |
| v0.6.0 | v0.9.0 | 2 |
| v0.7.0 | v0.9.0 | 6 |
| Body controller A | v1.0.0 | 1 |
| Body controller B | v1.0.0 | 1 |

## Critical path

The longest open blocking chain has 11 issues. Each issue is blocked by the one above it.

1. #2246 [v0.3.3] Qualify the producer exporter and freeze reference workloads
2. #2247 [v0.3.4] Admit part acoustics and bound spatial audio
3. #2248 [v0.3.4] Select ground cover from the active biome without increasing draw cost
4. #2249 [v0.3.4] Gate canopy meshes, wind and impostors on silhouette and fill cost
5. #2251 [v0.3.4] Verify terrain layer identity and near-to-far continuity
6. #2252 [v0.3.5] Carry authored emission into lighting and measure readable nights
7. #2253 [v0.3.5] Derive watertight water bodies from generated and live levels
8. #2255 [v0.3.5] Prove cave entrances have a walkable way back
9. #2256 [v0.3.5] Fit cave dressing without blocking passages
10. #2259 [v0.4.0] Reproduce particle frames and enforce effect quotas
11. #2260 [v0.4.0] Qualify the combined Atlas content snapshot

Latest version milestone: v1.0.0 (15 open issues).

### Deepest chain ending in each milestone

- **v0.3.3 — Distant creatures and far-world binding**: 2 issues
  - #2246 [v0.3.3] Qualify the producer exporter and freeze reference workloads
  - #2370 [v0.3.3] Luminumbra parts library: pinned kit storage, admission CI and the first production kit
- **v0.3.4 — Distant-world verification and hardening**: 5 issues
  - #2246 [v0.3.3] Qualify the producer exporter and freeze reference workloads
  - #2247 [v0.3.4] Admit part acoustics and bound spatial audio
  - #2248 [v0.3.4] Select ground cover from the active biome without increasing draw cost
  - #2249 [v0.3.4] Gate canopy meshes, wind and impostors on silhouette and fill cost
  - #2251 [v0.3.4] Verify terrain layer identity and near-to-far continuity
- **v0.3.5 — Engine/SDK foundations and separation**: 9 issues
  - #2246 [v0.3.3] Qualify the producer exporter and freeze reference workloads
  - #2247 [v0.3.4] Admit part acoustics and bound spatial audio
  - #2248 [v0.3.4] Select ground cover from the active biome without increasing draw cost
  - #2249 [v0.3.4] Gate canopy meshes, wind and impostors on silhouette and fill cost
  - #2251 [v0.3.4] Verify terrain layer identity and near-to-far continuity
  - #2252 [v0.3.5] Carry authored emission into lighting and measure readable nights
  - #2253 [v0.3.5] Derive watertight water bodies from generated and live levels
  - #2255 [v0.3.5] Prove cave entrances have a walkable way back
  - #2256 [v0.3.5] Fit cave dressing without blocking passages
- **v0.4.0 — Continuing-world multiplayer**: 11 issues
  - #2246 [v0.3.3] Qualify the producer exporter and freeze reference workloads
  - #2247 [v0.3.4] Admit part acoustics and bound spatial audio
  - #2248 [v0.3.4] Select ground cover from the active biome without increasing draw cost
  - #2249 [v0.3.4] Gate canopy meshes, wind and impostors on silhouette and fill cost
  - #2251 [v0.3.4] Verify terrain layer identity and near-to-far continuity
  - #2252 [v0.3.5] Carry authored emission into lighting and measure readable nights
  - #2253 [v0.3.5] Derive watertight water bodies from generated and live levels
  - #2255 [v0.3.5] Prove cave entrances have a walkable way back
  - #2256 [v0.3.5] Fit cave dressing without blocking passages
  - #2259 [v0.4.0] Reproduce particle frames and enforce effect quotas
  - #2260 [v0.4.0] Qualify the combined Atlas content snapshot
- **v0.4.5 — Modding platform and authoring**: 4 issues
  - #72 [v0.3.5] Refresh architecture and SDK roadmap for the single implementation approval
  - #73 [v0.3.5] Introduce native module lifecycle and deterministic scheduling contracts
  - #75 [v0.3.5] Register configuration, content and authoritative state through engine interfaces
  - #106 [v0.4.5] Establish script and component authoring without engine recompilation
- **v0.5.0 — Environmental audio**: 8 issues
  - #72 [v0.3.5] Refresh architecture and SDK roadmap for the single implementation approval
  - #73 [v0.3.5] Introduce native module lifecycle and deterministic scheduling contracts
  - #75 [v0.3.5] Register configuration, content and authoritative state through engine interfaces
  - #79 [v0.3.5] Enforce game-free engine targets, headers, content and startup in CI
  - #89 [v0.5.0] Verify audio decoding, routing and graph teardown without devices
  - #86 [v0.5.0] Implement diffuse RT60 reverb with allocation-free DSP
  - #88 [v0.5.0] Qualify bounded thunder reflections, absorption and propagation timing
  - #2443 [v0.5.0] Run owner listening acceptance on two devices with captured process output
- **v0.6.0 — Dynamic motion history**: 8 issues
  - #72 [v0.3.5] Refresh architecture and SDK roadmap for the single implementation approval
  - #73 [v0.3.5] Introduce native module lifecycle and deterministic scheduling contracts
  - #75 [v0.3.5] Register configuration, content and authoritative state through engine interfaces
  - #79 [v0.3.5] Enforce game-free engine targets, headers, content and startup in CI
  - #90 [v0.6.0] Track previous rendered transforms and bone palettes
  - #91 [v0.6.0] Add per-resource history validity and depth disocclusion
  - #2457 [v0.6.0] Capture the reset matrix on native hardware
  - #92 [v0.6.0] Qualify temporal quality, bounded history and performance
- **v0.7.0 — Rendering foundation — provisional**: 2 issues
  - #93 [v0.7.0] Select and deliver a production rendering backend
  - #1414 [v0.7.0] Carry GPU profiling to the production backend: per-pass queries, PIX GPU captures on D3D12, RenderDoc and Nsight on Vulkan
- **v0.9.0 — Lighting and effects — provisional**: 8 issues
  - #72 [v0.3.5] Refresh architecture and SDK roadmap for the single implementation approval
  - #73 [v0.3.5] Introduce native module lifecycle and deterministic scheduling contracts
  - #75 [v0.3.5] Register configuration, content and authoritative state through engine interfaces
  - #79 [v0.3.5] Enforce game-free engine targets, headers, content and startup in CI
  - #90 [v0.6.0] Track previous rendered transforms and bone palettes
  - #91 [v0.6.0] Add per-resource history validity and depth disocclusion
  - #2472 [v0.9.0] Integrate NRD denoising once the first RT effect exists
  - #102 [v0.9.0] Qualify optional hybrid ray tracing and denoising
- **v1.0.0 — Stable release**: 8 issues
  - #72 [v0.3.5] Refresh architecture and SDK roadmap for the single implementation approval
  - #73 [v0.3.5] Introduce native module lifecycle and deterministic scheduling contracts
  - #75 [v0.3.5] Register configuration, content and authoritative state through engine interfaces
  - #79 [v0.3.5] Enforce game-free engine targets, headers, content and startup in CI
  - #80 [v0.4.0] Capture and restore versioned complete runtime checkpoints
  - #81 [v0.4.0] Admit first-time players to continuing authoritative worlds
  - #85 [v0.4.0] Qualify live GNS transport and bounded multiplayer fault/load behavior
  - #2417 [v1.0.0] Freeze the network protocol with same-minor negotiation

## Milestone details

### v0.3.3 — Distant creatures and far-world binding

21 open, 58 closed.

- #131 Stream volumetric coarse SDF tiers to a 16 km view radius with distant cave interiors
- #132 Bake terrain edits into every far tier and persist the far authority overlay
- #133 Measure, propose and enforce far-tier residency and streaming budgets (blocks #141)
- #135 Track persistent active regions with ranked cadence, freeze and save-on-evict (blocks #136, #138, #140)
- #137 Persist creatures and simulate distant wildlife coarsely with promotion (blocks #140)
- #251 Defer DS S8a (strict distant policy and distant creatures) to v0.3.1 (blocked by #242 (pull request); blocks #1942)
- #301 Coarse-creature persistence: controller stamping must not push valid near-limit legacy saves over the byte cap
- #316 Distant simulation S8-F: exact corner traversal and reachable cadence regressions
- #331 Far-world saved binding: bound committed acquisition, identity-preserving retry token, incremental residency polling
- #362 Distant-policy adoption: config NUL refusal, peer content-identity admission, fixture-hash marker exclusion
- #471 Keep region eviction and water authority independent of streaming residency
- #629 Plant persistence: restore entity identity and grazing state, replace roster on reload (design first)
- #1169 [title withheld by public-tree rules]
- #1413 GPU-side frame evidence on OpenGL: per-pass GPU timestamps, named passes, RenderDoc and Nsight recipe (blocks #1419)
- #1415 Far LOD: submit far-ladder tiles from a pooled buffer with multi-draw indirect and no per-tile GL queries (part of #404; blocks #1419)
- #2202 Moonlit ground ships at ~0.7x daylight to pass the moon-night gate; restore a darker night look
- #2246 Qualify the producer exporter and freeze reference workloads (blocks #2247, #2248, #2251, #2257, #2260, #2370, #2371)
- #2330 Settled Ladder sessions report latest_target_ready=false, so the native ladder baseline is refused
- #2335 Ladder cold admission takes minutes and misses the cold-fill deadline
- #2336 Far-world refreshes during live play stall the render thread for hundreds of milliseconds
- #2370 Luminumbra parts library: pinned kit storage, admission CI and the first production kit (blocked by #2246; blocks #2371)

No dependency info (11 of 21): #131, #132, #301, #316, #331, #362, #629, #2202, #2330, #2335, #2336.

### v0.3.4 — Distant-world verification and hardening

42 open, 81 closed.

- #65 Investigate white ground patches in settled native scene
- #66 Investigate purple shadows in settled native scene
- #69 Resolve or qualify the intermittent server-load crash independently
- #109 Classify the high-view live-to-distant terrain material seam
- #129 Measure per-system simulation tick budgets on representative worlds (blocks #141)
- #136 Host wind, weather and aether ambience as stateful world-anchored pages (blocked by #135 [v0.3.3]; blocks #138)
- #138 Run plants and water in distant active regions under bounded cadence and budget (blocked by #135 [v0.3.3], #136; blocks #141)
- #140 Fold distant-simulation state into world hashes and expose a region diagnostic panel (blocked by #135 [v0.3.3], #137 [v0.3.3]; blocks #141)
- #141 Qualify expanded v0.3 acceptance and enforce engine simulation and residency budgets (blocked by #129, #133 [v0.3.3], #138, #140)
- #505 Retain matched Windows graphics crash evidence before fixture cleanup
- #508 Repair recovery durability, ledger versioning and regional admission contracts
- #533 Add the withheld water work-envelope symbols (cursor hash binding landed; timeout qualification in #501)
- #595 Normalize the selected Windows Python path before Bash invocation
- #704 Ground objects: settle on edited terrain without depending on streaming residency
- #834 Persist exclusive foliage completion evidence in the active-region ledger (part of #478)
- #835 Count source-injected water depth in mesh cadence and calm time
- #873 Canopy shadows are orange-brown and blotchy; there is a harsh dusk shadow wedge in fog
- #1418 Far LOD: compact quantised far-tile vertices and meshoptimizer vertex-cache ordering (part of #133)
- #1419 Rendering: two-pass GPU Hi-Z occlusion culling with indirect-count draws (blocked by #1413 [v0.3.3], #1415 [v0.3.3]; part of #404)
- #1421 Rendering: render-graph dead-pass pruning and transient render-target reuse (part of #404)
- #1422 Perf: long high-speed traversal soak run with bounded memory, residency and frame-time drift (part of #133)
- #1521 Small visual defects from the 11-30 audit
- #1522 Waterfalls do not render at their detected sites, and the survey finds no live water
- #1582 Regional storms stall at large world coordinates after the game-hour time scale (blocked by #1554 (pull request))
- #1870 Add a client storm quit/reload scenario for the stateful ambience epic (part of #136)
- #1871 Add a tour-bundle producer scenario for persistent active regions (part of #135)
- #1873 Add deterministic detectors for the fog wedge, floating dots, snow streaks and canopy shadows (part of #873, #1521)
- #1875 Add a power-loss recovery qualification lane for the durability epic (part of #508)
- #1942 Bind the simulation content identity into network session and replay admission (blocked by #251 [v0.3.3])
- #2009 Review follow-ups from #1965
- #2184 Qualification evidence: git status hang on Windows UCRT64 cost a full lane rerun; diagnose, no timeout raise
- #2227 Complete canonical native qualification workloads and fixture identities
- #2228 Qualify moving-residency determinism over the contracted 20 km route
- #2247 Admit part acoustics and bound spatial audio (blocked by #2246 [v0.3.3]; blocks #2248, #2251, #2252, #2257, #2260)
- #2248 Select ground cover from the active biome without increasing draw cost (blocked by #2246 [v0.3.3], #2247; blocks #2249, #2250, #2260)
- #2249 Gate canopy meshes, wind and impostors on silhouette and fill cost (blocked by #2248; blocks #2251, #2257, #2260)
- #2250 Show biomass depletion and regrowth from existing plant state (blocked by #2248; blocks #2258, #2260)
- #2251 Verify terrain layer identity and near-to-far continuity (blocked by #2246 [v0.3.3], #2247, #2249; blocks #2252, #2253, #2260)
- #2369 Fix the default-seed world anomalies found by the headless sweep
- #2377 Review production mesh vertex/index capacities against dense far terrain
- #2404 Make boot river water preparation deterministic under Clang 18 (FastNoise AVX2) (part of #471; blocks #2419)
- #2432 Add review cameras, sharded multi-seed CI and a heatmap to the world anomaly sweep

No dependency info (17 of 42): #65, #66, #69, #109, #505, #533, #595, #704, #835, #1522, #2009, #2184, #2227, #2228, #2369, #2377, #2432.

### v0.3.5 — Engine/SDK foundations and separation

24 open, 19 closed.

- #72 Refresh architecture and SDK roadmap for the single implementation approval (blocks #73, #106)
- #73 Introduce native module lifecycle and deterministic scheduling contracts (blocked by #72; blocks #75, #77, #142, #2230)
- #75 Register configuration, content and authoritative state through engine interfaces (blocked by #73; blocks #79, #104, #105, #106)
- #76 Establish shared UI focus, capture, cursor and navigation services (blocks #77)
- #77 Provide typed commands, console help/history and bounded logs (blocked by #73, #76; blocks #78, #106)
- #78 Register inspection panels, truthful profiling and local capture bundles (blocked by #77; blocks #2428)
- #79 Enforce game-free engine targets, headers, content and startup in CI (blocked by #75; blocks #80, #83, #84, #89, #90, #103, #2415)
- #104 Provide optional channel-neutral field simulation services (blocked by #75; blocks #103)
- #105 Expose reusable resource, lifecycle and AI behavior building blocks (blocked by #75)
- #142 Provide scheduled game-event mechanisms (blocked by #73)
- #143 Preserve scene placement when compiling static glTF meshes (blocks #144)
- #144 Normalize skin imports and preserve animation interpolation (blocked by #143; blocks #146, #147)
- #146 Add Blender geometry authoring through installed tools (blocked by #144)
- #147 Preserve inline texture alpha coverage at authored cutoffs (blocked by #144)
- #1603 Rename Rml_UIManager to follow the type naming standard
- #1604 Rename SHIELD_WorldSystem to follow the type naming standard
- #2230 Export linkable engine runtime targets and build game-free hosts (blocked by #73)
- #2231 Refresh extraction compatibility fixtures for both host physics paths and current preset identities
- #2252 Carry authored emission into lighting and measure readable nights (blocked by #2247 [v0.3.4], #2251 [v0.3.4]; blocks #2253, #2256, #2259, #2260)
- #2253 Derive watertight water bodies from generated and live levels (blocked by #2251 [v0.3.4], #2252; blocks #2254, #2255, #2258, #2260)
- #2254 Synchronize waterfall sheets, spray and roar to one site (blocked by #2253; blocks #2259, #2260)
- #2255 Prove cave entrances have a walkable way back (blocked by #2253; blocks #2256, #2258, #2260)
- #2256 Fit cave dressing without blocking passages (blocked by #2252, #2255; blocks #2259, #2260)
- #2371 Move the parts-library generator sources into Luminumbra (blocked by #2246 [v0.3.3], #2370 [v0.3.3])

No dependency info (3 of 24): #1603, #1604, #2231.

### v0.4.0 — Continuing-world multiplayer

13 open, 2 closed.

- #80 Capture and restore versioned complete runtime checkpoints (blocked by #79 [v0.3.5]; blocks #81, #82, #2416)
- #81 Admit first-time players to continuing authoritative worlds (blocked by #80, #84; blocks #85)
- #82 Reconnect identities through ordered catch-up and replication (blocked by #80; blocks #85)
- #83 Provide LAN discovery and a self-hostable public directory service (blocked by #79 [v0.3.5]; blocks #85)
- #84 Complete server-authoritative physical avatar input and prediction (blocked by #79 [v0.3.5]; blocks #81, #2233)
- #85 Qualify live GNS transport and bounded multiplayer fault/load behavior (blocked by #81, #82, #83; blocks #2233, #2417)
- #320 Bring regional foliage and water continuation within the 30 Hz tick budget so it can ship on by default
- #2232 Unify continuing-host admission with advertised connection endpoints
- #2233 Record matched engine and game multiplayer acceptance for each private preview (blocked by #84, #85)
- #2257 Qualify creature bodies and gaits before habitat placement (blocked by #2246 [v0.3.3], #2247 [v0.3.4], #2249 [v0.3.4]; blocks #2258, #2260)
- #2258 Bound authoritative wildlife by habitat and route clearance (blocked by #2250 [v0.3.4], #2253 [v0.3.5], #2255 [v0.3.5], #2257; blocks #2259, #2260)
- #2259 Reproduce particle frames and enforce effect quotas (blocked by #2252 [v0.3.5], #2254 [v0.3.5], #2256 [v0.3.5], #2258; blocks #2260)
- #2260 Qualify the combined Atlas content snapshot (blocked by #2246 [v0.3.3], #2247 [v0.3.4], #2248 [v0.3.4], #2249 [v0.3.4], #2250 [v0.3.4], #2251 [v0.3.4], #2252 [v0.3.5], #2253 [v0.3.5], #2254 [v0.3.5], #2255 [v0.3.5], #2256 [v0.3.5], #2257, #2258, #2259)

No dependency info (2 of 13): #320, #2232.

### v0.4.5 — Modding platform and authoring

8 open, 2 closed.

- #106 Establish script and component authoring without engine recompilation (blocked by #72 [v0.3.5], #75 [v0.3.5], #77 [v0.3.5]; blocks #2415, #2418)
- #299 Item drop: HUD document focus blocks the seed-drop key during normal play
- #734 Consume authored items: catalogue, seed drop, keyboard capture and saved inventory
- #1217 Modular tooling and modding framework (tracker) (blocks #2418)
- #2400 Region culture and ownership tags that select items, buildings and props
- #2401 Per-biome climate and soundscape parameters (blocked by #2402)
- #2402 Biome border blend widths and mixed scatter (blocks #2401)
- #2403 Cap concurrently loaded asset kits

No dependency info (4 of 8): #299, #734, #2400, #2403.

### v0.5.0 — Environmental audio

16 open, 0 closed.

- #86 Implement diffuse RT60 reverb with allocation-free DSP (blocked by #89, #2433; blocks #88, #2437, #2442, #2443)
- #87 Complete wind/rain audio loop lifecycle and smooth transitions (blocked by #89; blocks #2443)
- #88 Qualify bounded thunder reflections, absorption and propagation timing (blocked by #86, #89, #2434, #2436; blocks #2443)
- #89 Verify audio decoding, routing and graph teardown without devices (blocked by #79 [v0.3.5]; blocks #86, #87, #88, #2435, #2436, #2438, #2439, #2440, #2441, #2442)
- #2433 Qualify the external acoustics library for the audio module (blocks #86, #2434, #2435, #2436, #2441)
- #2434 Define the acoustic material table and classify dynamic bodies (blocked by #2433; blocks #88, #2436, #2437)
- #2435 Add full HRTF binaural spatialization with headphone and speaker modes (blocked by #89, #2433; blocks #2440, #2443)
- #2436 Apply library occlusion and transmission to positional sources (blocked by #89, #2433, #2434; blocks #88, #2443)
- #2437 Estimate the acoustic environment and drive reverb parameters (blocked by #86, #2434; blocks #2443)
- #2438 Add voice management and a stylised-cinematic mix policy (blocked by #89; blocks #2443)
- #2439 Add audio authoring schemas and a validator with a public synthetic pack (blocked by #89)
- #2440 Make audio settings truthful and recover from device changes (blocked by #89, #2435; blocks #2443)
- #2441 Add audio determinism, network and hygiene detectors (blocked by #89, #2433; blocks #2443)
- #2442 Add loudness and spectral regression on rendered audio (blocked by #86, #89; blocks #2443)
- #2443 Run owner listening acceptance on two devices with captured process output (blocked by #86, #87, #88, #2435, #2436, #2437, #2438, #2440, #2441, #2442)
- #2444 Proposal: positional voice chat as its own milestone

No dependency info (1 of 16): #2444.

### v0.6.0 — Dynamic motion history

16 open, 0 closed.

- #90 Track previous rendered transforms and bone palettes (blocked by #79 [v0.3.5], #2445, #2446, #2448; blocks #91, #2452, #2453, #2454, #2455, #2456, #2472)
- #91 Add per-resource history validity and depth disocclusion (blocked by #90, #2445; blocks #92, #2457, #2472)
- #92 Qualify temporal quality, bounded history and performance (blocked by #91, #2449, #2450, #2452, #2453, #2454, #2455, #2456, #2457)
- #2445 Add the GL-free history contract model and reset-reason taxonomy (blocks #90, #91, #2446, #2447, #2448, #2450)
- #2446 Define the upscaler-ready motion vector format and a machine-checkable schema (blocked by #2445; blocks #90, #2448, #2450, #2451)
- #2447 Tag every draw with a history class and check coverage in a render-pass inventory (blocked by #2445; blocks #2451)
- #2448 Add synthetic motion-history fixtures and a CPU reference (blocked by #2445, #2446; blocks #90, #2449, #2452, #2453, #2454)
- #2449 Add numeric ghosting thresholds on fixtures as CI gates (blocked by #2448; blocks #92, #2452, #2453, #2454, #2455, #2457)
- #2450 Bound history VRAM and assert it in tests (blocked by #2445, #2446; blocks #92)
- #2451 Write the transparency and glass motion plan (blocked by #2446, #2447; blocks #2455)
- #2452 Emit foliage motion vectors from consolidated sway (blocked by #90, #2448, #2449; blocks #92)
- #2453 Emit water motion vectors for waves and flow (blocked by #90, #2448, #2449; blocks #92)
- #2454 Emit particle motion vectors (blocked by #90, #2448, #2449; blocks #92)
- #2455 Implement transparency and glass motion from the plan (blocked by #90, #2449, #2451; blocks #92)
- #2456 Prove history is render-owned: simulation hashes are identical with history on and off (blocked by #90; blocks #92)
- #2457 Capture the reset matrix on native hardware (blocked by #91, #2449; blocks #92)

No dependency info (0 of 16): none.

### v0.7.0 — Rendering foundation — provisional

8 open, 0 closed.

- #93 Select and deliver a production rendering backend (blocks #102, #103, #1414, #2468)
- #94 Expose truthful capability-based graphics settings (blocks #2462)
- #95 Design and qualify longer views, depth precision and residency boundaries
- #96 Qualify backend/platform parity and scalable hardware tiers (blocks #101, #2462)
- #1410 Apply DirectStorage's batched, prioritised streaming design to residency budgets
- #1412 Tracker: what the free public PC GDK and GPU tooling offer the engine (PIX, DirectStorage, GameInput, GPU captures)
- #1414 Carry GPU profiling to the production backend: per-pass queries, PIX GPU captures on D3D12, RenderDoc and Nsight on Vulkan (blocked by #93)
- #2342 Static preview target fails to link: ShaderSource.cpp and BoundedConsoleSink.cpp missing from its sources

No dependency info (4 of 8): #95, #1410, #1412, #2342.

### v0.8.0 — Reconstruction, latency, profiling and optimization — provisional

12 open, 0 closed.

- #97 Qualify NVIDIA and cross-vendor reconstruction integrations
- #98 Integrate dynamic resolution with valid reconstruction history
- #99 Integrate and measure supported latency controls
- #100 Qualify optional frame generation after base-frame and UI prerequisites
- #128 Record per-frame render timing distributions, profiles, displays and traversal workloads
- #404 Acceptance: 120 fps on High and Ultra, 60 fps on Low at min-spec
- #610 Region-eviction ownership (#478): bound per-tick authority scans and no-edit save cost
- #1409 PIX on Windows timing captures and frame-phase markers for frame-time evidence
- #1449 Asynchronous autosave: write the save snapshot off the tick thread
- #2313 sky_lut_async_readback costs about 0.11 ms of CPU per frame on native hardware with no GPU gain
- #2367 Profiling: native timing evidence deferred from v0.3.3
- #2431 Resolve or explicitly mark unresolved GPU pass timers on software GL

No dependency info (10 of 12): #97, #98, #99, #100, #610, #1409, #1449, #2313, #2367, #2431.

### v0.9.0 — Lighting and effects — provisional

24 open, 0 closed.

- #101 Improve scalable raster lighting and shadows (blocked by #96 [v0.7.0], #2459, #2461, #2463; blocks #102)
- #102 Qualify optional hybrid ray tracing and denoising (blocked by #93 [v0.7.0], #101, #2468, #2469, #2470, #2471, #2472)
- #103 Provide bounded field-to-render effect extension interfaces (blocked by #79 [v0.3.5], #93 [v0.7.0], #104 [v0.3.5]; blocks #2474, #2475, #2476)
- #1420 Rendering: distant terrain sun shadows beyond the last cascade, plus amortised cascades on lower presets (part of #404)
- #2458 Write the lighting architecture decision record and quality tier table (blocks #2462, #2463)
- #2459 Build the lighting visual baseline and night-readability metrics (blocks #101, #2460, #2465)
- #2460 Run the look mockup round: three stylised looks, then the owner picks (blocked by #2459; blocks #2461)
- #2461 Add stylised art-direction knobs as a tested look model (blocked by #2460; blocks #101, #2465, #2476)
- #2462 Add the hardware capability model and the Low, High and Ultra-RT tiers (blocked by #94 [v0.7.0], #96 [v0.7.0], #2458; blocks #2468, #2469, #2476)
- #2463 Replace the 32-uniform light loop with clustered forward-plus local lights (blocked by #2458; blocks #101, #2464, #2467, #2476)
- #2464 Add a budgeted shadow atlas for a few shadowed local lights (blocked by #2463; blocks #2469, #2477)
- #2465 Add sky ambient irradiance and stable indirect light for caves and interiors (blocked by #2459, #2461; blocks #2466, #2467, #2471)
- #2466 Add raster reflections with probe fallback for water, wet surfaces and glass (blocked by #2465; blocks #2470, #2477)
- #2467 Integrate weather and storm lighting with the lightning strike record (blocked by #2463, #2465; blocks #2477)
- #2468 Manage acceleration structures behind the RHI for terrain, props and skinned meshes (blocked by #93 [v0.7.0], #2462; blocks #102, #2469, #2470, #2471)
- #2469 Add hybrid RT shadows with raster fallback parity (blocked by #2462, #2464, #2468; blocks #102, #2472, #2477)
- #2470 Add hybrid RT reflections with raster fallback (blocked by #2466, #2468; blocks #102, #2477)
- #2471 Add hybrid RT global illumination with ambient fallback (blocked by #2465, #2468; blocks #102, #2477)
- #2472 Integrate NRD denoising once the first RT effect exists (blocked by #90 [v0.6.0], #91 [v0.6.0], #2469; blocks #102, #2473, #2477)
- #2473 Add optional DLSS Ray Reconstruction on supported NVIDIA hardware (blocked by #2472)
- #2474 Add a generic field-to-effect sample effect that is not aether (blocked by #103)
- #2475 Enforce effect budgets, reproducibility and quotas (blocked by #103)
- #2476 Add lighting settings, tier presets and the light and effect submission API for mods (blocked by #103, #2461, #2462, #2463; blocks #2477)
- #2477 Qualify the lighting scene suite across Low, High and Ultra-RT tiers (blocked by #2464, #2466, #2467, #2469, #2470, #2471, #2472, #2476)

No dependency info (0 of 24): none.

### v1.0.0 — Stable release

15 open, 0 closed.

- #2414 Write the 1.0 compatibility charter for saves, mod API, ABI, protocol and CLI (blocks #2415, #2416, #2417, #2419, #2421, #2423)
- #2415 Freeze the public API and native ABI with a CI diff gate (blocked by #79 [v0.3.5], #106 [v0.4.5], #2414; blocks #2418, #2423)
- #2416 Freeze the 1.0 save format and refuse pre-1.0 saves (blocked by #80 [v0.4.0], #2391 [Body controller A], #2414)
- #2417 Freeze the network protocol with same-minor negotiation (blocked by #85 [v0.4.0], #2398 [Body controller B], #2414)
- #2418 Prove mod ecosystem readiness for 1.0 at every tier (blocked by #106 [v0.4.5], #1217 [v0.4.5], #2415)
- #2419 Gate cross-platform determinism between Windows and Linux (blocked by #2404 [v0.3.4], #2414)
- #2420 Sign Windows x64 and Linux x64 release binaries (blocks #2422, #2425)
- #2421 Decide packaging, install and update paths for Windows and Linux (blocked by #2414; blocks #2422)
- #2422 Qualify the Windows and Linux x64 platform matrix on release-candidate bits (blocked by #2420, #2421; blocks #2425, #2426)
- #2423 Write the 1.0 documentation set with stability annotations (blocked by #2414, #2415)
- #2424 Run the 1.0 security and robustness review
- #2425 Automate the release-candidate process and the 1.0 milestone gate (blocked by #2420, #2422, #2426)
- #2426 Define and pass the 1.0 soak bar (blocked by #2422; blocks #2425)
- #2427 Add accessibility and localization for 1.0
- #2428 Define the crash report, log bundle and support flow (blocked by #78 [v0.3.5])

No dependency info (2 of 15): #2424, #2427.

### Body controller A — intent core, biped, combat handling, prediction

9 open, 0 closed.

- #114 Qualify local movement and idle support on sloped terrain
- #2384 Body controller A1: Intent, profiles and trusted features
- #2385 Body controller A2: Semantic rigs and animation prerequisites
- #2386 Body controller A3: Common motion and collision
- #2387 Body controller A4: Manual control, feel and biped AI
- #2388 Body controller A5: Traversal and medium changes
- #2389 Body controller A6: Items, ranged handling and melee
- #2390 Body controller A7: Replay, networking and tuning
- #2391 Body controller A8: Save boundary, replacement and qualification (blocks #2416)

No dependency info (8 of 9): #114, #2384, #2385, #2386, #2387, #2388, #2389, #2390.

### Body controller B — creature bodies, possession and mounting, active ragdoll

7 open, 0 closed.

- #2392 Body controller B1: Persistent creatures and simulation tiers
- #2393 Body controller B2: Quadrupeds and shared creature content
- #2394 Body controller B3: Swimming and diving
- #2395 Body controller B4: Flight and air navigation
- #2396 Body controller B5: Powered animation and ragdoll
- #2397 Body controller B6: Possession, seat control and mounted motion
- #2398 Body controller B7: Network, persistence and four-plan exit (blocks #2417)

No dependency info (6 of 7): #2392, #2393, #2394, #2395, #2396, #2397.

### Engineering tooling & release automation

25 open, 30 closed.

- #284 Steam integration: SDR networking, friends invite/join, achievements and cloud saves
- #670 Measure Windows ccache hit rate and shard 2/2 duration after the 1.2 GB cap
- #671 Windows compiles reported as uncacheable (precompiled header, unsupported options)
- #672 NetworkingRuntimeBuildIntegration inner build exceeds its 30 s timeout on UCRT64 (flaky)
- #735 Self-hosted runner: implement trusted execution admission before routing heavy jobs
- #1262 Weigh resource-locked tests by serial cost when planning ASan shards
- #1324 Decide durability for non-world removals outside the recovery journal receipt inventory (part of #508)
- #1411 Gamepad input seam: GLFW baseline with an optional GameInput backend on Windows
- #1550 Automate versioning, devel issue closing and release cuts
- #1916 Review follow-ups from #1899
- #1973 Python contract tests fail on loaded hosts because of 2-second subprocess timeouts
- #2018 Bound child-tool subprocess waits in Python tests by the hang guard, not 10 seconds
- #2035 Review follow-ups from #1928
- #2043 Review follow-ups from #2008
- #2046 Review follow-ups from #1929
- #2057 Review follow-ups from #1980
- #2086 Make Python fault-injection seams match resolved locations and prove they fire
- #2182 Review follow-ups from #2181
- #2186 release-cut: decide reason is invisible outside the step summary; log/annotate it
- #2196 Strict ratchet deferral on a wide-header PR repeats on its devel push and freezes devel
- #2211 Daily Windows run
- #2275 Run Linux CI in a pinned toolchain container image
- #2312 glad generation picks an arbitrary Python from PATH on Windows and fails on gl.xml with a BOM
- #2314 Record and require the GL adapter in per-lever timing evidence
- #2408 Generate a cross-milestone roadmap with a dependency map and critical path

No dependency info (24 of 25): #284, #670, #671, #672, #735, #1262, #1411, #1550, #1916, #1973, #2018, #2035, #2043, #2046, #2057, #2086, #2182, #2186, #2196, #2211, #2275, #2312, #2314, #2408.

## Problems

### Inversions

None.

### Cycles

None.

### Blocked by an issue closed as not planned

None.

### Blockers outside every open milestone

None.

### Dangling references

None.

### Open pull requests named as blockers

None.

Total problems: 0.
