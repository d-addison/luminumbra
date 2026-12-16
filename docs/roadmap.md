# Coordinated delivery roadmap

Updated December 14, 2026. Engine, game and art-pack versions can differ.
Milestones describe objectives. Release records identify what was published
and which checks applied.

## Current state

**v0.3.2 is released.** The performance overhaul followed v0.3.0 directly.
v0.3.1 was never released. Its planned work was folded into v0.3.2.
The [release notes](release-notes-v0.3.2.md) describe the packages, SBOMs,
attestations, reused qualification runs and owner exemptions. The
six gates in `docs/release-gates/v0.3.2.json` identify the qualified revision.
They do not certify the expanded distant-world contract.

**v0.3.3 is the current milestone.** It covers distant creatures and far-world
binding. v0.3.4 qualifies that work on one candidate. The
[implementation and acceptance map](distant-world-implementation-status.md)
pairs each capability with source and regression evidence.

- **Landed infrastructure.** The renderer has five-tier terrain generation,
  meshing, build queues, residency and upload accounting. Edit baking and
  overlay I/O have standalone tests. The host schedules regions and saves
  clock, ledger, chunk, ground-object, field,
  foliage and water state. See `GameSession::RunRegionScheduler` and
  `SaveWorldStateToImpl` in `src/luminumbra_common/world/GameSession.cpp` and
  `SessionSavesAndReloadsParkedEditedChunk` in `test/common/WorldDurableResidency_test.cpp`.
- **Saved-world Ladder binding.** The default Ladder request activates the
  session host in `src/luminumbra_client/main_client.cpp`. Legacy stays effective
  until immutable authority is admitted. See
  `test_reference_ladder_request_installs_session_authority_without_diagnostics`
  in `test/rendering/test_upload_budget_wiring.py`. Native qualification and
  durable edit propagation remain open.
- **Outstanding creature implementation.** `BuildCreatureSnapshot` and
  `ApplyCreatureSnapshot` in `src/luminumbra_common/ai/CreaturePersistence.cpp`
  support codec round trips (`EveryComponentAndEveryFieldRoundTripsBitExactly`
  in `test/persistence/creature_persistence_test.cpp`). Session persistence,
  ownership, coarse simulation, promotion and complete ecology continuation
  still belong to v0.3.3.
- **Deferred native qualification.** v0.3.4 requires integrated Ladder,
  performance, save/load, replay and lockstep evidence. `aggregate` in
  `tools/perf/run_qualification.py` keeps expanded qualification false.
  `test_full_matrix_with_recorded_poses` in `tools/perf/test_run_qualification.py`
  exercises the incomplete matrix.

### Publication history

v0.3.0 was published on 2026-10-16 as a signed source-only tag and GitHub
release with owner-waived native gates. Release workflow run `38946965088`
failed at “Verify release gates”. No SBOM, checksums or build attestation
were uploaded by that run. The [v0.3 acceptance record](v0.3-acceptance.md)
preserves the download verification gap and the original release plans.
Use the v0.3.2 records above for the later release.

### Historical recovery verification

The September 13 UCRT job passed 2,245 of 2,250 cases at its recorded revision;
the surface-loading guard and three render-process timeouts did not pass. All
three timed-out processes emitted captures before termination. Separate historical
native runs passed the unchanged loading guard and original render cases on NVIDIA
and CI-pinned Mesa 26.1.7 llvmpipe. Different hardware and toolchains keep these
non-reproductions separate from CI and original-hang causal closure. Later
Debug/ASan and native records supersede the failed `ff0362b` baseline in their
recorded scopes. None of these historical records qualifies a new candidate.
The Blender identity review/undo package retains its 22 recorded native checks;
visual approval and Linux native editor qualification remain outstanding.

An implementation is code present in a revision. Verification identifies the
tested revision, environment, scope and evidence. Merging integrates code into a
branch. Publication delivers artifacts with independently checked identities.

The engine owns budget enforcement and qualification mechanisms; the game owns
authored rates, activation data and populator policy. Future content/data
distribution and optional non-Steam loading remain game obligations. All v0.4
commitments remain assigned.

## Milestones and ownership

| Coordinated milestone | This repository | Counterpart repository |
|---|---|---|
| [v0.3.0 — Acceptance and release](https://github.com/d-addison/luminumbra/milestone/1) | Published as a signed source-only release with the native gate waiver recorded above. | [Separate content, save and visual acceptance](https://github.com/d-addison/luminumbra-game/milestone/1) |
| [v0.3.2 — Performance overhaul](https://github.com/d-addison/luminumbra/milestone/10) | Released. See the [release notes](release-notes-v0.3.2.md) for scope and exemptions. | The release smoke runs used the game asset pack. |
| [v0.3.3 — Distant creatures and far-world binding](https://github.com/d-addison/luminumbra/milestone/11) | Current. Integrate persistent wildlife, Ladder in ordinary sessions, edits across all tiers, the edited-world tour and reviewed streaming limits. | Authored population and activation policy, populated worlds and edit workloads. |
| [v0.3.4 — Distant-world verification and hardening](https://github.com/d-addison/luminumbra/milestone/12) | Qualify one candidate across all coverage, timing, budget and determinism checks. Resolve failures without weakening gates. | Matching content identities, composed scenes and visual evidence. |
| [v0.3.5 — Engine/SDK foundations and separation](https://github.com/d-addison/luminumbra/milestone/2) | Installed SDK, independent consumer, game-free hosts, lifecycle and state registration, optional field and behavior modules, UI services and dependency checks. | [Populated compatibility fixtures, mechanics and content extraction, standalone launchers and script composition](https://github.com/d-addison/luminumbra-game/milestone/2) |
| [v0.4.0 — Continuing-world multiplayer](https://github.com/d-addison/luminumbra/milestone/3) | Verify default regional continuation at 30 Hz (#320), checkpoints, catch-up, first joins, identity-preserving reconnect, two-peer lockstep reconnect, physical avatars, discovery and live transport. | [Host, join and reconnect flows, browser, physical avatars, network AI clients and composed previews](https://github.com/d-addison/luminumbra-game/milestone/3) |
| [v0.5.0 — Environmental audio](https://github.com/d-addison/luminumbra/milestone/4) | Diffuse RT60 DSP, weather-loop lifecycle, thunder propagation and device-independent decoding/graph acceptance. | [Soundscape/event integration, authored acoustic tuning and audible packaged acceptance.](https://github.com/d-addison/luminumbra-game/milestone/4) |
| [v0.6.0 — Dynamic motion history](https://github.com/d-addison/luminumbra/milestone/5) | Previous rendered transforms/bones, history validity, depth disocclusion and reset/resource/performance qualification. | [Animated avatar/wildlife fixtures and real gameplay/world-transition history acceptance.](https://github.com/d-addison/luminumbra-game/milestone/5) |
| [v0.7.0 — Rendering foundation — provisional](https://github.com/d-addison/luminumbra/milestone/6) | Production backend, capability settings, native Windows/Linux/Proton hardware coverage and views beyond the five-tier ladder. The 16 km campaign belongs to v0.3.4. | [Composed scene/UI parity, terrain/material/weather/water/long-view acceptance and scalable settings.](https://github.com/d-addison/luminumbra-game/milestone/6) |
| [v0.8.0 — Reconstruction and latency — provisional](https://github.com/d-addison/luminumbra/milestone/7) | Qualified reconstruction, dynamic resolution, latency and prerequisite-gated optional frame generation. | [Effective player settings and representative visual/input workloads.](https://github.com/d-addison/luminumbra-game/milestone/7) |
| [v0.9.0 — Lighting and effects — provisional](https://github.com/d-addison/luminumbra/milestone/8) | Improved raster lighting, optional hybrid RT/denoising and reusable field-effect interfaces. | [Game lighting integration and proposed aether visuals, provisionally placed pending architecture review.](https://github.com/d-addison/luminumbra-game/milestone/8) |

Full installed SDK delivery and game extraction in Foundations depend on
independently verified v0.3 publication **and** the agreed architecture and
implementation approval. Accepted ownership/authoring direction is recorded
in [Engine/game ownership](engine-game-boundary.md). Roadmap population does not
waive that implementation gate. The optional [authoring tools](compiled-prefab-runtime.md)
may be refreshed and qualified separately. v0.7–v0.9 remain provisional.

The foundation precedes substantial v0.4 work and does not renumber or reduce its
commitments. Keep authoritative first-time joins, continuing reconnect, strict
two-established-peer lockstep reconnect, discovery/directory/browser, physical
generated avatars, ordinary-protocol AI clients and runnable previews after
completed slices. Public discovery does not itself provide NAT traversal or
imply host migration, matchmaking or private Steam relay availability.

### Body controller milestones

The [body controller design](plans/body-controller.md) and
[implementation lanes](plans/body-controller-tasks.md) are under review.
Implementation follows owner review and publication of v0.3.3. Milestone 16
(A) covers the shared intent core, biped movement, handling and prediction.
Milestone 17 (B) extends it to creature bodies, possession, mounts and active
ragdoll. Both gate correctness and native visuals. Timing and comparative
A/B evidence belong to milestone 7 (v0.8.0).

### Prop kit v2

Milestone 18 covers props, moving pieces, materials and acoustics. The
[engine contracts](plans/prop-kit-v2.md) and [implementation waves](plans/prop-kit-v2-tasks.md)
start with offline producer admission. One working village must pass the
combined proof before the full catalogue rolls out. Native timing belongs
to v0.8.0.

## Limits and acceptance still tracked

The [distant-world contract](distant-world.md) limits qualification to within
32 km of the origin. Both Quality (1.0) and Performance (0.67) cover
3840×1600 and 3440×1440. Report the 8.33 ms target separately from the
16.67 ms p99 floor. Qualification does not extend to floating-origin travel,
other graphics backends or remote far-overlay replication.

Keep the [historical release evidence](v0.3-acceptance.md) for client hangs,
server crash diagnostics, Windows tooling, hardware coverage and visual
findings. The 120-second UCRT64 guard still applies. Separate native runs,
live transport checks and composed visual and audio verdicts require their
own evidence. See the [audio release policy](audio-release-policy.md) and
[session identity contract](development/system-config-identity.md) for
startup and compatibility requirements.

## Work-package index

Each issue records owner, recovery state, remaining changes, dependencies,
acceptance and evidence required for closure. Capability and game-integration
issues link to one another; closing a counterpart does not automatically close
its integration. Visual reports retain reproduction context, expected/observed
behavior, revision/evidence identities, cause status, fix revision and packaged
verification.

### v0.3.0 — Acceptance and release

These entries preserve the findings and limits recorded for that release.
References to pending checks and the final candidate apply to the original
investigation. The [release record](v0.3-acceptance.md) also covers the
shipping defaults, session and content identity, the 10-second TCP Hello
deadline (#315), revision-6 preset fallback, replication defaults and the
five-minute server autosave. The [source release notes](release-notes-v0.3.0.md)
record compatibility limits.

- [issue #58 — Finish verified game-content acquisition and Linux/Windows CI](https://github.com/d-addison/luminumbra/issues/58) — Existing pack verification is recorded; final composed content acceptance remains unqualified.
- [issue #59 — Complete authored tree materials, LODs and full-sphere impostors](https://github.com/d-addison/luminumbra/issues/59) — Existing pack verification is recorded; final composed content acceptance remains unqualified.
- [issue #60 — Bound saved-world catalog validation without blocking the UI](https://github.com/d-addison/luminumbra/issues/60) — Implemented — background validation and responsiveness regressions; final native-package evidence remains separate.
- [issue #61 — Verify packaged saved-world lifecycle and authority replacement](https://github.com/d-addison/luminumbra/issues/61) — Implemented — lifecycle and native refusal fixtures; the original record lacked full native evidence.
- [issue #62 — Verify saved terrain edits across hierarchical culling boundaries](https://github.com/d-addison/luminumbra/issues/62) — Implemented corrections and regressions; complete packaged/native acceptance remains unqualified.
- [issue #63 — Verify no-UI saved-world loading and capture lifecycle](https://github.com/d-addison/luminumbra/issues/63) — Implemented corrections and regressions; complete packaged/native acceptance remains unqualified.
- [issue #65 — Investigate white ground patches in settled native scene](https://github.com/d-addison/luminumbra/issues/65) — Implemented correction; final composed scene approval remains unqualified.
- [issue #66 — Investigate purple shadows in settled native scene](https://github.com/d-addison/luminumbra/issues/66) — Implemented correction; final composed scene approval remains unqualified.
- [issue #67 — Investigate visible stars in settled native ground scene](https://github.com/d-addison/luminumbra/issues/67) — Cause classified as foreground motes; final composed scene approval remains unqualified.
- [issue #68 — Qualify serial loading, networking soak and performance gates](https://github.com/d-addison/luminumbra/issues/68) — Partial — historical soak/comparison evidence; the original record lacked complete candidate captures and pins. Startup acceptance is amended to audio on, with explicit `--no-audio` qualification commands; native startup/settings/package proof remains pending under the [audio policy](audio-release-policy.md).
- [issue #69 — Resolve or qualify the intermittent server-load crash independently](https://github.com/d-addison/luminumbra/issues/69) — Implemented capture and qualification tooling; original cause and native evidence remain unqualified.
- [issue #70 — Independently verify, promote and publish signed source-only v0.3.0](https://github.com/d-addison/luminumbra/issues/70) — Published 2026-10-16 as a signed source-only tag and release with the native gates waived; the Release workflow (run 38946965088) failed at "Verify release gates", so no SBOM, checksums or attestation are attached and the download is not independently verified. Final-candidate startup acceptance follows the amended [audio policy](audio-release-policy.md): ordinary startup has audio on; qualification commands pass `--no-audio` explicitly. Native startup/settings/package proof remains pending.
- [issue #71 — Deliver a newly named verified private client/server preview](https://github.com/d-addison/luminumbra/issues/71) — Delivery remains an uncompleted, separate obligation. Ordinary packaged client startup has audio on; preview launchers pass `--no-audio` explicitly under the amended [audio policy](audio-release-policy.md). Exact-package startup/settings, saved-world and clean-exit qualification remains pending.
- [issue #107 — Apply storm composition consistently to terrain and grass](https://github.com/d-addison/luminumbra/issues/107) — Implemented; final-candidate native acceptance remains separately recorded.
- [issue #108 — Align grass cloud-shadow projection with the terrain cloud field](https://github.com/d-addison/luminumbra/issues/108) — Implemented; final-candidate native acceptance remains separately recorded.
- [issue #109 — Classify the high-view live-to-distant terrain material seam](https://github.com/d-addison/luminumbra/issues/109) — Classified — aerial haze/detail continuity findings recorded; broader visual qualification was outside that result.
- [issue #110 — Correct glass shared-depth attachment and resize lifetime](https://github.com/d-addison/luminumbra/issues/110) — Implemented; final-candidate native acceptance remains separately recorded.
- [issue #112 — Keep glass background sampling aligned at reduced render scales](https://github.com/d-addison/luminumbra/issues/112) — Implemented; final-candidate native acceptance remains separately recorded.
- [issue #113 — Keep the local walking capsule above terrain at world entry](https://github.com/d-addison/luminumbra/issues/113) — Implemented; final-candidate native acceptance remains separately recorded.
- [issue #115 — Resolve native MSVC terrain-height hash divergence without weakening pins](https://github.com/d-addison/luminumbra/issues/115) — Implemented; final-candidate native acceptance remains separately recorded.
- [issue #119 — Generate and verify a conformant SPDX source-release inventory](https://github.com/d-addison/luminumbra/issues/119) — Generator and verification tooling implemented; no SBOM, checksums or attestation were uploaded for v0.3.0 because its Release workflow run failed, so that run could not verify the published download.
- [issue #120 — Apply render benchmark camera and time before streaming and rendering](https://github.com/d-addison/luminumbra/issues/120) — Implemented; final-candidate native acceptance remains separately recorded.
- [issue #127 — Establish the cause of the native client hang and repair the per-frame audio log](https://github.com/d-addison/luminumbra/issues/127) — Logging repair and watchdog instrumentation implemented; original mechanism unproven and native qualification pending at the time.
- [issue #163 — Qualify ambient SIMD determinism without changing established goldens](https://github.com/d-addison/luminumbra/issues/163) — Implemented portability repair and receipt tooling; the original record lacked candidate captures and pins.

### v0.3.2 — Performance overhaul

The [published scope](release-notes-v0.3.2.md) includes terrain meshing,
render passes, the shader cache, GPU timers and performance observations.
Keep the earlier delivery and acceptance records separate from the expanded
distant-world evidence.

- [#77](https://github.com/d-addison/luminumbra/issues/77) documents the
  [developer console](developer-console.md), including typed commands, help,
  history and bounded logs. Earlier performance work included staged entry
  ([#391](https://github.com/d-addison/luminumbra/issues/391)), graphics presets
  ([#393](https://github.com/d-addison/luminumbra/issues/393)) and deterministic
  work budgets ([#396](https://github.com/d-addison/luminumbra/issues/396)).
- The [contract review](https://github.com/d-addison/luminumbra/issues/126),
  [reversed-Z prerequisite](https://github.com/d-addison/luminumbra/issues/130)
  and [render tooling](https://github.com/d-addison/luminumbra/issues/241)
  precede the native campaign. The [visual acceptance record](v0.3-acceptance.md)
  retains the original scene findings for [#64](https://github.com/d-addison/luminumbra/issues/64).
- The [regional continuation work](https://github.com/d-addison/luminumbra/issues/242)
  builds on the [persisted clock](https://github.com/d-addison/luminumbra/issues/134)
  and [ground objects](https://github.com/d-addison/luminumbra/issues/139).
  See `GameSession::RestoreWorldClock` and `AdvanceGroundObjects` in
  `src/luminumbra_common/world/GameSession.cpp`, `ServerAutosaveAndFullSnapshotCarryTheAbsoluteClock`
  in `test/persistence/world_open_refusal_test.cpp` and
  `ResumedSessionMatchesUninterruptedGroundObjectsAndHash` in
  `test/common/GameSessionHeadlessWorld_test.cpp`.

### v0.3.3 — Distant creatures and far-world binding

- **Ordinary sessions.** [#131](https://github.com/d-addison/luminumbra/issues/131)
  and [#392](https://github.com/d-addison/luminumbra/issues/392) require effective
  Ladder through 16,384 m including caves, with explicit reasons for fallback.
  The original edited-SDF deferral [#249](https://github.com/d-addison/luminumbra/issues/249)
  is closed.
  `FarWorldSessionController::Attach` in `src/luminumbra_client/rendering/FarWorldSessionController.cpp`
  has a `SavedBindingBecomesEffectiveLadder` test in
  `test/rendering/FarWorldSessionController_test.cpp`. The
  [diagnostics-only path](distant-world-implementation-status.md)
  still needs production integration.
- **Edits and budgets.** [#132](https://github.com/d-addison/luminumbra/issues/132)
  requires deterministic all-tier publication, reload after eviction,
  byte-preserving refusals, pristine saves without overlays and a measured
  edited tour. [#133](https://github.com/d-addison/luminumbra/issues/133)
  requires reviewed residency and streaming limits. Separate diagnostic
  calibration from production runs ([#2225](https://github.com/d-addison/luminumbra/issues/2225)).
- **Creatures.** [#137](https://github.com/d-addison/luminumbra/issues/137),
  [#251](https://github.com/d-addison/luminumbra/issues/251) and
  [#362](https://github.com/d-addison/luminumbra/issues/362) cover strict
  distant policy, identity and persistent wildlife. Account for ownership in
  [idle eviction](https://github.com/d-addison/luminumbra/issues/2223) and
  prove [populated continuation](https://github.com/d-addison/luminumbra/issues/2224)
  with a 30-minute headless run, travel that stops at frozen borders,
  deterministic promotion and demotion, save/load equality and replay. See the
  [creature implementation gaps](distant-world-implementation-status.md).
- **Regional evidence.** For [#135](https://github.com/d-addison/luminumbra/issues/135),
  `EnabledReplayMatchesAcrossWorkers` in `test/common/ActiveRegionAcceptance_test.cpp`
  compares schedule digests, ledger bytes and authority hashes across workers
  1, 2 and 4. Keep the separate requirements for shipping record/replay,
  the edited-save tour ledger dump, feature-off comparisons and representative
  large saves.
- **Performance targets.** [#404](https://github.com/d-addison/luminumbra/issues/404)
  tracks 120 fps (p99 ≤8.33 ms) on High and Ultra on the reference PC and
  60 fps (p99 ≤16.67 ms) on Low at 1080p with four cores and a GTX 1060 or
  RX 580 class GPU. The stretch target is 240 fps. Use the separate
  [distant-world measurement contract](distant-world.md)
  for [#128](https://github.com/d-addison/luminumbra/issues/128).

### v0.3.4 — Distant-world verification and hardening

- [#2227](https://github.com/d-addison/luminumbra/issues/2227) requires pinned
  poses, traversal scripts and world identities. Qualify all four horizon
  presets with independent wanted sets, settlement within 90 seconds, at most
  2% below-horizon sky, no seam bands and no outer edge. Include caves and
  persisted edits. Require **36 rendering cells** at p99 ≤16.67 ms and
  **32 far-budget cells** with approved limits enforced. The
  [evidence map](distant-world-implementation-status.md)
  lists the distinct workloads, profiles, displays and remaining blockers.
- Verify regional [fields and storms](https://github.com/d-addison/luminumbra/issues/136),
  [foliage and water](https://github.com/d-addison/luminumbra/issues/138),
  [state hashes and diagnostics](https://github.com/d-addison/luminumbra/issues/140)
  and [simulation budgets](https://github.com/d-addison/luminumbra/issues/129).
  Retain paired flag-state evidence and the activation and freezing log.
  The [headless 20 km route](@ref far-world-drift) for
  [#2228](https://github.com/d-addison/luminumbra/issues/2228) complements the
  short `Test-MovingResidency` smoke in `tools/gates/validate-engine-frontier.ps1`.
- [#141](https://github.com/d-addison/luminumbra/issues/141) and
  [#2229](https://github.com/d-addison/luminumbra/issues/2229) require
  revision-matched native results, save/load continuation, replay and
  lockstep equality, feature-off compatibility, budget approvals and the
  requirement-to-evidence matrix. Reject stale, missing, Legacy or unevaluated
  evidence. Preserve historical receipt compatibility.

### v0.3.5 — Engine/SDK foundations and separation

- [issue #72 — Refresh architecture and SDK roadmap for the single implementation approval](https://github.com/d-addison/luminumbra/issues/72)
- [issue #73 — Introduce native module lifecycle and deterministic scheduling contracts](https://github.com/d-addison/luminumbra/issues/73)
- [issue #74 — Export an installed SDK and build an independent consumer](https://github.com/d-addison/luminumbra/issues/74)
- [issue #75 — Register configuration, content and authoritative state through engine interfaces](https://github.com/d-addison/luminumbra/issues/75)
- [issue #76 — Establish shared UI focus, capture, cursor and navigation services](https://github.com/d-addison/luminumbra/issues/76)

  The [developer console](developer-console.md) provides centralized callback
  routing, explicit developer/RmlUi focus, held-key release quarantine and
  cursor ownership. It supports typed commands, generated help, session
  history and bounded logs. These are client presentation services.
  General engine-wide navigation/module APIs, scripting and arbitrary simulation
  setters remain outside this delivered subset.

- [issue #78 — Register inspection panels, truthful profiling and local capture bundles](https://github.com/d-addison/luminumbra/issues/78)
- [issue #79 — Enforce game-free engine targets, headers, content and startup in CI](https://github.com/d-addison/luminumbra/issues/79)
- [issue #104 — Provide optional channel-neutral field simulation services](https://github.com/d-addison/luminumbra/issues/104)
- [issue #105 — Expose reusable resource, lifecycle and AI behavior building blocks](https://github.com/d-addison/luminumbra/issues/105)
- [issue #106 — Establish script and component authoring without engine recompilation](https://github.com/d-addison/luminumbra/issues/106)
- [issue #142 — Provide scheduled game-event mechanisms](https://github.com/d-addison/luminumbra/issues/142)
- [issue #143 — Preserve scene placement when compiling static glTF meshes](https://github.com/d-addison/luminumbra/issues/143)
- [issue #144 — Normalize skin imports and preserve animation interpolation](https://github.com/d-addison/luminumbra/issues/144)
- [issue #145 — Add the installed geometry build service with atomic generation publication](https://github.com/d-addison/luminumbra/issues/145)
- [issue #146 — Add Blender geometry authoring through installed tools](https://github.com/d-addison/luminumbra/issues/146)
- [issue #147 — Preserve inline texture alpha coverage at authored cutoffs](https://github.com/d-addison/luminumbra/issues/147)

- [issue #146 — Qualify remaining visual and native Linux acceptance for the merged Blender identity review/undo package](https://github.com/d-addison/luminumbra/issues/146)
- [Implemented optional prefab consumption, installed static preview and Blender viewport; native qualification remains separate](compiled-prefab-runtime.md)

### v0.4.0 — Continuing-world multiplayer

- [issue #320](https://github.com/d-addison/luminumbra/issues/320) — Verify default regional foliage and water continuation within the 30 Hz tick budget.
- [issue #80 — Capture and restore versioned complete runtime checkpoints](https://github.com/d-addison/luminumbra/issues/80)
- [issue #81 — Admit first-time players to continuing authoritative worlds](https://github.com/d-addison/luminumbra/issues/81)
- [issue #82 — Reconnect identities through ordered catch-up and replication](https://github.com/d-addison/luminumbra/issues/82)
- [issue #83 — Provide LAN discovery and a self-hostable public directory service](https://github.com/d-addison/luminumbra/issues/83)
- [issue #84 — Complete server-authoritative physical avatar input and prediction](https://github.com/d-addison/luminumbra/issues/84)
- [issue #85 — Qualify live GNS transport and bounded multiplayer fault/load behavior](https://github.com/d-addison/luminumbra/issues/85)
- [issue #114 — Qualify local movement and idle support on sloped terrain](https://github.com/d-addison/luminumbra/issues/114)

### v0.5.0 — Environmental audio

- [issue #86 — Implement diffuse RT60 reverb with allocation-free DSP](https://github.com/d-addison/luminumbra/issues/86)
- [issue #87 — Complete wind/rain audio loop lifecycle and smooth transitions](https://github.com/d-addison/luminumbra/issues/87)
- [issue #88 — Qualify bounded thunder reflections, absorption and propagation timing](https://github.com/d-addison/luminumbra/issues/88)
- [issue #89 — Verify audio decoding, routing and graph teardown without devices](https://github.com/d-addison/luminumbra/issues/89)

### v0.6.0 — Dynamic motion history

- [issue #90 — Track previous rendered transforms and bone palettes](https://github.com/d-addison/luminumbra/issues/90)
- [issue #91 — Add per-resource history validity and depth disocclusion](https://github.com/d-addison/luminumbra/issues/91)
- [issue #92 — Qualify temporal quality, bounded history and performance](https://github.com/d-addison/luminumbra/issues/92)

### v0.7.0 — Rendering foundation — provisional

- [issue #93 — Select and deliver a production rendering backend](https://github.com/d-addison/luminumbra/issues/93)
- [issue #94 — Expose truthful capability-based graphics settings](https://github.com/d-addison/luminumbra/issues/94)
- [issue #95 — Design and qualify longer views, depth precision and residency boundaries](https://github.com/d-addison/luminumbra/issues/95)
- [issue #96 — Qualify backend/platform parity and scalable hardware tiers](https://github.com/d-addison/luminumbra/issues/96)

### v0.8.0 — Reconstruction and latency — provisional

- [issue #97 — Qualify NVIDIA and cross-vendor reconstruction integrations](https://github.com/d-addison/luminumbra/issues/97)
- [issue #98 — Integrate dynamic resolution with valid reconstruction history](https://github.com/d-addison/luminumbra/issues/98)
- [issue #99 — Integrate and measure supported latency controls](https://github.com/d-addison/luminumbra/issues/99)
- [issue #100 — Qualify optional frame generation after base-frame and UI prerequisites](https://github.com/d-addison/luminumbra/issues/100)

### v0.9.0 — Lighting and effects — provisional

- [issue #101 — Improve scalable raster lighting and shadows](https://github.com/d-addison/luminumbra/issues/101)
- [issue #102 — Qualify optional hybrid ray tracing and denoising](https://github.com/d-addison/luminumbra/issues/102)
- [issue #103 — Provide bounded field-to-render effect extension interfaces](https://github.com/d-addison/luminumbra/issues/103)
