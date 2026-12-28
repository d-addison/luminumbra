# Luminumbra Documentation {#docs-hub}

Welcome to the Luminumbra documentation hub. Guides are organized below by topic so you
can jump directly to the relevant architecture contract, authoring workflow, or CI reference.

---

## Start Here

| Document | Description |
|---|---|
| [Engine/Framework Guide](engine-guide.md) | Runtime subsystems, save/world format compatibility, and where engine changes belong |
| [Architecture](architecture.md) | Layer ownership (`common` / `client` / `server`), simulation model, and rendering boundaries |
| [Development & Testing](development.md) | Platform toolchains, CMake presets, CTest tiers, and local validation workflow |
| [Engine/Game Boundary](engine-game-boundary.md) | Module separation contract for reusable engine targets and separately composed games |
| [Known Limitations](known-limitations.md) | Current boundaries and explicitly deferred capabilities |
| [Roadmap](roadmap.md) | Milestone scope and release tracking ([Generated dependency graph](roadmap-generated.md)) |
| [Doxygen Main Page](index.md) | Landing page for the generated C++ API reference |
| [Player Guide](@ref player-guide) | Starting, controls, saves and current limits |
| [Server Host Guide](@ref server-host-guide) | What the headless server can and cannot do |
| [Modder Guide](@ref modder-guide) | What exists for modding today, and what is planned |

---

## World Generation & Distant World

| Document | Description |
|---|---|
| [SHIELD SDF Contract](shield/sdf-contract.md) | Authoritative signed-distance terrain sampling, noise routing, and meshing invariants |
| [Distant World Contract](distant-world.md) | 16 km volumetric far representation, distant policy, and streaming performance contract |
| [Active Regions](active-regions.md) | Persistent region ownership, scheduling cadence, and authority rules |
| [Far-World Horizon v2](far-world-horizon-v2.md) | Horizon ladder, far-volume generation, meshing, reconciliation, and memory budgets |
| [Pristine Far Pages](@ref far-pristine-pages) | Count-bounded cave depth extensions and pristine terrain pages |
| [Far Authority Overlay](far-authority-overlay.md) | `FSV1` byte layout, limits, and refusal table for edit-baked far bricks |
| [Far-range audit](@ref far-range-audit) | What limits views beyond 16 km, and a proposed order of work |
| [DirectStorage comparison](@ref directstorage-comparison) | Unmeasured paper study of streaming I/O changes |
| [Terrain Resolution Options](development/terrain-resolution-options.md) | Band-limited presets and half-metre authoritative grid comparison |

---

## Rendering, Motion & Visual QA

| Document | Description |
|---|---|
| [Motion History](@ref motion-history) | Render-owned temporal history, motion vectors, and reconstruction contracts |
| [HDR & Post-Processing](@ref hdr-post) | Tone mapping, exposure, and post-processing stages |
| [Decals](@ref decals) | Projected decal pipeline and attribution |
| [Visual Catalog](visual-catalog.md) | Maintained visual scenario groups ([Baselines](visual-baselines.md) · [Regression guide](visual-regression.md)) |
| [Shader-Ball Look-Dev](@ref shaderball-lookdev) | Finish class calibration under pinned lighting rigs |
| [GPU Capture Recipe](gpu-capture-recipe.md) | Named passes, RenderDoc / Nsight Graphics captures, and CPU-side PIX timing |
| [Vulkan Hardware Run](@ref vulkan-hardware-run) | Recording a run for one GPU vendor |
| [World Anomaly Sweep](development/world-anomaly-sweep.md) | Headless seam, prop, and roof anomaly checks |

---

## Authoring, Prop Kits & Scripting

| Document | Description |
|---|---|
| [Prop Kit Contract](@ref prop-kit-contract) | Pinned asset kits, variation sets, exclusions, and validation ([Kit checks](@ref prop-kit-check)) |
| [Compiled Prefab Runtime](compiled-prefab-runtime.md) | ECS hierarchy loading from pinned authoring generations |
| [Installed Static Preview](static-preview.md) | Neutral production renderer, materials, camera, and capture API |
| [Persistent Viewport Host](persistent-viewport.md) | Authenticated complete-state viewport updates and Blender integration |
| [Authoring Recipes](authoring-recipes.md) | Reviewed Blender ID repairs and authoring workflows |
| [Game Assets](game-assets.md) | Acquiring the versioned asset packs, provenance records, offline staging, and repair |
| [Held Item Contracts](item-contracts.md) | Model, rig, animation, action and effect evidence for catalogue items |
| [Lua Scripting](scripting.md) | Supported scripting API surface and sandbox boundaries |
| [Static Mesh & Texture Import](static-mesh-import.md) | Mesh conversion ([Texture import](texture-import.md) · [Static morphs](static-morph-assets.md)) |

---

## Simulation, Audio, UI & Persistence

| Document | Description |
|---|---|
| [Creature Entities](creature-entities.md) | Creature simulation, perception, rosters, and persistence |
| [Hunters that attack players](hunter-attacks.md) | When hunting animals warn, attack and leave a player alone |
| [Destruction](@ref destructible-props) | Fracture sets, sidecars, and structural breakup |
| [Surface Weather](@ref surface-weather) | Wetness, snow, and weather surface state |
| [Deterministic Work Budgets](deterministic-work-budgets.md) | Bounded per-tick work and payload profiles ([Telemetry](sim-budget-telemetry.md)) |
| [LAN Discovery and Public Directory](@ref server-discovery) | Beacon limits, host leases and standalone directory deployment |
| [Audio Release Policy](audio-release-policy.md) | Shipping audio defaults, `--no-audio` capture contract, and device behavior |
| [Sound Engine](audio-sound-engine.md) | Sound events, default mix, placement, device recovery, and tests without a device |
| [Voice Packs](@ref audio-voice-packs) | Spoken-line packs: manifests, binary performance format, loudness, export and memory limit |
| [Developer Console](developer-console.md) | Commands, bindings, and diagnostics ([UI & Input Services](@ref ui-input-services)) |
| [Recovery & Durability](recovery-durability-qualification.md) | Crash recovery, save verification, and regional admission contracts |

---

## CI, Quality Gates & Releases

| Document | Description |
|---|---|
| [Local Checks](ci/local-checks.md) | Fast pre-push checks, formatting, and contract verification |
| [Performance Measurement](performance.md) | Statistical benchmark comparison and regression thresholds |
| [Profiling](profiling.md) | Which profiling layer answers which question; `tools/perf/profile.py` record, report, compare, check, client frames |
| [Strict Diagnostics Ratchet](development/ratchet.md) | Compiler warning ratchet and deferral workflow |
| [Code Naming Standard](development/naming.md) | Type, file, and identifier conventions |
| [Windows Daily Runner](windows-daily-runner.md) | Self-hosted MSVC/MSYS2 proof workflow and prerequisites |
| [CI Qualification Capture](ci-qualification-capture.md) | Binary-bound qualification evidence and artifacts |
| [Release Notes](release-notes-v0.3.3.md) | `v0.3.3` release summary ([v0.3.2](release-notes-v0.3.2.md), [v0.3.0](release-notes-v0.3.0.md)) |
| Release Tooling (`tools/release/README.md`) | Automated release cuts, signing, SBOMs, and publication gate verification |
