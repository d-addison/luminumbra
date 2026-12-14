# Distant-world implementation and acceptance gaps

Reviewed December 13, 2026. The [contract](distant-world.md) defines the target.
Use this map for current source and the [roadmap](roadmap.md) for ownership.
v0.3.1 was never released. The [v0.3.2 release notes](release-notes-v0.3.2.md)
describe the approved exceptions for that release. Its six gate results are
in `docs/release-gates/v0.3.2.json`. The [v0.3 acceptance record](v0.3-acceptance.md)
preserves earlier plans and receipts.

The current milestone is [v0.3.3 — Distant creatures and far-world binding](https://github.com/d-addison/luminumbra/milestone/11).

- **Landed infrastructure** includes five volumetric tiers, bounded build and
  upload queues, committed terrain reads, edit baking and regional
  simulation with indexed saves.
- **Diagnostics-only binding** can connect Ladder to a running session.
  Ordinary supported sessions still need production binding in v0.3.3.
- **Outstanding creature implementation** in v0.3.3 includes session persistence,
  ownership and coarse travel with deterministic promotion and demotion.
- **Deferred native qualification** belongs to v0.3.4. The tests below identify
  what can be checked in isolation. They confer no native or visual approval.

## Landed infrastructure

### Regional simulation and saves

The packaged `data/common/systems.json` enables `sim.active_regions`. In
`src/luminumbra_common/world/GameSession.cpp`, `GameSession::GameSession`
selects regional water, host integration and elapsed-time consumers.
`TickSimulation` runs the regional schedule. The v0.4.0 performance obligation
([#320](https://github.com/d-addison/luminumbra/issues/320)) is to demonstrate
default continuation within the 30 Hz tick budget.

- **Clock, cadence and hashes.** `GameSession::RunRegionScheduler` calls
  `ActiveRegionLedger::schedule` in `src/luminumbra_common/world/ActiveRegionLedger.cpp`.
  `GameSession::FoldClockIntoEcologyHash` includes the clock, ledger, ground
  objects, pending notifications and field pages when enabled.
  `test/common/ActiveRegionAcceptance_test.cpp` covers worker replay and the
  disabled path in `EnabledReplayMatchesAcrossWorkers` and
  `DisabledInputsLeaveHashesAndSaveMembersUnchanged`.
- **Durable authority.** `GameSession::SaveWorldStateToImpl` and
  `ReadPreparedWorldState` handle indexed saves and reloads. See
  `SessionSavesAndReloadsParkedEditedChunk` and
  `FailedWholeSaveRetainsDirtyParkedPayloadAndInventory` in
  `test/common/WorldDurableResidency_test.cpp`. Restoring a chunk is distinct
  from publishing an edited far tile.
- **Regional consumers.** `PrepareScheduledFieldPages`, `AdvanceRegionalWeather`,
  `CaptureRegionalScent`, `AdvanceEnergy`, `AdvanceGroundObjects` and
  `PublishRegionCompletedWork` in the same session implementation cover the host
  steps. `test/common/GameSessionHeadlessWorld_test.cpp` exercises
  `ScheduledFieldsPreserveOrderAndCompletedWorkAcrossReopen`,
  `RegionalWeatherSpawnAndStrikeContinueAcrossReopen`,
  `ActiveScentContinuesBitExactlyAcrossReopenAtCurrentSpawn`,
  `RegionalEnergySavesObserveAndReopenContinuesOwnerCadence`,
  `ResumedSessionMatchesUninterruptedGroundObjectsAndHash` and
  `SchedulerFaultStopsTheFrameAndLeavesASavableConsistentSession`.
- **Foliage and water.** `TickSimulation` captures foliage windows and calls
  `UpdateRegionalWaterFromSimulation`. `WaterSystem::ExecuteRegionalPlan` in
  `src/luminumbra_common/systems/RegionalWater.cpp` applies the water plan.
  See `ReopenPreservesNextDueWindow` in `test/sim/RegionalCadenceIntegration_test.cpp`
  and `BoundaryWaterAndFreezeIgnoreCameraFramesAndRestore` in
  `test/common/GameSessionHeadlessWorld_test.cpp`.

### Dimensions and limits retained

`FarTierAt` and `FarTierForHorizontalDistance` in
`src/luminumbra_common/world/FarTierTable.h` define the ladder.
`test/common/FarTierTable_test.cpp` checks `PublishedValues` and
`HorizontalDistanceBoundaries`.

| Tier | Sample spacing | Brick edge | Tile edge | Horizontal outer radius |
|---|---:|---:|---:|---:|
| V1 | 4 m | 16 m | 512 m | 1,024 m |
| V2 | 8 m | 32 m | 1,024 m | 2,048 m |
| V3 | 16 m | 64 m | 2,048 m | 4,096 m |
| V4 | 32 m | 128 m | 4,096 m | 8,192 m |
| V5 | 64 m | 256 m | 8,192 m | 16,384 m |

Bricks contain 5×5×5 samples. Tiles are aligned to the world origin; distance is
XZ camera-to-nearest-tile distance. Exact band radii belong to the finer tier.
The contract retains the current live disc and detail levels, procedural
streaming without a fixed world edge, and qualification within 32 km of the
origin. Floating-origin qualification beyond that extent remains deferred.
Render visibility, simulation activation and storage residency remain distinct.

For anchors below the surface band, `SHIELD_WorldSystem::update_chunk_activation`
in `src/luminumbra_common/systems/SHIELD_WorldSystem.cpp` bounds the local
full-SDF neighbourhood at 128 m horizontally and 64 m vertically. Compare
`FullScan` in `test/common/ActivationResidencyIndex_test.cpp`. Distant cave
sightlines require separate Ladder evidence.

### Implementation map

DW01–DW09 identify engineering work packages. The last column names a focused
regression for each capability. The native checklist below gives the remaining
acceptance requirements for each package.

| Work package | Landed source | Regression evidence |
|---|---|---|
| **DW01 · Tier identity** | `BuildFarVolumeTile` in `src/luminumbra_common/world/FarVolumeTile.cpp` builds sparse bricks on the five tier grids. | `SharedWorldBordersAndIndependentColdRebuildsAcrossEveryTier` in `test/common/FarVolumeTile_test.cpp` and `test/fixtures/far_volume/foundation-reference.json`. |
| **DW02 · Vertical requests** | `CompilePristineFarVolumeSpan` in `src/luminumbra_common/world/FarVolumeWorld.cpp` compiles an explicit vertical span. | `ExplicitSpanPristineWrappersMatchDiscoveredCompilationAndPages` in `test/common/FarVolumeWorld_test.cpp`. |
| **DW03 · Meshing and bounds** | `MeshFarVolumeTile` in `src/luminumbra_common/world/FarVolumeMesher.cpp` and `AdaptFarVolumeRenderMesh` in `src/luminumbra_client/rendering/FarVolumeRenderMesh.cpp` produce volumetric geometry for rendering. | `AllFiveTiersMeshAnalyticWallsAndCeilingsAtNegativeOrigins` in `test/common/FarVolumeMesher_test.cpp`. |
| **DW04 · Scheduling and residency** | `FarVolumeBuildQueue::Pump` in `src/luminumbra_client/rendering/FarVolumeBuildQueue.cpp` and `FarVolumeResidency::AdvanceFrame` in `src/luminumbra_client/rendering/FarVolumeResidency.cpp` schedule bounded builds and uploads. | `BuildOrderIsDeterministicAndPreservesMembership` and `UploadOrderIsDeterministicAndPreservesDeferredReadyTile` in `test/rendering/FarVolumeResidency_test.cpp`. |
| **DW05 · Arrival and ownership** | `UploadFarVolume` in `src/luminumbra_client/rendering/FarVolumeUpload.cpp` handles empty tiles and combined terrain/water uploads. `FarVolumeResidency::CoarseMayYield` in `src/luminumbra_client/rendering/FarVolumeResidency.cpp` checks finer coverage. | `CurrentEmptyCoversWithoutGpuAndSpanGrowthMakesItIneligible` and `CombinedWetAllocationByteDebitAndWaterFailurePreserveOldPair` in `test/rendering/FarVolumeUpload_test.cpp`. |
| **DW06 · Edit baking** | `BakeFarEditedTiles` in `src/luminumbra_common/world/FarEditedBake.cpp` derives affected bricks across all tiers. `BakeFarEditedTilesFrozen` in `src/luminumbra_common/world/FarFrozenObservation.cpp` requires a durable input. | `ShuffledChangesAndSourceInventoryProduceIdenticalBytes` in `test/common/FarEditedBake_test.cpp` and `SessionRenderCannotReplaceDurableBakeEvenWithMatchingIdentity` in `test/common/FarFrozenObservation_test.cpp`. |
| **DW07 · Overlay storage** | `EncodeFarOverlay`, `ReadFarOverlay` and `WriteFarOverlay` in `src/luminumbra_common/world/FarAuthorityOverlay.cpp` handle overlay files. Air and solid tombstones distinguish overrides from absence. | `InterruptedWriteKeepsPreviousFile` in `test/common/FarAuthorityOverlay_test.cpp` and `AirAndSolidTombstonesAcrossAllFiveTiersOverrideOppositePristineSign` in `test/common/FarEditedBake_test.cpp`. |
| **DW08 · Rendering and coverage** | `FarWorldRenderer::Submit` in `src/luminumbra_client/rendering/FarWorldRenderer.cpp` submits draws. `wanted_tiles` and `validate_artifact` in `tools/gates/far_ladder_oracle.py` check independently expected coverage. | `test_wrong_mode_refusal_and_stale_binding_generation_or_camera` in `tools/gates/test_far_ladder_oracle.py`. |
| **DW09 · Residency and streaming budgets** | `evaluate` and `qualify_receipt` in `tools/perf/far_budget.py` check measurements and approved evidence against a pinned matrix. | `test_single_failed_cell_blocks_acceptance` and `test_placeholder_identities_are_blocked_and_never_ready` in `tools/perf/test_far_budget.py`. |

Sampling phase determines whether sub-spacing edits survive at a tier. See
`SamplingPhaseCanMissOrRetainSubSpacingFeatures` in `test/common/FarVolumeTile_test.cpp`.
Water geometry, outer fog and cascade exclusion have separate coverage in
`test/rendering/FarWorldWaterMesh_test.cpp` (`KnownDryCompletesEmptyAndWetCompletesPresentationMixed`),
`test/rendering/FarWorldFog_test.cpp` (`BothCapsFroxelModesAndAltitudeCannotWeakenOuterGuarantee`)
and `test/rendering/FarWorldShadow_test.cpp` (`UploadedLadderAllocationsNeverEnterProductionCascades`).

## Diagnostics-only binding

**Requested mode and effective mode can differ.** `data/common/systems.json`
requests Ladder by default. In `src/luminumbra_client/main_client.cpp`, `main`
installs the session host only with `--far-ladder-diagnostics` and
`render.far_world_ladder.enabled` both true. An explicit false requests Legacy.
Without immutable authority, `SelectFarWorld` in
`src/luminumbra_client/rendering/FarWorldRenderer.cpp` selects Legacy and
reports the refusal. See `test_default_path_has_no_session_authority_attachment`
in `test/rendering/test_upload_budget_wiring.py` and
`DefaultExplicitRefusedAndPreviewSelection` in `test/rendering/FarWorldRenderer_test.cpp`.

Legacy has a 3,000 m outer range (`kF2OuterRangeMeters` in
`src/luminumbra_client/rendering/FarLodSystem.h`). `FarWorldPlane` in
`src/luminumbra_client/rendering/FarWorldSelection.h` selects a 3,200 m
Legacy or 17,408 m Ladder plane. See `LegacyPlaneIsUnchanged` and
`PlaneEqualsOuterRadiusPlusMargin` in `test/common/FarHorizon_test.cpp`.

**Saved-world authority.** [#249](https://github.com/d-addison/luminumbra/issues/249)
recorded the original deferral of the committed-generation edited-SDF producer
and far-world consumer (FW S8). That issue is closed. The diagnostic path can
read a real saved world.

1. `WorldSaveService::AuthorityWindowReader::admit` and `read` in
   `src/luminumbra_common/persistence/WorldSaveService.cpp` bound committed
   reads. See `AuthorityWindowRefusesChangedCommitAndInvalidMemberGenerations`
   in `test/persistence/world_save_service_test.cpp`.
2. `GameSession::EnableFarWorldAuthorityProducer` and `PumpFarWorldAuthorityCapture`
   in `src/luminumbra_common/world/GameSession.cpp` drive capture.
   `FarWorldAuthorityProducer::pump_capture` and `copy_published` in
   `src/luminumbra_common/world/FarWorldAuthorityProducer.cpp` combine committed
   inputs with live and parked data. See `SourceChangeBetweenTileReadsRefusesAndKeepsTarget`
   in `test/common/FarWorldAuthorityProducer_test.cpp`.
3. `FarWorldSessionController::Attach` and `Pump` in
   `src/luminumbra_client/rendering/FarWorldSessionController.cpp` support
   effective Ladder. See `SavedBindingBecomesEffectiveLadder` in
   `test/rendering/FarWorldSessionController_test.cpp`.

**Remaining for v0.3.3.** Bind supported sessions without the diagnostic flag
(#131, #331, #392). Connect DW06 and DW07 to the host save and reload paths
(#132). `SaveWorldStateToImpl` fences source reads and invalidates the saved
source after commit. It does not publish all-tier overlays. Demonstrate edits
after eviction and reload, byte-preserving refusals, recovery and pristine
saves without overlays.

For calibration, record `far_world.diagnostics_binding` separately from the
requested/effective modes and submission refusals.
`validate_far_world_reporting` in `tools/perf/perf.py` rejects diagnostics
requests with no Ladder frames. See `test_requested_diagnostics_never_ladder_names_binding_refusal`
in `tools/perf/test_perf.py`. The `command` builder in `tools/perf/run_far_budget.py`
omits this opt-in. [#2225](https://github.com/d-addison/luminumbra/issues/2225)
tracks a declared calibration path and a separate production run. A diagnostic
attachment cannot qualify production binding.

## Outstanding creature implementation

**What exists.** `src/luminumbra_common/ai/CreaturePersistence.cpp` implements
`BuildCreatureSnapshot`, `SerializeCreatureSnapshot`, `LoadCreatureSnapshot`,
`ValidateCreatureSnapshot`, `ApplyCreatureSnapshot` and `CreatureRegionProjection`.
The codec covers persistent IDs, references, controller intent and coarse state.
See `EveryComponentAndEveryFieldRoundTripsBitExactly` and
`ForwardAndCyclicReferencesUseTwoPassRestore` in `test/persistence/creature_persistence_test.cpp`.
`CreatureTickAdmission::Capture` in `src/luminumbra_common/ai/CreatureTickAdmission.h`
records admission and elapsed ticks before movement. `CapturedOwnerSurvivesMovementAndHandleReuse`
in `test/ai/creature_secondary_region_gates_test.cpp` checks that boundary.

Stable IDs already drive some in-session behavior. See `RunMatingResolveOnTick`
in `src/luminumbra_common/ai/CreatureReproductionSystem.h` and
`SimultaneousBirthsAllocateSharedIdsInMotherOrder` in `test/ai/creature_identity_test.cpp`.

**Remaining work for v0.3.3.** [#137](https://github.com/d-addison/luminumbra/issues/137)
and [#251](https://github.com/d-addison/luminumbra/issues/251) track the distant
simulation work (DS S8).

- Connect the codec to `GameSession::SaveWorldStateToImpl` and
  `ReadPreparedWorldState` in `src/luminumbra_common/world/GameSession.cpp`.
  The session does not yet write or restore `creature-entities.json`. Preserve
  IDs and references, reconstruct controllers and include creature ownership
  in `RunRegionScheduler`. `ActiveRegionLedger::schedule` already protects
  populated and owned regions (`RetentionKeepsPinnedEditedPopulatedWaterAndOwnedRecords`
  in `test/common/ActiveRegionLedger_test.cpp`). A creature-only region must
  survive idle eviction and reload without duplication, then become eligible
  after the final owner leaves (#2223).
- Integrate strict distant policy and population, bounded coarse needs, ageing,
  reproduction and travel into `GameSession::TickSimulation`. The tier and
  transition fields of `CreatureCoarseComponent` in
  `src/luminumbra_common/components/CreatureComponents.h` describe state.
  Travel must wait at frozen borders and promotion and demotion must preserve
  identity deterministically.
- Complete the ecology hash and continuation oracle (#2224).
  `ComputeEcologySubHash` in `src/luminumbra_common/ai/EcologyHash.h` orders
  `ecology:v2` by runtime entity handle and projects selected fields. See
  `CompleteProjectionDetectsFieldsMissingFromLegacyEcologyHash` in
  `test/persistence/creature_persistence_test.cpp`. `Test-PopulatedWorldReplay`
  in `tools/gates/validate-engine-frontier.ps1` compares two 90-tick runs and
  checks roster changes. Still required are populated replay and a 30-minute
  headless comparison of uninterrupted and save/load runs with matching
  persistent IDs, references and hashes, recorded travel and promotion, and
  failing controls for missing transitions, empty rosters and altered state.

## Deferred native qualification

[v0.3.4 — Distant-world verification and hardening](https://github.com/d-addison/luminumbra/milestone/12)
requires one identified candidate. Keep the original denominators, budgets and
deadlines. Missing, stale, fallback and unevaluated cells cannot pass.

- **Horizon.** `Test-FarLodHorizon` in `tools/gates/validate-engine-frontier.ps1`
  first checks the selected renderer against the explicit packaged setting.
  With matching settings it invokes `farlod_horizon_smoke` without the
  diagnostic opt-in. For Ladder it requires a checked v2 artifact and session
  authority at every station. Legacy evidence cannot qualify.
  `tools/gates/test_far_ladder_oracle.py` covers this distinction in
  `test_default_renderer_requires_ladder_and_legacy_is_explicit`.
- **Continuation.** The [acceptance matrix](v0.3-acceptance.md) records partial
  coverage in `tools/ci/acceptance/rows/em.clock-ledger-pages.json`,
  `tools/ci/acceptance/rows/em.edits-far-authority.json` and
  `tools/ci/acceptance/rows/em.snapshot-commit.json`.
  Retain the 90-tick `Test-MovingResidency` smoke in the same frontier script.
  [#2228](https://github.com/d-addison/luminumbra/issues/2228) requires a 20 km
  route with eviction, re-entry, equal final authority hashes and an altered-state
  control. Also require N-save-load-K versus N+K with negative controls,
  replay and lockstep checkpoint equality, and feature-off compatibility.
- **Simulation budgets and diagnostics.** The 600-tick work limits for
  default, mountains and archipelago remain pinned in
  `tools/perf/baselines/sim-budgets.json`. See `load_budgets` in
  `tools/perf/check_sim_budgets.py` and
  `test_committed_baseline_is_complete_for_shipping_capture` in
  `tools/perf/test_sim_budget_gate.py`. `EvaluateSimBudget` in
  `src/luminumbra_common/simulation/SimBudgetProfile.cpp` distinguishes
  unevaluated observations from cap violations. See
  `MissingStageAndClassAreUnevaluatedWithoutViolation` in
  `test/common/SimBudgetProfile_test.cpp`. Measured limits and region panel
  qualification remain open (#129, #140) in
  `tools/ci/acceptance/rows/contract.region-diagnostics.json`.
- **Combined verdict.** `aggregate` in `tools/perf/run_qualification.py` sets
  `expanded_qualified` to false even when the render floor passes.
  `_check_budget` in `tools/ci/check_v03_receipt.py` checks the historical
  v0.3.2 receipt against a separate approval and revision. Preserve that reader
  and its `test_missing_budget_evidence_cannot_pass` regression in
  `tools/ci/test_check_v03_receipt.py`. [#2229](https://github.com/d-addison/luminumbra/issues/2229)
  needs a combined verdict for matching Ladder, render, approved far-budget
  and production simulation-budget evidence.

### Native checklist by work package

These are acceptance requirements. The implementation map names the tests
available today.

| Package | Required executable and native acceptance |
|---|---|
| DW01 | `FarVolumeTile` fixtures independently enumerate all five dimensions, positive/negative tile origins, exact band boundaries, shared borders, deterministic cold rebuilds and valid empty volumes. Retain the five existing `FarTierTable` cases; do not use the producer's wanted set as the oracle. |
| DW02 | Generate deep interiors below the initial span and tall requests above it; verify bounded extension and deterministic revisits. Compare V1/V2 density to the live router. Record V3–V5 aliasing/cost for both cave variants and the reviewed choice. Native stations cover long interiors, distant mouths beyond the noise-cave cutoff, arches and overhangs. |
| DW03 | All-tier mesher cases cover wall/ceiling winding, analytic crossings, water, negative coordinates and bit-identical shared borders. Frustum tests include deep cave geometry and construction above pristine maxima. Rebuild independently with different work completion orders. |
| DW04 | Wanted-set tests independently calculate every tier at each station and along a 20 km drift within the qualified extent. Delay, reorder and invalidate jobs during movement/world swaps; verify stale results cannot replace current authority. Record per-tier requested/building/ready/empty/failed states. |
| DW05 | Delay finer builds and uploads, evict under pressure, and exercise valid empty parents/children. Inspect synchronized color/depth/coverage for uninterrupted coarse fallback, actual live ownership and one-brick overlaps on ground, walls, ceilings and water. Repeat at all tier radii and the live edge. |
| DW06 | Use independent sampled expectations across edit sizes and phases, including region/tile edges, removals/fills and construction above pristine maxima. Save, evict, reload and view without a live authoritative chunk. The edited-world traversal includes edit, successful snapshot commit and all-tier bake within its measured window. |
| DW07 | Distinguish absent override from homogeneous air/solid, preserve disk bytes on refusal, and verify no far files for an unedited world. Interrupt every publication rename and the bake. Retry must converge byte-identically, retain the prior complete generation, and reconstruct stale/missing overlays from durable chunks. |
| DW08 | Run `farlod_horizon_smoke` with the v2 oracle on default, mountains, archipelago and cave-dense fixtures. At every station, complete independently expected per-tier coverage must settle within 90 s with below-horizon sky ≤2%, no tier seam band and no outer edge. Include valid empty tiles, cave openings, altitude fog and the 250 m cascade/V1 overlap. |
| DW09 | Six fixed views and surface-flight, cave-walk and edited-world traversals for each profile/display, with cold-cache identity and streaming transients retained. Publish measured budget proposals before enforcing caps; then rerun and prove eviction protects the horizon. Record raw frame samples and actual source/tool/asset/GPU identities. |

These packets support the original R04/R05 transition, R18 horizon, D20 mixed-LOD
and G06 cave campaign groups. Each still requires its own composed result and
visual approval; technical pass counts do not approve a scenario.

### Performance and evidence boundary

[#2227](https://github.com/d-addison/luminumbra/issues/2227) tracks the remaining
workload and fixture gaps. The [v3 benchmark](render-benchmark.md) and two
matrices serve different purposes.

- **36 rendering cells.** `tools/perf/qualification/matrix.json` crosses six
  fixed views and three traversals with both profiles and displays. Ground,
  high altitude and cave air need native pose confirmation. Forest, shoreline
  and mountain vista lack recorded poses. Surface flight has a pinned script.
  Cave walk and the edited-world tour lack canonical scripts and digests.
  See `run_cell` and `aggregate` in `tools/perf/run_qualification.py` and
  `test_unconfirmed_authored_poses_are_reported_without_launch` in
  `tools/perf/test_run_qualification.py`.
- **32 far-budget cells.** `cells` and `dependencies` in `tools/perf/far_budget.py`
  use `tools/perf/qualification/far-budgets.json` for settled and traversal
  workloads across default, mountains, cave-dense and edited worlds, both
  profiles and both displays. The mountains and cave-dense content identities
  are placeholders. The edited world lacks evidence of a committed edit and
  all-tier bake. `test_committed_dependencies_are_pinned_or_explicitly_incomplete`
  in `tools/perf/test_far_budget.py` checks the distinction. Measure and review
  limits, enforce them and requalify with the approved configuration.

| Profile | Scale | Required floor, both output sizes | Reported target |
|---|---:|---|---|
| Quality | 1.0 | p99 ≤16.67 ms | p50 against 8.33 ms |
| Performance | 0.67 | p99 ≤16.67 ms | p50 and p99 against 8.33 ms |

Qualify 3840×1600 and 3440×1440 on the recorded primary GPU after rechecking the
machine. Fixed views retain 400 warmup/240 measured frames; traversals retain
the accepted 60-second scripted workloads. Keep raw samples, p50/p95/p99/max/MAD,
CPU/present/whole-frame GPU metrics and unavailable timers. Undeclared overrides,
incomplete timers, mismatched workload/adapter identity or failure to settle
invalidate a capture. Report the 0.6 ms foliage draw target separately.

## Ground-object notification persistence

See `GroundObjectStore::serialize` and `parse` in
`src/luminumbra_common/world/GroundObjectStore.cpp`, `GameSession::CaptureGroundNotifications`
in `src/luminumbra_common/world/GameSession.cpp`, and `save_ground_objects` and
`load_ground_objects` in `src/luminumbra_common/persistence/WorldSaveService.cpp`.
`NotificationsRoundTripWithoutChangingLegacyBytesOrHash` in
`test/common/GroundObjectStore_test.cpp` and `EmptyGroundMetadataSavePreservesNotifications`
in `test/common/GameSessionHeadlessWorld_test.cpp` exercise the compatibility rules.

The `luminumbra.ground_objects.v1` JSON envelope has an `objects` array and an
optional `notifications` object. Notifications contain `next_sequence` (the
unsigned event sequence cursor) and `events`, ordered by strictly increasing
sequence. Each event contains integer `tick`, signed 32-bit `lane`, unsigned
`sequence` below the cursor, and string `topic` and `payload`; supported topics
are `ground.spawned` and `ground.despawned`. Field order is canonical as listed,
with `schema`, `objects`, then `notifications` at the root and one trailing newline.
The exhausted cursor `UINT64_MAX` remains saveable and loadable; the last event
sequence is `UINT64_MAX - 1`.
The whole file remains limited to 4 MiB, with nesting admitted by the shared
64-container JSON depth limit before parsing. Missing notifications restore an
empty queue and zero cursor, preserving older files. Empty delivery state keeps
the existing object-file bytes; empty objects with delivery state retain the file.

Metadata reconciliation outside a save transaction persists queued ground notifications and
their sequence cursor even when no ground objects remain, while a store with no objects or
notification state still creates no ground-object file.

A missing ground-object file has two valid snapshot representations. A file
that has never been written is omitted from the index; protecting it during an
empty save does not add a member. Removing a previously indexed file retains
an explicit absent member with zero byte count and fingerprint, preserving its
member generation on repeated empty saves. Both forms load as empty objects
and delivery state, and both refuse an unexpected file. Notification-only
files remain present even when the object array is empty. These distinctions
preserve the existing fixtures and hashes for worlds without ground objects.

Saving never delivers simulation notifications. Reload restores ground events
with their original due ticks, lanes, sequences and payloads, so consumers run at
the usual end-of-tick delivery point and completed work feeds the following
schedule. Other publishers' pending events are cleared on load. A faulted save
omits notification state without invoking consumers, allowing recovery even
with future events whose delivery ticks cannot be reached. Flag-off saves do
not write this state.

## Historical correctness evidence

The [September 8 terrain guard comparison](terrain-coverage-diagnostics.md)
retains its original `773f60d4b877` source, forward-depth images, diagnostic means
and zero approvals. It provides no five-tier or current-source performance
qualification.

The September 13 source audit was pinned to
`32f4e69977793267ef03ccbb9b73f50ebf17dc61`, including the prefab prerequisite
through `7b7510d157af`. References to the audited source in this historical
subsection mean that revision, not the final release candidate.

The September 13 native correctness attempt used recovered source
`7244cf2a46bff63229890cc1eb743b4c64cd83b2`: 24 of 25 selected terrain cases
passed; `FarLodWorker.CameraRegionOuterMeshRetainsCavityAndEditedSurface` failed,
and the later 23 foliage cases were not run. The original XML SHA-256 is
`e684b67ceb721d8788a439ced77488bba621dd1e7ee20522b8340c8664dead86`;
raw receipts are retained outside Git. That fixture's thin roof had no solid
sample at F1's 4 m spacing. The corrected fixture at the audited source verifies
both retained air and roof samples before the unchanged mesh assertions and
passes on Linux. Preservation of unsampled thin roofs is not established.

Five additional software-rendered foliage correctness cases pass at the audited
source. Those results and the earlier native attempt do not qualify the new
source on native hardware, the five-tier runtime, the world performance matrix,
or any visual approval.

## Historical ground-object verification receipts

The following reports retain their original build environments, test counts,
limitations and follow-ups. References to “this clone” and “now” describe
each investigation at the time it ran.

### Ground object authority and admission

Pending ground spawn/despawn notifications and their sequence cursor now join the
authoritative hash through the same capture used by saves and the heavy comparison
oracle. Empty notification state contributes no bytes, preserving existing empty
and disabled-world hash projections. Canonical delivery records retain their saved
sequence order and all event fields.

Spawn admission budgets queued notification bytes and the candidate's event within
the existing 4 MiB file cap. Loading applies the same combined growth budget before
replacing either output, and the save writer refuses the same over-budget state
before publishing. The envelope reserves maximum cursor width; object
reservations continue to cover settling, ageing and replacement by a despawn event.
Event byte accounting follows delivery, interrupted delivery, restore and clear.
Unknown-region work submitted by callbacks follows the scheduler's rejection path;
valid completed work still publishes at the boundary.

Regression coverage includes all notification fields, cursor-only state, canonical
ordering and save/load; byte and spawn-count admission boundaries; callback input
rejection and continued ticks; and comparison-oracle and event-byte accounting.
Clang 18 syntax checks pass for the changed translation units, and GCC builds the
standalone store/oracle suites and event-bus gate at two jobs. The 34 store/oracle
tests and the event-bus gate pass. The clone has no configured CMake build or built
engine libraries, so the headless session regressions, save-writer regression and
pinned engine hash tests remain unexecuted here. Fixture files and their pinned values are unchanged.

### Ground objects, water debts and regional energy integration

The ledger retains persistent ids, completed consumer work, sparse water debts and
energy ages together. Its optional version-2 TLVs encode in ascending order:
allocator 1, frozen projection 2, energy ages 4, water debts 5 and completed work 6.
The fixed record layout and original file cap are unchanged. Every admission path
counts all retained extensions before mutation, preserving boolean refusals for
energy/water setters and exceptions for allocator/completed-work capacity failures.
Idle retention protects both debt and completed-work owners; resume acknowledgement
and legacy frozen-projection validation remain intact. Empty ground registers add
no digest or persistence bytes.

Both CMake lists retain the independently added GroundObjectStore and WaterShare
sources/tests; neither side removes a listed file. The ledger tests retain both
sets of cases. The water malformed-envelope test now uses type 7 for its unknown
type refusal because type 6 carries completed work. Combined coverage checks all
five TLVs, descending water/completed types and atomic refusals when their combined
extensions exceed the original file cap.

Verification in this clone:

- No conflict markers under `src` or `test`; `git diff --check` passes.
- `clang-format-18` applied to the resolved C++ files; its dry-run check passes for
  all 11 C++ files changed by the merge.
- `clang++-18 -fsyntax-only` passes for 27 translation units covering direct header
  consumers and affected callers, including ActiveRegionLedger and its tests,
  GameSession, WorldSaveService, SHIELD_WorldSystem, EnergyFieldState, GroundObjectStore,
  WaterShare, ScalarFieldDiffusion, persistence tests and headless-session tests.
  Flags come from the existing compilation database with the available dependency
  include paths and source-root definition supplied for extra test consumers.
- Standalone builds at `-j2` pass 72 ledger, 6 water-share, 24 ground-store and
  59 energy/diffusion tests (161 total), using the production ledger, clock,
  persistence checksum, event bus and field implementations.
- Independently compiled devel and resolved ledgers produce identical encoded
  bytes, canonical bytes and schedule digests across 16 scenarios of 40 ticks,
  with/without energy ages and water debts, plus empty, anchor, eviction and
  restored-clock cases: 288,216 compared bytes match exactly.

There is no configured CMake build in this clone. Full engine-linked focused tests,
runtime headless/save integration and pinned engine hash tests remain unverified.
The standalone ledger executable omits only
`AllocatorOnlyLedgerIsSavedAndReloads`, which needs engine persistence linkage;
the repository test remains present and passes syntax checking.

### Save comparison and admission boundaries

The disabled ground-spawn save comparison now masks only the numeric
`creationTime` value in `world_info.json`. Session creation uses wall time without
a clock injection seam. All other metadata bytes, including formatting, and all
other files retain exact byte comparisons. The helper has one save-tree caller;
the other metadata comparisons preserve or reload an existing world's creation
time and remain strict. A regression uses different creation seconds while also
checking that changes to another field or formatting remain visible.

New ledger records now share the existing envelope budget with the allocator,
frozen projection, energy ages, water debts and completed work. Spawn admission
checks the proposed region after allocation and counts a refusal without adding
an object, region or event. The shared activation check also covers edits, pins
and scheduler visits; visits retain their capacity rejection accounting. Tests
exercise one below, at and one above the admissible record count, retained
extensions, writes to existing records and continued saveability.

The event bus now throws before publishing at an exhausted sequence cursor.
Ground spawns reject that cursor before allocating an id; despawn publication
uses the existing simulation fault latch. Loading still accepts the terminal
cursor and can save it again. Tests cover loaded `UINT64_MAX` and
`UINT64_MAX - 1`, the final publishable event, repeated refusal, pending byte
accounting, draining, save/reload and despawn faults. The sibling counter sweep
found the persistent allocator already stops at its limit, and restored ledger
and world-clock ticks remain bounded below their tick limit.

Verification in this clone:

- Eleven translation units pass `clang++-18 -fsyntax-only`, including the changed
  sources/tests and persistence, terrain-system and scripting callers.
- GCC standalone builds at `-j2` pass 73 ledger tests, 25 ground-store tests, the
  extracted metadata-masking regression and the event-bus gate. The standalone
  ledger target omits only `AllocatorOnlyLedgerIsSavedAndReloads`, which requires
  engine persistence linkage; the repository test is retained and syntax checked.
- Temporary builds with the record-budget guard or sequence guard removed fail
  the corresponding new regressions. The event-bus gate also fails without its
  sequence guard.
- Clang-tidy passes the cognitive-complexity check at 250 for all seven changed
  C++ translation units. Formatting and `git diff --check` pass.

There is no configured CMake build in this clone, only a compilation database.
The complete engine-linked headless/save tests, including the new integration
cases and original flaky test, and pinned engine hash tests remain unexecuted.
Acceptance contract documents and fixture bytes are unchanged.

### Ground settling uses procedural height only

Ground settling is a function of the persisted object state, the due tick and the
seed-derived procedural heightfield. Both spawn-time and due-tick settling use
`SHIELD_WorldSystem::GetTerrainHeightAt`; neither path reads chunks, parked data,
the durable inventory or files. The world-system terrain preparation and probe
APIs have been removed. Resident and reloaded terrain can contain different
columns, and full SDF and coarse heightmap chunks can represent different surfaces;
none of those representations chooses a ground object's permanent height.

The existing finite position and horizontal/vertical bounds still apply. A finite,
in-range procedural surface at or below the requested position settles the object
in millimetres. A surface above it leaves the object unsettled. Due-region heights
remain keyed by object id; the store still settles first, ages next and despawns
last in ascending id order.

Terrain-edit-aware settling is a documented limitation: terrain edits, caves and
structures do not affect settling. An object can therefore settle somewhere that
differs from the visible or edited surface. Supporting those surfaces requires a
separate deterministic simulation terrain contract.

Headless regressions cover:

- A persisted unsettled object outside the boot area has pristine resident terrain
  in the original session and no resident, parked or durable column after reopening.
  Five identical pinned-region ticks compare exact serialized ground stores, world
  hashes, schedules and notifications. A second object despawns on its first tick
  with the settled height in its notification. Subsequent spawns and final saved
  ground-file bytes also match.
- Fractional positions settle to the same procedural height with an absent column,
  full generated SDF, a coarse heightmap, an edited column and a nearby edit.
  Restored unsettled objects settle to that height on their next due tick.
- Spawn publication uses the procedural height; quantization, position refusal and
  generated cave/structure independence remain covered. An unavailable committed
  terrain loader receives zero calls during spawn and due-tick settling.

Tests solely for missing-band probing, batch probing and committed terrain
acquisition were removed with those APIs. The completed-work, despawn/reopen,
consumer-fault and storm-epoch regressions remain.

The sibling sweep found these residency-dependent water paths, left unchanged:
`SHIELD_WorldSystem::update` passes its streaming map to `WaterSystem::update`.
Initialization, simulation-window selection, neighbor/seam exchange and source
injection use that map. `WaterSystem::get_water_level_at`, `get_water_flow_at`,
`apply_displacement` and `EditTerrainBed` use the active map; terrain edits delegate
water-bed coupling to the last of these. `MigrateWaterSimResolution` also operates
on streamed chunks. Parked or durable-only water can be absent from these decisions
and needs separate simulation-activation qualification. `IsUnderwater`,
`live_water_surface_at` and water debug queries also inspect live residency; their
current callers are presentation or diagnostics.

Regional scheduling/digests and enabled chunk hashing use combined live, parked
and durable membership. Water authority synchronization checks live and parked
changes. Terrain editing and synchronous surface preparation restore expected
saved authority before mutation. Procedural height/density and plant-environment
sampling do not consult streaming residency. No sibling behavior was changed.

Verification: `clang++-18 -fsyntax-only` passes for GameSession, SHIELD_WorldSystem,
the headless tests, WorldSaveService and LuaState. The three changed C++ translation
units pass clang-tidy's cognitive-complexity check at 250. Changed-line formatting
and `git diff --check` pass. A fresh standalone GCC build at `-j2` passes all 25
GroundObjectStore tests and the event-order gate.

This clone has a compilation database but no configured CMake engine build. The
external build referenced by that database has no engine libraries. No engine-linked
target was built or run: the updated/new headless settling, reload, edited/coarse
terrain and zero-read cases, retained headless regressions and pinned engine hash
tests remain runtime-unverified. Acceptance contract documents and fixture files
are unchanged.

### Ground object retention and subscriptions during delivery

Ground spawns now activate and wake their region without setting the persistent
`edited` flag. Object state already lives in the ground store, whose ownership
probe retains the region while objects remain. After despawn, the existing
tick-based idle eviction can reclaim the record when no other owner or retention
condition applies. Terrain edits and existing saved edit flags keep their meaning;
there is no migration or change to either save format. Admission still uses
`can_activate`, the shared ledger file budget and the ground store's byte reserve.
Procedural-height settling is unchanged.

The deque handler comment now states its element-reference guarantee explicitly.
The old delivery loop included subscribers appended during the current event.
Delivery now captures each event's subscriber count and retains that cutoff across
an interruption, so a subscription made by a handler starts with the next event.
Tick, lane, sequence and subscription order remain deterministic. The cutoff is
transient delivery progress; saved notification bytes are unchanged.

Regressions cover 1,052,672 distinct ground regions in batches of 4,096, admission
beyond the ledger's total record cap, empty-record reclamation, retention of a
live object's region, activation wake-up, preserved terrain edits and file-budget
refusal. The event-bus gate subscribes during delivery and checks later events,
handler order, future ticks and interrupted delivery.

Verification:

- Seven changed C++ translation units pass `clang++-18 -fsyntax-only` and the
  clang-tidy cognitive-complexity check at 250. Changed-line formatting and
  `git diff --check` pass.
- Fresh standalone GCC builds at `-j2` pass 26 ground-store tests, 77 ledger tests
  and the event-bus gate. Restoring the sticky ground edit mark in a temporary
  build fails the churn regression on the first batch's empty-record check.
- The event-bus gate passes AddressSanitizer and UndefinedBehaviorSanitizer with
  leak detection disabled. LeakSanitizer cannot run under this sandbox's ptrace
  environment, so leak detection remains unverified.

The headless session regression is syntax checked only. Engine-linked tests are
not runnable in this sandbox, including `AllocatorOnlyLedgerIsSavedAndReloads`,
which is omitted only from the temporary standalone ledger build. Engine-linked
save/load, headless settling and pinned hash tests remain runtime-unverified.
Acceptance contract documents and fixture files are unchanged. The description's
claims of resident edited-terrain probes at spawn and activation still need to be
replaced with procedural-height-only settling and its terrain-edit limitation.

### Ground delivery retries, coordinate limits and empty-store work

Interrupted event delivery retains the remaining original batch at the front of
the queue. Retry finishes that batch, including the interrupted event's remaining
subscribers, before collecting callback publications into the next sorted batch.
Each event retains its subscriber-count cutoff across retries. Pending event bytes,
canonical notification encoding and the exhausted-sequence fault policy are unchanged.

Ground height lookup checks coordinate bounds in integer millimetres before any
float conversion. The vertical comparison uses double-precision millimetres, so
the accepted `y_mm = 1048575999` remains eligible to settle. Horizontal sampler
coordinates clamp to the exact interior floats `-16777215` and `16777215` metres
when conversion rounds an accepted integer onto the excluded boundary. Persisted
horizontal coordinates are unchanged. Settling still uses procedural height at
spawn and on due ticks, independently of residency; terrain edits are not sampled.

An empty ground store returns before inspecting the due schedule or allocating
advancement containers. A diagnostic counter records only nonempty advancement
passes and contributes no save or hash bytes. For nonempty stores, only owned due
regions enter an ordered map, preserving region-key despawn/publication order
without copying, sorting or deduplicating the full schedule. Due keys are unique:
the ledger constructs one row per unique record-map key and emits at most one due
entry per row. All heights are collected before object mutation or notification
publication. Ground activation continues to use `activate_owned`; region release,
admission limits and file formats are unchanged.

Three regressions were added: the event-bus gate compares uninterrupted delivery,
a throwing callback and predicate cancellation when the callback publishes a
lower-lane same-tick event and adds a subscriber; a headless case covers the last
accepted vertical millimetre at ordinary coordinates and all four horizontal
corners, at spawn and after loading unsettled objects; another headless case checks
zero advancement passes before spawn and after despawn despite nonempty due lists.

Verification:

- Five changed C++ translation units pass `clang++-18 -fsyntax-only` and clang-tidy's
  cognitive-complexity check at 250. Changed-line `clang-format-18` and
  `git diff --check` pass.
- Fresh standalone GCC builds at `-j2` pass all 26 ground-store tests, 77 ledger
  tests and the event-bus gate. The new event regression fails against the original
  delivery implementation.
- The event-bus gate passes combined AddressSanitizer and UndefinedBehaviorSanitizer
  with leak detection disabled. A supplemental executable using the actual settling
  helper bodies and a bounded sampler stub passes nine coordinate combinations,
  precise vertical comparison and integer-bound rejection checks.

The two new headless cases are syntax checked only. This clone has no configured
engine build, and the external build supplying dependency headers has no engine
libraries. Engine-linked settling, save/load, empty-store advancement and pinned
hash regressions remain runtime-unverified, as do native cross-platform execution
and leak detection. The standalone ledger build continues to omit only the
engine-linked `AllocatorOnlyLedgerIsSavedAndReloads` case. Acceptance contract
documents and fixture files are unchanged. The PR description still needs to
replace resident edited-terrain settling claims with procedural-height-only
settling and its terrain-edit limitation; its validation text should retain the
engine-linked and native qualification limits above.
