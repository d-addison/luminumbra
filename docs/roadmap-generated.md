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
| v0.3.3 — Distant creatures and far-world binding | version | 22 | 58 | 14 | 2 | 2 |
| v0.3.4 — Distant-world verification and hardening | version | 54 | 69 | 38 | 1 | 1 |
| v0.3.5 — Engine/SDK foundations and separation | version | 23 | 19 | 23 | 1 | 1 |
| v0.4.0 — Continuing-world multiplayer | version | 14 | 2 | 14 | 1 | 1 |
| v0.4.5 — Modding platform and authoring | version | 8 | 2 | 7 | 1 | 1 |
| v0.5.0 — Environmental audio | version | 4 | 0 | 4 | 1 | 1 |
| v0.6.0 — Dynamic motion history | version | 3 | 0 | 3 | 1 | 1 |
| v0.7.0 — Rendering foundation — provisional | version | 8 | 0 | 6 | 2 | 2 |
| v0.8.0 — Reconstruction, latency, profiling and optimization — provisional | version | 9 | 0 | 7 | 1 | 1 |
| v0.9.0 — Lighting and effects — provisional | version | 4 | 0 | 3 | 1 | 1 |
| v1.0.0 — Stable release | version | 0 | 0 | 0 | - | - |
| Body controller A — intent core, biped, combat handling, prediction | track | 8 | 0 | 8 | 1 | 1 |
| Body controller B — creature bodies, possession and mounting, active ragdoll | track | 7 | 0 | 7 | 1 | 1 |
| Engineering tooling & release automation | track | 25 | 30 | 24 | 1 | 1 |

## Milestone dependency map

Each edge points from the milestone holding a blocking open issue to the milestone holding the blocked issue; the label is the number of issue edges. Dotted edges are inversions (the blocker is in a later version). Edges inside one milestone are not drawn.

```mermaid
graph LR
  m11["v0.3.3 (22 open)"]
  m12["v0.3.4 (54 open)"]
  m2["v0.3.5 (23 open)"]
  m3["v0.4.0 (14 open)"]
  m13["v0.4.5 (8 open)"]
  m4["v0.5.0 (4 open)"]
  m5["v0.6.0 (3 open)"]
  m6["v0.7.0 (8 open)"]
  m7["v0.8.0 (9 open)"]
  m8["v0.9.0 (4 open)"]
  m14["v1.0.0 (0 open)"]
  m16["Body controller A (8 open)"]
  m17["Body controller B (7 open)"]
  m15["Engineering tooling & release automation (25 open)"]
```

No cross-milestone blocking edges are declared.

## Critical path

The longest open blocking chain has 2 issues. Each issue is blocked by the one above it.

1. #93 [v0.7.0] Select and deliver a production rendering backend
2. #1414 [v0.7.0] Carry GPU profiling to the production backend: per-pass queries, PIX GPU captures on D3D12, RenderDoc and Nsight on Vulkan

Latest version milestone: v1.0.0 (0 open issues).
It holds no open issues, so no chain can end in it. The longest chain among version milestones is the one above (or the deepest entry below).

### Deepest chain ending in each milestone

- **v0.3.3 — Distant creatures and far-world binding**: 2 issues
  - #2246 [v0.3.3] Qualify the producer exporter and freeze reference workloads
  - #2370 [v0.3.3] Luminumbra parts library: pinned kit storage, admission CI and the first production kit
- **v0.7.0 — Rendering foundation — provisional**: 2 issues
  - #93 [v0.7.0] Select and deliver a production rendering backend
  - #1414 [v0.7.0] Carry GPU profiling to the production backend: per-pass queries, PIX GPU captures on D3D12, RenderDoc and Nsight on Vulkan

## Milestone details

### v0.3.3 — Distant creatures and far-world binding

22 open, 58 closed.

- #131 Stream volumetric coarse SDF tiers to a 16 km view radius with distant cave interiors
- #132 Bake terrain edits into every far tier and persist the far authority overlay
- #133 Measure, propose and enforce far-tier residency and streaming budgets
- #135 Track persistent active regions with ranked cadence, freeze and save-on-evict
- #137 Persist creatures and simulate distant wildlife coarsely with promotion
- #251 Defer DS S8a (strict distant policy and distant creatures) to v0.3.1 (blocked by #242 (pull request))
- #301 Coarse-creature persistence: controller stamping must not push valid near-limit legacy saves over the byte cap
- #316 Distant simulation S8-F: exact corner traversal and reachable cadence regressions
- #331 Far-world saved binding: bound committed acquisition, identity-preserving retry token, incremental residency polling
- #362 Distant-policy adoption: config NUL refusal, peer content-identity admission, fixture-hash marker exclusion
- #471 Keep region eviction and water authority independent of streaming residency
- #629 Plant persistence: restore entity identity and grazing state, replace roster on reload (design first)
- #1169 [title withheld by public-tree rules]
- #1413 GPU-side frame evidence on OpenGL: per-pass GPU timestamps, named passes, RenderDoc and Nsight recipe
- #1415 Far LOD: submit far-ladder tiles from a pooled buffer with multi-draw indirect and no per-tile GL queries (part of #404)
- #2202 Moonlit ground ships at ~0.7x daylight to pass the moon-night gate; restore a darker night look
- #2246 Qualify the producer exporter and freeze reference workloads (blocks #2370)
- #2313 sky_lut_async_readback costs about 0.11 ms of CPU per frame on native hardware with no GPU gain
- #2330 Settled Ladder sessions report latest_target_ready=false, so the native ladder baseline is refused
- #2335 Ladder cold admission takes minutes and misses the cold-fill deadline
- #2336 Far-world refreshes during live play stall the render thread for hundreds of milliseconds
- #2370 Luminumbra parts library: pinned kit storage, admission CI and the first production kit (blocked by #2246)

No dependency info (14 of 22): #131, #132, #137, #301, #316, #331, #362, #629, #1413, #2202, #2313, #2330, #2335, #2336.

### v0.3.4 — Distant-world verification and hardening

54 open, 69 closed.

- #65 Investigate white ground patches in settled native scene
- #66 Investigate purple shadows in settled native scene
- #69 Resolve or qualify the intermittent server-load crash independently
- #109 Classify the high-view live-to-distant terrain material seam
- #127 Establish the cause of the native client hang and repair the per-frame audio log
- #129 Measure per-system simulation tick budgets on representative worlds
- #136 Host wind, weather and aether ambience as stateful world-anchored pages
- #138 Run plants and water in distant active regions under bounded cadence and budget
- #140 Fold distant-simulation state into world hashes and expose a region diagnostic panel
- #141 Qualify expanded v0.3 acceptance and enforce engine simulation and residency budgets
- #332 Pending simulation state: transactional first publication, first-ledger dependency check, incremental queue accounting
- #501 Region ownership qualification: resolve persistence hashes and bounded shutdown failures
- #505 Retain matched Windows graphics crash evidence before fixture cleanup
- #508 Repair recovery durability, ledger versioning and regional admission contracts
- #533 Add the withheld water work-envelope symbols (cursor hash binding landed; timeout qualification in #501)
- #536 Resolve remaining native runtime failures after bounded publication diagnostics
- #552 Region admission: close strict compiler and native qualification gaps
- #555 Diagnose replay recorder setup refusal in parallel Windows tests (part of #463)
- #556 Qualify upload-budget owners against strict dependency-header diagnostics
- #579 Complete source-command cancellation and hosted source qualification
- #595 Normalize the selected Windows Python path before Bash invocation
- #704 Ground objects: settle on edited terrain without depending on streaming residency
- #834 Persist exclusive foliage completion evidence in the active-region ledger (part of #478)
- #835 Count source-injected water depth in mesh cadence and calm time
- #873 Canopy shadows are orange-brown and blotchy; there is a harsh dusk shadow wedge in fog
- #895 Visual diagnostics layers for shader and render validation
- #1409 PIX on Windows timing captures and frame-phase markers for frame-time evidence
- #1418 Far LOD: compact quantised far-tile vertices and meshoptimizer vertex-cache ordering (part of #133)
- #1419 Rendering: two-pass GPU Hi-Z occlusion culling with indirect-count draws (part of #404)
- #1421 Rendering: render-graph dead-pass pruning and transient render-target reuse (part of #404)
- #1422 Perf: long high-speed traversal soak run with bounded memory, residency and frame-time drift (part of #133)
- #1423 Tooling: deterministic world anomaly sweep across extreme procedural locations
- #1521 Small visual defects from the 11-30 audit
- #1522 Waterfalls do not render at their detected sites, and the survey finds no live water
- #1582 Regional storms stall at large world coordinates after the game-hour time scale (blocked by #1554 (pull request))
- #1870 Add a client storm quit/reload scenario for the stateful ambience epic (part of #136)
- #1871 Add a tour-bundle producer scenario for persistent active regions (part of #135)
- #1873 Add deterministic detectors for the fog wedge, floating dots, snow streaks and canopy shadows (part of #873, #1521)
- #1875 Add a power-loss recovery qualification lane for the durability epic (part of #508)
- #1942 Bind the simulation content identity into network session and replay admission
- #2009 Review follow-ups from #1965
- #2017 Stamp pre-fix worlds with the terrain mesher revision once every chunk record is current
- #2055 Review follow-ups from #1996
- #2184 Qualification evidence: git status hang on Windows UCRT64 cost a full lane rerun; diagnose, no timeout raise
- #2227 Complete canonical native qualification workloads and fixture identities
- #2228 Qualify moving-residency determinism over the contracted 20 km route
- #2247 Admit part acoustics and bound spatial audio
- #2248 Select ground cover from the active biome without increasing draw cost
- #2249 Gate canopy meshes, wind and impostors on silhouette and fill cost
- #2250 Show biomass depletion and regrowth from existing plant state
- #2251 Verify terrain layer identity and near-to-far continuity
- #2369 Fix the default-seed world anomalies found by the headless sweep
- #2377 Review production mesh vertex/index capacities against dense far terrain
- #2404 Make boot river water preparation deterministic under Clang 18 (FastNoise AVX2) (part of #471)

No dependency info (38 of 54): #65, #66, #69, #109, #127, #129, #138, #140, #141, #332, #501, #505, #533, #536, #552, #556, #579, #595, #704, #835, #895, #1409, #1423, #1522, #1942, #2009, #2017, #2055, #2184, #2227, #2228, #2247, #2248, #2249, #2250, #2251, #2369, #2377.

### v0.3.5 — Engine/SDK foundations and separation

23 open, 19 closed.

- #72 Refresh architecture and SDK roadmap for the single implementation approval
- #73 Introduce native module lifecycle and deterministic scheduling contracts
- #75 Register configuration, content and authoritative state through engine interfaces
- #76 Establish shared UI focus, capture, cursor and navigation services
- #77 Provide typed commands, console help/history and bounded logs
- #78 Register inspection panels, truthful profiling and local capture bundles
- #79 Enforce game-free engine targets, headers, content and startup in CI
- #104 Provide optional channel-neutral field simulation services
- #105 Expose reusable resource, lifecycle and AI behavior building blocks
- #142 Provide scheduled game-event mechanisms
- #143 Preserve scene placement when compiling static glTF meshes
- #144 Normalize skin imports and preserve animation interpolation
- #146 Add Blender geometry authoring through installed tools
- #147 Preserve inline texture alpha coverage at authored cutoffs
- #1603 Rename Rml_UIManager to follow the type naming standard
- #2230 Export linkable engine runtime targets and build game-free hosts
- #2231 Refresh extraction compatibility fixtures for both host physics paths and current preset identities
- #2252 Carry authored emission into lighting and measure readable nights
- #2253 Derive watertight water bodies from generated and live levels
- #2254 Synchronize waterfall sheets, spray and roar to one site
- #2255 Prove cave entrances have a walkable way back
- #2256 Fit cave dressing without blocking passages
- #2371 Move the parts-library generator sources into Luminumbra

No dependency info (23 of 23): #72, #73, #75, #76, #77, #78, #79, #104, #105, #142, #143, #144, #146, #147, #1603, #2230, #2231, #2252, #2253, #2254, #2255, #2256, #2371.

### v0.4.0 — Continuing-world multiplayer

14 open, 2 closed.

- #80 Capture and restore versioned complete runtime checkpoints
- #81 Admit first-time players to continuing authoritative worlds
- #82 Reconnect identities through ordered catch-up and replication
- #83 Provide LAN discovery and a self-hostable public directory service
- #84 Complete server-authoritative physical avatar input and prediction
- #85 Qualify live GNS transport and bounded multiplayer fault/load behavior
- #114 Qualify local movement and idle support on sloped terrain
- #320 Bring regional foliage and water continuation within the 30 Hz tick budget so it can ship on by default
- #2232 Unify continuing-host admission with advertised connection endpoints
- #2233 Record matched engine and game multiplayer acceptance for each private preview
- #2257 Qualify creature bodies and gaits before habitat placement
- #2258 Bound authoritative wildlife by habitat and route clearance
- #2259 Reproduce particle frames and enforce effect quotas
- #2260 Qualify the combined Atlas content snapshot

No dependency info (14 of 14): #80, #81, #82, #83, #84, #85, #114, #320, #2232, #2233, #2257, #2258, #2259, #2260.

### v0.4.5 — Modding platform and authoring

8 open, 2 closed.

- #106 Establish script and component authoring without engine recompilation
- #299 Item drop: HUD document focus blocks the seed-drop key during normal play
- #734 Consume authored items: catalogue, seed drop, keyboard capture and saved inventory
- #1217 Modular tooling and modding framework (tracker)
- #2400 Region culture and ownership tags that select items, buildings and props
- #2401 Per-biome climate and soundscape parameters
- #2402 Biome border blend widths and mixed scatter
- #2403 Cap concurrently loaded asset kits

No dependency info (7 of 8): #106, #299, #734, #2400, #2401, #2402, #2403.

### v0.5.0 — Environmental audio

4 open, 0 closed.

- #86 Implement diffuse RT60 reverb with allocation-free DSP
- #87 Complete wind/rain audio loop lifecycle and smooth transitions
- #88 Qualify bounded thunder reflections, absorption and propagation timing
- #89 Verify audio decoding, routing and graph teardown without devices

No dependency info (4 of 4): #86, #87, #88, #89.

### v0.6.0 — Dynamic motion history

3 open, 0 closed.

- #90 Track previous rendered transforms and bone palettes
- #91 Add per-resource history validity and depth disocclusion
- #92 Qualify temporal quality, bounded history and performance

No dependency info (3 of 3): #90, #91, #92.

### v0.7.0 — Rendering foundation — provisional

8 open, 0 closed.

- #93 Select and deliver a production rendering backend (blocks #1414)
- #94 Expose truthful capability-based graphics settings
- #95 Design and qualify longer views, depth precision and residency boundaries
- #96 Qualify backend/platform parity and scalable hardware tiers
- #1410 Apply DirectStorage's batched, prioritised streaming design to residency budgets
- #1412 Tracker: what the free public PC GDK and GPU tooling offer the engine (PIX, DirectStorage, GameInput, GPU captures)
- #1414 Carry GPU profiling to the production backend: per-pass queries, PIX GPU captures on D3D12, RenderDoc and Nsight on Vulkan (blocked by #93)
- #2342 Static preview target fails to link: ShaderSource.cpp and BoundedConsoleSink.cpp missing from its sources

No dependency info (6 of 8): #94, #95, #96, #1410, #1412, #2342.

### v0.8.0 — Reconstruction, latency, profiling and optimization — provisional

9 open, 0 closed.

- #97 Qualify NVIDIA and cross-vendor reconstruction integrations
- #98 Integrate dynamic resolution with valid reconstruction history
- #99 Integrate and measure supported latency controls
- #100 Qualify optional frame generation after base-frame and UI prerequisites
- #128 Record per-frame render timing distributions, profiles, displays and traversal workloads
- #404 Acceptance: 120 fps on High and Ultra, 60 fps on Low at min-spec
- #610 Region-eviction ownership (#478): bound per-tick authority scans and no-edit save cost
- #1449 Asynchronous autosave: write the save snapshot off the tick thread
- #2367 Profiling: native timing evidence deferred from v0.3.3

No dependency info (7 of 9): #97, #98, #99, #100, #610, #1449, #2367.

### v0.9.0 — Lighting and effects — provisional

4 open, 0 closed.

- #101 Improve scalable raster lighting and shadows
- #102 Qualify optional hybrid ray tracing and denoising
- #103 Provide bounded field-to-render effect extension interfaces
- #1420 Rendering: distant terrain sun shadows beyond the last cascade, plus amortised cascades on lower presets (part of #404)

No dependency info (3 of 4): #101, #102, #103.

### v1.0.0 — Stable release

0 open, 0 closed.

No open issues.

### Body controller A — intent core, biped, combat handling, prediction

8 open, 0 closed.

- #2384 Body controller A1: Intent, profiles and trusted features
- #2385 Body controller A2: Semantic rigs and animation prerequisites
- #2386 Body controller A3: Common motion and collision
- #2387 Body controller A4: Manual control, feel and biped AI
- #2388 Body controller A5: Traversal and medium changes
- #2389 Body controller A6: Items, ranged handling and melee
- #2390 Body controller A7: Replay, networking and tuning
- #2391 Body controller A8: Save boundary, replacement and qualification

No dependency info (8 of 8): #2384, #2385, #2386, #2387, #2388, #2389, #2390, #2391.

### Body controller B — creature bodies, possession and mounting, active ragdoll

7 open, 0 closed.

- #2392 Body controller B1: Persistent creatures and simulation tiers
- #2393 Body controller B2: Quadrupeds and shared creature content
- #2394 Body controller B3: Swimming and diving
- #2395 Body controller B4: Flight and air navigation
- #2396 Body controller B5: Powered animation and ragdoll
- #2397 Body controller B6: Possession, seat control and mounted motion
- #2398 Body controller B7: Network, persistence and four-plan exit

No dependency info (7 of 7): #2392, #2393, #2394, #2395, #2396, #2397, #2398.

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
- #1604 Rename SHIELD_WorldSystem to follow the type naming standard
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

No dependency info (24 of 25): #284, #670, #671, #672, #735, #1262, #1411, #1550, #1604, #1916, #1973, #2018, #2035, #2043, #2046, #2057, #2086, #2182, #2186, #2196, #2211, #2275, #2312, #2314.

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
