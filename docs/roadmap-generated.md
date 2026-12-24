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
| v0.4.0 — The world is real | version | 57 | 9 | 37 | 4 | 4 |
| v0.5.0 — Play together, hear it, see far | version | 48 | 7 | 15 | 4 | 8 |
| v1.0.0 — Fast, beautiful, stable | version | 39 | 9 | 10 | 6 | 8 |
| After 1.0 — idea list | track | 1 | 0 | 1 | 1 | 1 |
| Luminumbra Studio & Live Agentic Authoring | track | 18 | 0 | 18 | 1 | 1 |

## Milestone dependency map

Each edge points from the milestone holding a blocking open issue to the milestone holding the blocked issue; the label is the number of issue edges. Dotted edges are inversions (the blocker is in a later version). Edges inside one milestone are not drawn.

```mermaid
graph LR
  m3["v0.4.0 (57 open)"]
  m4["v0.5.0 (48 open)"]
  m14["v1.0.0 (39 open)"]
  m20["After 1.0 (1 open)"]
  m19["Luminumbra Studio & Live Agentic Authoring (18 open)"]
  m3 -->|7| m4
  m3 -->|3| m14
  m4 -->|9| m14
  m14 -.->|1| m3
```

| From | To | Edges |
| --- | --- | ---: |
| v0.4.0 | v0.5.0 | 7 |
| v0.4.0 | v1.0.0 | 3 |
| v0.5.0 | v1.0.0 | 9 |
| v1.0.0 | v0.4.0 | 1 |

## Critical path

The longest open blocking chain has 8 issues. Each issue is blocked by the one above it.

1. #72 [v0.4.0] Refresh architecture and SDK roadmap for the single implementation approval
2. #73 [v0.4.0] Introduce native module lifecycle and deterministic scheduling contracts
3. #75 [v0.4.0] Register configuration, content and authoritative state through engine interfaces
4. #79 [v0.4.0] Enforce game-free engine targets, headers, content and startup in CI
5. #90 [v0.5.0] Track previous rendered transforms and bone palettes
6. #91 [v0.5.0] Add per-resource history validity and depth disocclusion
7. #2457 [v0.5.0] Capture the reset matrix on native hardware
8. #92 [v0.5.0] Qualify temporal quality, bounded history and performance

Latest version milestone: v1.0.0 (39 open issues).

### Deepest chain ending in each milestone

- **v0.4.0 — The world is real**: 4 issues
  - #72 [v0.4.0] Refresh architecture and SDK roadmap for the single implementation approval
  - #73 [v0.4.0] Introduce native module lifecycle and deterministic scheduling contracts
  - #77 [v0.4.0] Provide typed commands, console help/history and bounded logs
  - #78 [v0.4.0] Register inspection panels, truthful profiling and local capture bundles
- **v0.5.0 — Play together, hear it, see far**: 8 issues
  - #72 [v0.4.0] Refresh architecture and SDK roadmap for the single implementation approval
  - #73 [v0.4.0] Introduce native module lifecycle and deterministic scheduling contracts
  - #75 [v0.4.0] Register configuration, content and authoritative state through engine interfaces
  - #79 [v0.4.0] Enforce game-free engine targets, headers, content and startup in CI
  - #90 [v0.5.0] Track previous rendered transforms and bone palettes
  - #91 [v0.5.0] Add per-resource history validity and depth disocclusion
  - #2457 [v0.5.0] Capture the reset matrix on native hardware
  - #92 [v0.5.0] Qualify temporal quality, bounded history and performance
- **v1.0.0 — Fast, beautiful, stable**: 8 issues
  - #72 [v0.4.0] Refresh architecture and SDK roadmap for the single implementation approval
  - #73 [v0.4.0] Introduce native module lifecycle and deterministic scheduling contracts
  - #75 [v0.4.0] Register configuration, content and authoritative state through engine interfaces
  - #79 [v0.4.0] Enforce game-free engine targets, headers, content and startup in CI
  - #90 [v0.5.0] Track previous rendered transforms and bone palettes
  - #91 [v0.5.0] Add per-resource history validity and depth disocclusion
  - #2472 [v1.0.0] Integrate NRD denoising once the first RT effect exists
  - #102 [v1.0.0] Qualify optional hybrid ray tracing and denoising

## Milestone details

### v0.4.0 — The world is real

57 open, 9 closed.

- #65 Investigate white ground patches in settled native scene
- #66 Investigate purple shadows in settled native scene
- #69 Resolve or qualify the intermittent server-load crash independently
- #72 Refresh architecture and SDK roadmap for the single implementation approval (blocks #73, #106)
- #73 Introduce native module lifecycle and deterministic scheduling contracts (blocked by #72; blocks #75, #77)
- #75 Register configuration, content and authoritative state through engine interfaces (blocked by #73; blocks #79, #106)
- #76 Establish shared UI focus, capture, cursor and navigation services (blocks #77)
- #77 Provide typed commands, console help/history and bounded logs (blocked by #73, #76; blocks #78, #106)
- #78 Register inspection panels, truthful profiling and local capture bundles (blocked by #77)
- #79 Enforce game-free engine targets, headers, content and startup in CI (blocked by #75; blocks #80, #83, #84, #89, #90, #103)
- #106 Establish script and component authoring without engine recompilation (blocked by #72, #75, #77; blocks #2418)
- #109 Classify the high-view live-to-distant terrain material seam
- #131 Stream volumetric coarse SDF tiers to a 16 km view radius with distant cave interiors
- #136 Host wind, weather and aether ambience as stateful world-anchored pages (blocked by #135 (closed); blocks #138)
- #137 Persist creatures and simulate distant wildlife coarsely with promotion (blocks #140)
- #138 Run plants and water in distant active regions under bounded cadence and budget (blocked by #135 (closed), #136; blocks #141)
- #140 Fold distant-simulation state into world hashes and expose a region diagnostic panel (blocked by #135 (closed), #137; blocks #141)
- #141 Qualify expanded v0.3 acceptance and enforce engine simulation and residency budgets (blocked by #129 [v1.0.0], #133 (closed), #138, #140)
- #146 Add Blender geometry authoring through installed tools (blocked by #144 (closed))
- #147 Preserve inline texture alpha coverage at authored cutoffs (blocked by #144 (closed))
- #299 Item drop: HUD document focus blocks the seed-drop key during normal play
- #505 Retain matched Windows graphics crash evidence before fixture cleanup
- #508 Repair recovery durability, ledger versioning and regional admission contracts
- #629 Plant persistence: restore entity identity and grazing state, replace roster on reload (design first)
- #670 Measure Windows ccache hit rate and shard 2/2 duration after the 1.2 GB cap
- #671 Windows compiles reported as uncacheable (precompiled header, unsupported options)
- #672 NetworkingRuntimeBuildIntegration inner build exceeds its 30 s timeout on UCRT64 (flaky)
- #734 Consume authored items: catalogue, seed drop, keyboard capture and saved inventory
- #735 Self-hosted runner: implement trusted execution admission before routing heavy jobs
- #873 Canopy shadows are orange-brown and blotchy; there is a harsh dusk shadow wedge in fog
- #1324 Decide durability for non-world removals outside the recovery journal receipt inventory (part of #508)
- #1521 Small visual defects from the 11-30 audit
- #1603 Rename Rml_UIManager to follow the type naming standard
- #1604 Rename SHIELD_WorldSystem to follow the type naming standard
- #2211 Daily Windows run
- #2227 Complete canonical native qualification workloads and fixture identities
- #2256 Fit cave dressing without blocking passages (blocked by #2252 (closed), #2255 (closed); blocks #2259, #2260)
- #2275 Run Linux CI in a pinned toolchain container image
- #2391 Body controller A8: Save boundary, replacement and qualification (blocks #2416)
- #2550 Prop kit v2: physical, persistent, buildable props and one working village
- #2556 Windows recovery lab guests for native save-durability evidence
- #2640 Night sky: hard dark horizon band, no moon disc, faint stars, rectangular aurora blobs
- #2661 Rerun the native Blender authoring probes on 5.2.5
- #2750 [title withheld by public-tree rules]
- #2770 Model detail and LOD budgets
- #2822 Route same-repo PR Windows jobs to the self-hosted runner
- #2935 Far terrain ladder draws take seconds per frame on WSLg (Mesa D3D12), so captures time out
- #2939 TAAU rejects most history on sloped surfaces because its depth test ignores sub-pixel jitter
- #2940 TcpFrameBoundsTest.MaximumFrameIsDeliveredCompletely can deadlock and hang CI
- #2941 Released builds have no animals: the creature mesh is never packaged
- #2942 Release packages lose six plants that v0.3.2 shipped
- #2943 Scatter trees, rocks and bushes across the whole world, by biome
- #2944 Load and place Blender kits in the playable world
- #2945 V key conflict, incomplete key rebinding and a dead moonlight setting
- #2959 Rivers show dark slashes, torn banks and pale water at dusk
- #2960 Replace the flat, blocky generated bushes
- #2965 Make the menus and in-game overlays smaller on large and ultrawide screens

No dependency info (37 of 57): #65, #66, #69, #109, #131, #299, #505, #629, #670, #671, #672, #734, #735, #873, #1521, #1603, #1604, #2211, #2227, #2275, #2550, #2556, #2640, #2661, #2750, #2822, #2935, #2939, #2940, #2941, #2942, #2943, #2944, #2945, #2959, #2960, #2965.

### v0.5.0 — Play together, hear it, see far

48 open, 7 closed.

- #80 Capture and restore versioned complete runtime checkpoints (blocked by #79 [v0.4.0]; blocks #81, #82, #2416)
- #81 Admit first-time players to continuing authoritative worlds (blocked by #80, #84; blocks #85)
- #82 Reconnect identities through ordered catch-up and replication (blocked by #80; blocks #85)
- #83 Provide LAN discovery and a self-hostable public directory service (blocked by #79 [v0.4.0]; blocks #85)
- #84 Complete server-authoritative physical avatar input and prediction (blocked by #79 [v0.4.0]; blocks #81, #2233)
- #85 Qualify live GNS transport and bounded multiplayer fault/load behavior (blocked by #81, #82, #83; blocks #2233, #2417)
- #86 Implement diffuse RT60 reverb with allocation-free DSP (blocked by #89, #2433; blocks #88, #2443)
- #87 Complete wind/rain audio loop lifecycle and smooth transitions (blocked by #89; blocks #2443)
- #88 Qualify bounded thunder reflections, absorption and propagation timing (blocked by #86, #89, #2434 (closed), #2436 (closed); blocks #2443)
- #89 Verify audio decoding, routing and graph teardown without devices (blocked by #79 [v0.4.0]; blocks #86, #87, #88, #2435, #2438, #2440)
- #90 Track previous rendered transforms and bone palettes (blocked by #79 [v0.4.0], #2445 (closed), #2446 (closed), #2448 (closed); blocks #91, #2472)
- #91 Add per-resource history validity and depth disocclusion (blocked by #90, #2445 (closed); blocks #92, #2457, #2472)
- #92 Qualify temporal quality, bounded history and performance (blocked by #91, #2449 (closed), #2450 (closed), #2452 (closed), #2453 (closed), #2454 (closed), #2455 (closed), #2456 (closed), #2457)
- #93 Select and deliver a production rendering backend (blocks #102, #103, #1414, #2468)
- #94 Expose truthful capability-based graphics settings
- #95 Design and qualify longer views, depth precision and residency boundaries
- #96 Qualify backend/platform parity and scalable hardware tiers (blocks #101)
- #284 Steam integration: SDR networking, friends invite/join, achievements and cloud saves
- #320 Bring regional foliage and water continuation within the 30 Hz tick budget so it can ship on by default
- #1410 Apply DirectStorage's batched, prioritised streaming design to residency budgets
- #1412 Tracker: what the free public PC GDK and GPU tooling offer the engine (PIX, DirectStorage, GameInput, GPU captures)
- #1414 Carry GPU profiling to the production backend: per-pass queries, PIX GPU captures on D3D12, RenderDoc and Nsight on Vulkan (blocked by #93)
- #1415 Far LOD: submit far-ladder tiles from a pooled buffer with multi-draw indirect and no per-tile GL queries (part of #404; blocks #1419)
- #1419 Rendering: two-pass GPU Hi-Z occlusion culling with indirect-count draws (blocked by #1413 (closed), #1415; part of #404)
- #1421 Rendering: render-graph dead-pass pruning and transient render-target reuse (part of #404)
- #2233 Record matched engine and game multiplayer acceptance for each private preview (blocked by #84, #85)
- #2257 Qualify creature bodies and gaits before habitat placement (blocked by #2246 (closed), #2247 (closed), #2249 (closed); blocks #2258, #2260)
- #2258 Bound authoritative wildlife by habitat and route clearance (blocked by #2250 (closed), #2253 (closed), #2255 (closed), #2257; blocks #2259, #2260)
- #2259 Reproduce particle frames and enforce effect quotas (blocked by #2252 (closed), #2254 (closed), #2256 [v0.4.0], #2258; blocks #2260)
- #2260 Qualify the combined Atlas content snapshot (blocked by #2246 (closed), #2247 (closed), #2248 (closed), #2249 (closed), #2250 (closed), #2251 (closed), #2252 (closed), #2253 (closed), #2254 (closed), #2255 (closed), #2256 [v0.4.0], #2257, #2258, #2259)
- #2392 Body controller B1: Persistent creatures and simulation tiers
- #2393 Body controller B2: Quadrupeds and shared creature content
- #2394 Body controller B3: Swimming and diving
- #2395 Body controller B4: Flight and air navigation
- #2396 Body controller B5: Powered animation and ragdoll
- #2397 Body controller B6: Possession, seat control and mounted motion
- #2398 Body controller B7: Network, persistence and four-plan exit (blocks #2417)
- #2433 Qualify the external acoustics library for the audio module (blocks #86, #2435)
- #2435 Add full HRTF binaural spatialization with headphone and speaker modes (blocked by #89, #2433; blocks #2440, #2443)
- #2438 Add voice management and a stylised-cinematic mix policy (blocked by #89; blocks #2443)
- #2440 Make audio settings truthful and recover from device changes (blocked by #89, #2435; blocks #2443)
- #2443 Run owner listening acceptance on two devices with captured process output (blocked by #86, #87, #88, #2435, #2436 (closed), #2437 (closed), #2438, #2440, #2441 (closed), #2442 (closed))
- #2444 Proposal: positional voice chat as its own milestone
- #2457 Capture the reset matrix on native hardware (blocked by #91, #2449 (closed); blocks #92)
- #2953 Drive soundscapes from world state so sound tells the story
- #2954 Audio: drive body sounds from the body controller (steps, landings, traversal, breath, water, combat) (part of #2953)
- #2956 Replace all five ground textures with our own
- #2958 Campfire: find, light, feed, cook on and put out a riverside hearth

No dependency info (15 of 48): #94, #95, #284, #320, #1410, #1412, #2392, #2393, #2394, #2395, #2396, #2397, #2444, #2956, #2958.

### v1.0.0 — Fast, beautiful, stable

39 open, 9 closed.

- #97 Qualify NVIDIA and cross-vendor reconstruction integrations
- #98 Integrate dynamic resolution with valid reconstruction history
- #99 Integrate and measure supported latency controls
- #100 Qualify optional frame generation after base-frame and UI prerequisites
- #101 Improve scalable raster lighting and shadows (blocked by #96 [v0.5.0], #2459 (closed), #2461, #2463 (closed); blocks #102)
- #102 Qualify optional hybrid ray tracing and denoising (blocked by #93 [v0.5.0], #101, #2468, #2469, #2470, #2471, #2472)
- #103 Provide bounded field-to-render effect extension interfaces (blocked by #79 [v0.4.0], #93 [v0.5.0], #104 (closed); blocks #2474, #2475, #2476)
- #128 Record per-frame render timing distributions, profiles, displays and traversal workloads
- #129 Measure per-system simulation tick budgets on representative worlds (blocks #141)
- #404 Acceptance: 120 fps on High and Ultra, 60 fps on Low at min-spec
- #610 Region-eviction ownership (#478): bound per-tick authority scans and no-edit save cost
- #1169 [title withheld by public-tree rules]
- #1409 PIX on Windows timing captures and frame-phase markers for frame-time evidence
- #1420 Rendering: distant terrain sun shadows beyond the last cascade, plus amortised cascades on lower presets (part of #404)
- #1422 Perf: long high-speed traversal soak run with bounded memory, residency and frame-time drift (part of #133)
- #2313 sky_lut_async_readback costs about 0.11 ms of CPU per frame on native hardware with no GPU gain
- #2367 Profiling: native timing evidence deferred from v0.3.3
- #2416 Freeze the 1.0 save format and refuse pre-1.0 saves (blocked by #80 [v0.5.0], #2391 [v0.4.0], #2414 (closed))
- #2417 Freeze the network protocol with same-minor negotiation (blocked by #85 [v0.5.0], #2398 [v0.5.0], #2414 (closed))
- #2418 Prove mod ecosystem readiness for 1.0 at every tier (blocked by #106 [v0.4.0], #1217 (closed), #2415 (closed))
- #2420 Sign Windows x64 and Linux x64 release binaries (blocks #2422)
- #2422 Qualify the Windows and Linux x64 platform matrix on release-candidate bits (blocked by #2420, #2421 (closed))
- #2423 Write the 1.0 documentation set with stability annotations (blocked by #2414 (closed), #2415 (closed))
- #2460 Run the look mockup round: three stylised looks, then the owner picks (blocked by #2459 (closed); blocks #2461)
- #2461 Add stylised art-direction knobs as a tested look model (blocked by #2460; blocks #101, #2465, #2476)
- #2464 Add a budgeted shadow atlas for a few shadowed local lights (blocked by #2463 (closed); blocks #2469, #2477)
- #2465 Add sky ambient irradiance and stable indirect light for caves and interiors (blocked by #2459 (closed), #2461; blocks #2466, #2471)
- #2466 Add raster reflections with probe fallback for water, wet surfaces and glass (blocked by #2465; blocks #2470, #2477)
- #2468 Manage acceleration structures behind the RHI for terrain, props and skinned meshes (blocked by #93 [v0.5.0], #2462 (closed); blocks #102, #2469, #2470, #2471)
- #2469 Add hybrid RT shadows with raster fallback parity (blocked by #2462 (closed), #2464, #2468; blocks #102, #2472, #2477)
- #2470 Add hybrid RT reflections with raster fallback (blocked by #2466, #2468; blocks #102, #2477)
- #2471 Add hybrid RT global illumination with ambient fallback (blocked by #2465, #2468; blocks #102, #2477)
- #2472 Integrate NRD denoising once the first RT effect exists (blocked by #90 [v0.5.0], #91 [v0.5.0], #2469; blocks #102, #2473, #2477)
- #2473 Add optional DLSS Ray Reconstruction on supported NVIDIA hardware (blocked by #2472)
- #2474 Add a generic field-to-effect sample effect that is not aether (blocked by #103)
- #2475 Enforce effect budgets, reproducibility and quotas (blocked by #103)
- #2476 Add lighting settings, tier presets and the light and effect submission API for mods (blocked by #103, #2461, #2462 (closed), #2463 (closed); blocks #2477)
- #2477 Qualify the lighting scene suite across Low, High and Ultra-RT tiers (blocked by #2464, #2466, #2467 (closed), #2469, #2470, #2471, #2472, #2476)
- #2786 Spike: cluster (Nanite-style) geometry on static rocks after Diligent, GTX 1060 go/no-go (part of #2770)

No dependency info (10 of 39): #97, #98, #99, #100, #128, #610, #1169, #1409, #2313, #2367.

### After 1.0 — idea list

1 open, 0 closed.

- #2949 After 1.0: idea list

No dependency info (1 of 1): #2949.

### Luminumbra Studio & Live Agentic Authoring

18 open, 0 closed.

- #2911 [Studio/W0] LS-01: Repin Dear ImGui to the docking branch and split a backend-free imgui_core
- #2912 [Studio/W0] LS-02: Add StaticViewport: borrowed-context Vulkan rendering split out of StaticRenderer
- #2913 [Studio/W1] LS-03: Build luminumbra_studio_core: documents, commands, modules and panel registry
- #2914 [Studio/W1] LS-04: Ship the Studio app shell, saved workspaces and the in-game overlay host
- #2915 [Studio/W1] LS-05: Add the supervised Studio worker over studio_ipc.v1
- #2916 [Studio/W2] LS-06: World and Terrain mode with far-brick preview and cave-collision overlay
- #2917 [Studio/W2] LS-07: Ecotope graph mode with background preview and rejection reasons
- #2918 [Studio/W2] LS-08: Kit and Material Lookdev mode with wetness preview
- #2919 [Studio/W2] LS-09: Atmosphere and Acoustics mode
- #2920 [Studio/W2] LS-10: Mods and Profiler mode with debug-channel wipe and pass graph
- #2921 [Studio/W3] LS-11: Live reload transaction for shaders, UI, materials and kits
- #2922 [Studio/W3] LS-12: Tick-barrier SessionCheckpoint with verified restore
- #2923 [Studio/W3] LS-13: Live reload for ecotope IR, Luau and in-place native plugins (C ABI state serialize/deserialize) in forked sessions
- #2924 [Studio/W4] LS-14: Add the lum-studio.v1 bridge client and texture frame taps
- #2925 [Studio/W4] LS-16: Spatial pins, agent rail and three-tier critique
- #2926 [Studio/W5] LS-18: Package Studio and qualify it headlessly on Linux and Windows
- #2950 [Studio/W4] LS-15: Banso live lane: revisions, semantic leases and promotion
- #2951 [Studio/W4] LS-17: Stream Deck Studio Live page

No dependency info (18 of 18): #2911, #2912, #2913, #2914, #2915, #2916, #2917, #2918, #2919, #2920, #2921, #2922, #2923, #2924, #2925, #2926, #2950, #2951.

## Problems

### Inversions

- #141 [v0.4.0] is blocked by #129 [v1.0.0], which is in a later version milestone.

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

Total problems: 1.
