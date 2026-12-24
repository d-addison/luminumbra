# Body controller A coding batches {#body-a-batches}

**Dispatch three agents first.** Give each one the brief and rows under its own
[contracts heading](@ref body-a-contracts). The [issue waves](@ref body-plan-use) and
[Astra design](@ref body-core) govern scope. This is a handoff on `origin/devel`
at `693f7e611f`, with **no implementation or revision change**. Entry E means
v0.3.3 shipped **and** owner approval of the design. `VERSION` still says
`0.3.3-dev` here. Briefs are ready for assignment at E. No fixture authorizes
a live switch.

The tracker groups the 23 A items into **eight** issues (`docs/roadmap-generated.md`).
Use **Part of** on every intermediate task. Use **Fixes** only on the final
landing for that lane after all its siblings are green, including parallel
siblings listed below. If those land in reverse order, move the closing keyword
to the actual last PR. A8.3 also supplies #114 slope evidence for review.
Issues #2392–#2398 are B1–B7. Defer durable physical creatures, tier transfer, arbitrary
possession, mounts, submerged travel, flight and powered recovery to B.

## Dispatch and landing order {#body-a-dispatch}

**23 batches, 60 tasks, 27 PRs.** One batch per coder. Each link opens
the brief and exact write set. File counts are per PR in stack order.
Use the [task key](@ref body-a-task-key) for build and revision flags and
[manifest ownership](@ref body-a-wave-ownership) when merging siblings.

| Batch | Tasks | Files and focus | Wave | PRs |
| --- | --- | --- | --- | --- |
| [A1.1](@ref body-a-11) | A1.1a–c | 13 · state and intent ledger | 1 | 1 |
| [A2.1](@ref body-a-21) | A2.1a–c | 11 · semantic rig and geometry | 1 | 1 |
| [A3.1](@ref body-a-31) | A3.1a–c | 9 · preparation, geometry and fields | 1 | 1 |
| [A1.2](@ref body-a-12) | A1.2a–c | 18 · profiles and trusted modules | 2 | 1 |
| [A2.2](@ref body-a-22) | A2.2a–b | 10 · layers and constraints | 2 | 1 |
| [A2.3](@ref body-a-23) | A2.3a–b | 14 · root motion and palettes | 2 | 1 |
| [A3.2](@ref body-a-32) | A3.2a–b | 9 · deterministic movement | 2 | 1 |
| [A4.1](@ref body-a-41) | A4.1a–b | 14 · input parity | 2 | 1 |
| [A3.3](@ref body-a-33) | A3.3a–b | 14 · isolated session | 3 | 1 |
| [A7.1](@ref body-a-71) | A7.1a–c | 14 · body wire protocol | 3 | 1 |
| [A4.2](@ref body-a-42) | A4.2a–c | 19 · feel, stance and camera | 4 | 1 |
| [A4.3](@ref body-a-43) | A4.3a–b | 13 · biped decision source | 4 | 1 |
| [A7.2](@ref body-a-72) | A7.2a–b | 13 · predict, restore and interpolate | 4 | 1 |
| [A5.1](@ref body-a-51) | A5.1a–b | 9 · traversal | 5 | 1 |
| [A5.2](@ref body-a-52) | A5.2a–b | 12 · ground, shore and recovery | 5 | 1 |
| [A6.1](@ref body-a-61) | A6.1a–b | 10 · held bodies and custody | 5 | 1 |
| [A7.3](@ref body-a-73) | A7.3a–c | 18 · consumed ticks and replay | 5 | 1 |
| [A6.2](@ref body-a-62) | A6.2a–b | 12 · aim and policy | 6 | 1 |
| [A6.3](@ref body-a-63) | A6.3a–c | 14 · melee and game reactions | 6 | 1 |
| [A7.4](@ref body-a-74) | A7.4a–b | 13 · effective values and trace player | 6 | 1 |
| [A8.1](@ref body-a-81) | A8.1a–c | 18 · ordinary spawn and exact continuation | 7 | 1 |
| [A8.2](@ref body-a-82) | A8.2a–e | 12 / 11 / 12 / 13 / 17 · replace the controller on every host | 8 | 5 |
| [A8.3](@ref body-a-83) | A8.3a–d | 20 · biped exit evidence | 9 | 1 |

### Reading a task and shipping it {#body-a-task-key}

Each row is a task. The brief above it is pasteable. `After` lists task IDs
(short suffixes such as `a` mean the same batch), cumulative through E. Waves
give earliest starts. Same-wave siblings need no peer checkout. No open branch
is a hard prerequisite on this base. Recheck [overlaps](@ref body-a-overlap)
before landing. Overlap is a merge order concern unless a task actually consumes
another branch's API.

* Paths follow the [source map](@ref body-engine-evidence). `common/`, `client/`
  and `server/` are `src/luminumbra_common/`, `src/luminumbra_client/` and
  `src/luminumbra_server/`. **`b/` is the new `src/luminumbra_common/body/`**.
  `+` creates, `-` removes, plain paths change. `.{h,cpp}` means both files.
  Other files named in prose are read dependencies. S is a narrow adapter or
  check, M a component, L a solver, codec or host integration.
* **Build** expands the write set. C = `common/sources.cmake` (`COMMON_ENGINE_SOURCES`, `COMMON_GAME_SOURCES`),
  L = `client/sources.cmake` (`CLIENT_INTERNAL_SOURCES` or `CLIENT_QA_SOURCES`),
  T = `test/CMakeLists.txt`, U = `tools/CMakeLists.txt`, K = `tools/sdk/CMakeLists.txt`.
  A dash means no CMake edit. Add each new translation unit in that task.
  Default T to `common_tests` for common, net, physics and simulation,
  `world_open_refusal_test` when driving `ServerWorldRunner` or replay modes,
  `asset_processor_round_trip_test` for importer code and `input_capture_one_shot_test`
  for client-linked cases. Use existing discovery, unique names and smaller shards.
  **Every CMake PR** also owns one ship-time strict-ratchet review, e.g.
  `tools/ci/strict_ratchet_deferrals/body-a1-1.json` (lowercase, use hyphens
  for dots and append the stack number). Refresh against the final selection,
  record real reviewed units and justification, never grow the diagnostic baseline.
* **Revision** applies to every row. **0** changes neither save nor rules.
  **I** implements isolated future authority, no live save/rules bump.
  **F** versions new companions, profiles, API or traces only. **W** versions
  body wire only. **R** versions replay/boot only. **S** versions the controller
  save codec offline. **A** activates staged formats and bumps live authority.
  See [revision decisions](@ref body-a-revisions). Keep I/F/W/R/S behind explicit
  fixtures or unselected adapters until A. A change to live membership or
  simulation at any earlier landing would require its own scoped bump there.
* **Risk** keys name the other owners in the [overlap table](@ref body-a-overlap).
  Every nonempty Build also inherits Build risk. A dash means no further known
  overlap. File counts include manifests and one deferral per CMake PR.
* **Detector** is `suite.case` (or the named Python method). Run the left side
  of each arrow first on the old seam. For absent facilities, build the detector
  against an explicitly broken fixture. Record the **specific** failing field,
  retain that mutation as a negative assertion and rerun the identical test
  against the right side. Compile failures, changed goldens, skipped prerequisites
  and zero samples prove nothing. Preserve earlier coverage. Pin seed, build,
  profile, rig, geometry and command digests. Compare two independent runs,
  permute storage/job order and log first tick, owner, field and event divergence.
  Apply the [work limits](@ref body-counts) at admission and execution, including
  attempted, accepted, rejected and peak counts. Match the [four proofs](@ref body-proofs).
* Use the host build-slot wrapper for every build, CTest and binary run,
  e.g. `cmake --build build/clang --target common_tests --parallel 2` then
  `ctest --test-dir build/clang -R BodyCollisionAdmission --no-tests=error --output-on-failure`.
  Reduce parallelism on OOM. Never increase a timeout. Run
  `python3 -B tools/ci/strict_ratchet.py --tu FILE` for touched units,
  `git diff -U0 --no-color HEAD | clang-format-diff-18 -p1 -style=file -i`
  before commit and `python3 -B tools/ci/validate_public_tree.py --root .`.
  No interactive client launch. Native correctness and visual evidence uses
  the separate QA host with `--hidden-window --no-audio` on the native lane.
  Timing, profiling and comparative A/B evidence belong to v0.8.0.

## First wave · contracts {#body-a-contracts}

The three contracts build independently. Use the following proposed names in
`luminumbra::body`. A1 owns typed actor identity and bytes. A2 exports semantic
role IDs and local geometry. A3 exports geometry IDs and prepared samples.
Use explicit adapters at A1.2/A3.2 for joining the three. A2 and A3 need no
unmerged A1 header. Use [Q1–Q3](@ref body-a-rulings) as **fixture** decisions
pending review. Preserve engine/game direction in `tools/ci/test_engine_game_boundary.py`.
Keep client includes out of common tests and gameplay headers out of neutral body code.

### A1.1 · state and intent ledger {#body-a-11}

**Opus brief.** Build a pure 30 Hz one-step host, a bounded intent ledger and
a canonical codec in common. Exercise real legacy frames through a client-only
comparison fixture. Return byte vectors, receipt history and repeat hashes
for zero through four ticks, refusal and retry. Leave live polling and movement
alone. Run `BodyIntentLedger` in `common_tests` and `gamepad_player_controller_test`.

| Task and issue | After | Write set | Build | Revision | Risk | Detector, red → green |
| --- | --- | --- | --- | --- | --- | --- |
| **A1.1a** State and command bytes · M · Part of #2384 | E | `+b/BodyState.h` `+b/BodyIntent.h` `+b/BodyCodec.{h,cpp}` `+test/common/BodyIntentLedger_test.cpp` | C T | I | — | `BodyIntentLedger.CanonicalBytes` aliases avatar 0 with creature 0, admits an out-of-range axis, 257-byte command, oversized slice or trailing byte → fixed independent little-endian vectors round-trip, generations differ and every refusal preserves destination bytes. |
| **A1.1b** Seal and resolve · L · Part of #2384 | a | `+b/IntentLedger.{h,cpp}` `+test/support/BodyStepHost.h` `test/common/BodyIntentLedger_test.cpp` | C | I | — | `BodyIntentLedger.SealRetryAndReceipts` collapse a down/up, evict edge 16, expire before checking legality or advance on refusal → single-step reference matches every split, gap, reorder and duplicate, with one terminal result per unique edge including overflow. |
| **A1.1c** Legacy characterization · S · Part of #2384 | b | `+test/client/LegacyBodyFrame.h` `test/client/gamepad_player_controller_test.cpp` | — | 0 | Input | `BodyIntentLedger.LegacyProjection` turn half stick into full pace or invent missing look/mode → compare supported fields at equal boundaries, reject incomplete authoritative imports, preserve diagnostic playback. |

**Implementation and handoff**

1. Define `BodyKey` (kind, u64 ID, u32 generation), `BodyIntentV1`,
   `BodyEdge`, `EdgeReceipt` and `BodyState`. Address by session/control
   epochs, key, intended 1-based tick and command sequence. Follow the
   [field order and arithmetic](@ref body-core). Include all six signed
   axes, pace, effort, accumulated yaw/pitch, holds and ordered, addressed
   edges. Pin tag values, widths, legal payload combinations and negative
   vectors in the test. Reject invalid lengths before allocation. State stores
   signed mm and mm/s, angular units, integration residuals, support/local frame,
   posture, gait, resources, epochs, action/queue and bounded versioned module
   slices for later owners. Expose checked `EncodeIntent` / `DecodeIntent`
   and `EncodeState` / `DecodeState`. Round-trip the full 4 KiB limit and
   reject one over. Keep device IDs, presentation and runtime handles out.
2. Implement `Capture`, `Seal`, `Resolve` and `Commit` with an immutable
   sealed command and separate next-poll accumulator. `common/core/SimulationClock.h`
   already supplies `advance`, `tick_count`, `fixed_dt` and `return_unconsumed_ticks`.
   Compute first tick as count minus batch size plus one. Refuse tick two
   of four, return three ticks and retry with zero added time. Require unchanged
   sealed bytes, receipt cursor, RNG and resources. Later events cannot enter
   the retry. Holds survive catch-up, deltas and edges apply once. Gap ticks
   one and two retain axes, zero look and no presses, tick three neutralizes.
   Keep gap acknowledgements independent from unresolved edges. Replay a late
   unique edge only inside its original window. Reject conflicting duplicates.
3. Use per-channel FIFO with a shared 16 queued, eight new per command and
   256 encoded bytes. At capacity return a visible sequence range and resync
   request. Test same-poll tap and released hold separately, explicit addressed
   cancel, unsupported verb, final legal tick `r+N-1` and expiry at `r+N`.
   At ties apply forced reaction, detachment, defense, commitment, traversal,
   motion, then sequence and module ID. Return pending immediately and one
   final start/cancel/expiry/refusal. Serialize simulation-relevant pending
   work, keep transport retries outside authority. Hand A4.1 and A7.1 the
   same vectors and A3.3 the step host.
4. Use `client/player/PlayerController.{h,cpp}` as oracle only.
   `ReadLiveInputFrame` and `ApplyGamepadFrame` feed `ApplyReplayInput`.
   Pin `PlayerReplayInputFrame` wish, `moveScale`, jump/crouch presses and
   sprint. Read `CaptureReplaySnapshot` into `PlayerReplaySnapshot` after
   `ResetReplayFrameCounter`. Cover Walking/Noclip, pending flags, initialization,
   position, velocity, multiplier, jump, blocked stand and capture loss where
   the corresponding fixture supplies physics. Compare representable fields
   only. In `UpdateWalking`, pin legacy walk/sprint/crouch to 8/15/4 m/s
   and jump input to 9. Standing requires both `player_has_space_to_stand`
   and `set_player_crouched(false)`. Trace `create_player_controller` and
   its two `FeetCapsule` shapes through `update_player`. These values
   characterize the legacy path. A4.2 uses the design presets. Keep an
   offline copy of the frame values for A8.2 retirement.

### A2.1 · semantic rig and geometry {#body-a-21}

**Opus brief.** Build a versioned rig companion and an independent generated
readback course for biped, quadruped, fish and bird. Check ancestor expansion
at both importer ceilings and separate physical geometry from visual binding.
Show the old producer check missing a helper ancestor first. Ship no licensed
content and change no LMS2 or LANM reader. Run `RigRoleReadback` and existing
`SkeletalSceneImport` in `asset_processor_round_trip_test`, build `asset_processor`
and run `python3 -B tools/blender/test_validate_glb.py`.

| Task and issue | After | Write set | Build | Revision | Risk | Detector, red → green |
| --- | --- | --- | --- | --- | --- | --- |
| **A2.1a** Expanded topology fixtures · M · Part of #2385 | E | `+test/authoring/GeneratedBodyRigs.h` `test/tools/skeletal_asset_round_trip_test.cpp` `tools/blender/validate_glb.py` `tools/blender/test_validate_glb.py` | — | 0 | Kit | `ValidateGlbTests.test_expanded_joint_limit` feeds 128 named joints plus a unique helper through `Validator._validate_skin_profile` → expanded 128 passes, 129 refuses. `RigRoleReadback.ExpandedTree` drops a non-joint ancestor → all four independent parent/rest tables match and engine 256 passes, 257 refuses without replacing prior output. |
| **A2.1b** Rig compiler and digests · L · Part of #2385 | a | `+common/animation/RigCompanion.{h,cpp}` `+b/RigGeometry.h` `test/tools/skeletal_asset_round_trip_test.cpp` | C | F | Kit | `RigRoleReadback.SplitDigests` swaps left/right, omits a required eye, aliases name hashes or scales a socket → reject by binding, verify virtual eye, pole, reach and capability rows. Updated map after rename changes visual binding only, changed reach changes authority. |
| **A2.1c** Stage and verify generation · M · Part of #2385 | b | `tools/asset_processor.cpp` `test/tools/skeletal_asset_round_trip_test.cpp` | U | F | Kit | `RigRoleReadback.PublishComplete` corrupt a skeleton pin or last companion after a valid generation → reload refuses, previous complete generation stays readable, valid reimport reproduces frames, sockets, shapes, capabilities and legacy LMS2 v1 and LANM v1/v2 bytes. |

**Implementation and handoff**

1. Start from `SkeletalSceneImport.RetainsNonJointAncestorsAndTheirAnimation`
   and the full-palette case in `test/tools/skeletal_asset_round_trip_test.cpp`.
   Generate original minimal scene nodes, skinned vertices and expected
   transforms independently of the importer. Include helper roots, shared
   ancestors counted once, a non-identity bind, shuffled skin order, mirrored
   error, virtual eye and missing optional limbs. Derive the producer limit
   from the union of each joint's ancestor path through the scene root.
   Reject bad parent graphs and off-scene ancestors. Keep the engine limit
   independent. Exercise weights summing to 254 versus 255 and invalid indices.
2. Preserve the source-node to expanded-index mapping built by `ImportSkeleton`
   (its `remap` covers skin joints only). Check source names at import because
   `common/animation/SkinnedMeshFormat.h` stores `Lms2Joint::nameHash`, parent,
   inverse bind and local TRS, without full names. Pin the expanded source
   descriptor and verify the projected LMS2 bytes with `HashJointName`,
   `LoadSkinnedMeshAsset` and `LoadAnimClipAsset`. Use
   `common/authoring/PrefabDigest.{h,cpp}` (`Sha256`) on canonical bytes.
   Keep importer-only dependencies out of runtime. U adds `RigCompanion.cpp`
   and `PrefabDigest.cpp` to the standalone tool with its required includes
   and JSON dependency. The round-trip target already links common and compiles
   the processor with `main` renamed.
3. `CompileRigCompanion` and `ReadRigCompanion` consume
   `luminumbra.body_rig.v1` and expose immutable `RigGeometry` and visual
   binding separately. Follow the [socket table](@ref body-rig). Canonicalize
   Y-up metres, sign-normalized rotation, right-handed unscaled +Z/+Y sockets,
   one root, side/ordinal, ancestry, chain order, limits, mass sum, self filters,
   envelopes, stance shapes, hurt regions, gait, masks and protected ancestors.
   Virtual roles consume gameplay frames only. Cap at 48 frames, 32 hurt,
   eight structural and four held shapes. Validate playable eye, grip, four
   supports and paired wings **only where required**. No mesh or clip in
   the authority digest. Return a capability set per generated plan to A1.2,
   quantized rest shapes to A3.2 and bindings to A2.2/A2.3.
4. Opt in at `process_skinned_gltf`. Stage mesh, `PrepareAnimationClips`,
   `WriteAnimationClips` and companion together, reload all pins before
   switching the manifest. The ordinary importer writes the mesh before
   sibling clips. Preserve its existing callers and the last good generation
   on companion failure. Test late failure separately from parse failure.

### A3.1 · preparation, geometry and fields {#body-a-31}

**Opus brief.** Export a bounded, immutable collision and medium view through
the existing physics wrapper. In an isolated host reproduce silent uncovered
motion, stale edits and missing undersides. Separate global refusal from
per-owner wait and prove retry, stable identity and resource limits without
introducing a movement solver. Build `common_tests` and run `BodyCollisionAdmission`
alongside the existing simulation collision and clock cases.

| Task and issue | After | Write set | Build | Revision | Risk | Detector, red → green |
| --- | --- | --- | --- | --- | --- | --- |
| **A3.1a** Coverage and reservations · L · Part of #2386 | E | `+b/CollisionView.h` `common/systems/PhysicsSystem.{h,cpp}` `+test/physics/BodyCollisionAdmission_test.cpp` | T | I | Physics | `BodyCollisionAdmission.Coverage` count success as full coverage or accept stale tick/edit → invalid owner or failed sampling refuses globally, saturated distant ring waits intact, covered neighbor advances, 64/65, 128/129 and terrain reserve cases match the independent set. |
| **A3.1b** Stable shapes and supports · M · Part of #2386 | a | `common/systems/PhysicsSystem.{h,cpp}` `b/CollisionView.h` `test/physics/BodyCollisionAdmission_test.cpp` | — | I | Physics | `BodyCollisionAdmission.StableGeometry` key by Jolt slot, invert a diagonal or erase an underside → reversed registration and duplicates yield the same ordered triangles, solid faces, descriptors, support point, normal, local anchor and velocity. Unknown space blocks. |
| **A3.1c** Field snapshot and retry · M · Part of #2386 | b | `+b/MediumView.h` `common/world/GameSession.{h,cpp}` `test/physics/BodyCollisionAdmission_test.cpp` | — | I | Session, Physics | `BodyCollisionAdmission.FrozenRetry` mutate flow after freeze, reuse changed anchors or advance the failed tick → same view within a tick, new generation next preparation, zero refusal spend, identical retries, explicit wait on missing local coverage in both host modes. |

**Implementation and handoff**

1. Use `MakeSimulationCollisionWorld` and
   `GameSessionHeadlessWorldTest.SimulationCollisionsIgnoreRenderCadenceAcrossSessionTicks`
   in `test/common/GameSessionHeadlessWorld_test.cpp` as construction examples.
   Build a local fixture, no new dependency on anonymous helpers. Pass ordered
   owner tokens and group spans independently of A1. A3.2 adapts typed keys.
   Reuse `SimulationHorizon::valid/add/covers`, `SimulationCollisions::Column`,
   `prepare_simulation_collisions_impl` and `refresh_simulation_collisions`.
   Preserve the public legacy path. Export a checked `PreparedCollisionView`
   with tick, `collision_edit_revision()`, content and owner-set identity,
   per-owner coverage and counters. The existing fast path keys only tick and
   edit. Reject same-tick owner changes or rebuild before any step. Invalidate
   old leases on edit, failed prepare, reset and restore.
2. Reproduce the complete 3×3 ring union by sorted column ID in the test.
   Overlap rings, then separate enough to overflow, include negative coordinates,
   a refused edit refresh, invalid anchor and a group straddling capacity.
   Reserve whole groups before publishing. Share `kSimulationOwnerBudget`
   across character kinds, deduplicate host anchors for their owners, keep
   dynamic registrations and Jolt slots counted separately, respect
   `kSimulationColliderBudget` and `kTerrainBodyHeadroom`. Check
   `simulation_collision_owner_visit_count`, `simulation_collision_sample_count`,
   `simulation_collision_uncovered_owner_count` and `simulation_collision_hash`.
   A global failure invalidates the lease, consumes no simulation and may
   retain the wrapper's preallocated slots. A wait preserves velocity, reports
   blocked edges and buys no deferred travel.
3. Copy admitted 17×17 samples from the published column built through
   `common/systems/SHIELD_WorldSystem.cpp` (`sample_simulation_collision`)
   and `common/world/TerrainCollision.h` (`OverlayTerrainCollision`).
   Verify triangle split against the pinned heightfield on an asymmetric cell.
   Map terrain by column/cell/face and explicit solids by stable provider,
   generation and subshape. Gather conservatively including quantization
   margin, deduplicate and sort before exposure. Include tagged ladder/ledge,
   overhang and moving support fixtures. Keep all new Jolt access inside
   `PhysicsSystem.cpp`. Export engine values only. No edits to terrain generation.
4. Split reservation in `GameSession::PrepareSimulationCollisions` from sampling
   the published read view after the existing rigid boundary. Use
   `SimulationAnchors`, `SetHostSimulationAnchors`, `SampleRegionalWind`,
   `common/systems/WaterSystem.h` (`get_water_level_at`, `get_water_flow_at`)
   and `common/systems/WindFieldSystem.h` (`SampleWind`). Freeze bounded
   samples and their revisions, with explicit dry/absent versus unavailable
   results. Test same-tick edits and stale generation rejection. A legacy
   success when active regions or durable residency are off supplies no view.
   Use the explicit fixture provider in both modes. Hand A3.3 the reserve/read
   seam and A3.2 the immutable inputs. No additional rigid step, clock owner
   or live creature admission.

## Second wave · primitives {#body-a-primitives}

### A1.2 · profiles and trusted modules {#body-a-12}

**Opus brief.** Compile immutable `luminumbra.body_profile.v1` values against
`RigGeometry` and the ledger. Use `common/core/ModuleRegistry.h`
(`register_module`, `startup`, `shutdown`) for service lifetime and
`common/core/PhaseScheduler.h` (`compile`, `ordered_ids`) for stable phase
order. Expose the [feature API](@ref body-features) through an optional,
pinned C procedure table. Prove built-in and trusted equivalents in
`common_tests`, `native_plugin_loader_test` and the relocated SDK consumer.

| Task and issue | After | Write set | Build | Revision | Risk | Detector, red → green |
| --- | --- | --- | --- | --- | --- | --- |
| **A1.2a** Resolve policy · M · Part of #2384 | A1.1c, A2.1c | `+b/BodyProfile.{h,cpp}` `+test/common/BodyFeatureAdmission_test.cpp` | C T | F | — | `BodyFeatureAdmission.Policy` duplicate a key, cycle bases, remove a grip or re-enable denied slide → scratch refusal or explicit optional disable. Defaults → base → profile → mode → server only narrow permissions at restriction layers. Equivalent reordered JSON matches, changed physical policy changes digest. |
| **A1.2b** Feature graph and slices · L · Part of #2384 | a | `+b/FeatureRegistry.{h,cpp}` `test/common/BodyFeatureAdmission_test.cpp` | C | I | — | `BodyFeatureAdmission.Graph` inject cycle, exclusive writers, 33rd module, escaped slice, trailing bytes or failed callback → stable ID order, bounded initialize/propose/settle/encode/restore, one accepted cost, zero disabled queries, no failed publication. |
| **A1.2c** Native registration · L · Fixes #2384 | b | `+include/luminumbra/abi/body_feature.h` `+include/luminumbra/body/Feature.h` `common/mods/NativePluginLoader.{h,cpp}` `test/mods/DummyNativePlugin.c` `test/mods/NativePluginLoader_test.cpp` `test/sdk/installed_consumer/abi.c` `test/sdk/installed_consumer/main.cpp` `test/sdk/test_installed_sdk.py` | K | F | SDK | `BodyFeatureAdmission.Trust` wrong pin, missing local trust, residency/rules mismatch, short table or retained callback → `NativePluginLoader::load` checks `LumPluginInfo` before init, `LumHostApi::get_proc_address` exposes sized POD buffers only, trace matches built-in, `shutdown` quiesces callbacks. Install both headers and check `PUBLIC_HEADERS`. |

### A2.2 · layers and constraints {#body-a-22}

**Opus brief.** Add optional ordered pose evaluation next to `SamplePose`,
`BlendPoses` and `ComputeJointPalette`. Retarget by role with bind-relative
deltas, solve bounded constraints and drive procedural gait from resolved
travel. Preserve the legacy `AnimationPlayerComponent` path and static
`common/animation/MorphMesh.cpp` (`EvaluateMorphMesh`). Deliver
`BodyPoseConstraints` with independent landmarks over two strides.

| Task and issue | After | Write set | Build | Revision | Risk | Detector, red → green |
| --- | --- | --- | --- | --- | --- | --- |
| **A2.2a** Mask and retarget · M · Part of #2385 | A2.1c | `common/animation/AnimationRuntime.{h,cpp}` `+common/animation/BodyPose.{h,cpp}` `+test/common/BodyPoseConstraints_test.cpp` | C T | I | — | `BodyPoseConstraints.Order` rotate a foot under a hand mask or change `NlerpQuat` → base, normalized overrides and reference additives in order, unmapped bind joints unchanged, twist and length ratios respected, legacy `PoseChecksum` and morph bytes stable. |
| **A2.2b** Plant and reach · L · Part of #2385 | a | `+common/animation/BodyConstraints.{h,cpp}` `common/animation/BodyPose.cpp` `test/common/BodyPoseConstraints_test.cpp` | C | I | — | `BodyPoseConstraints.Plants` flip a pole or duplicate a contact → analytic two-link and bounded longer chains reach within 2 cm or explicitly clamp. Two strides at four samples/tick hold support-local drift and ground error ≤2 cm, one contact per foot/cycle with or without clips. Check 0.8–1.2 stride warp and layer/IK limits. |

### A2.3 · root motion and palettes {#body-a-23}

**Opus brief.** Bake authorized root proposals at `PrepareAnimationClips`,
remove consumed deltas and prove clip-free parity. Stage immutable companion
readback beside the closed `WorldContentKit` loader. Protect critical
ancestors during palette reduction. Run `BodyRootPathAndLod` in the importer
and client test targets against generated content.

| Task and issue | After | Write set | Build | Revision | Risk | Detector, red → green |
| --- | --- | --- | --- | --- | --- | --- |
| **A2.3a** Root extraction · M · Part of #2385 | A2.1c, A1.1c | `+common/animation/BodyRootPath.{h,cpp}` `tools/asset_processor.cpp` `+test/authoring/BodyRootPath_test.cpp` | C U T | F | Kit | `BodyRootPathAndLod.Seams` consume a loop twice, overshoot warp or repay a clipped delta → unwrapped translation/yaw equals the pinned procedural path, visual residual zero, warp ≤20% and ≤5° per tick, no debt. Add the same utility to the standalone tool. |
| **A2.3b** Palette and kit · M · Fixes #2385 | a | `+common/animation/BodyPalette.{h,cpp}` `+client/app/BodyKit.{h,cpp}` `+test/rendering/BodyPalette_test.cpp` | C L T | F | Kit, Render | `BodyRootPathAndLod.Protected` drop an eye ancestor, shift a grip, stale a manifest or require a GLB → `SkinnedVertexData` remaps to retained ancestors with sum 255 at 256/64/24 or proxy. Keep phase, contacts, bounds and required frames. Stage optional core clips separately. `client/app/WorldContentKit.cpp` (`LoadWorldContentKit`, `Fields`, `LoadParts`) still accepts closed v1 unchanged. |

### A3.2 · deterministic movement {#body-a-32}

**Opus brief.** Resolve integer motion from ledger state, role shapes and the
prepared view. Keep broad-phase gathering in `PhysicsSystem` and compute
local narrow-phase contacts with fixed arithmetic. Run `BodySweepCourse` on
independent analytic obstacles and support motion. Share slope and drift
results with #114. Preserve the legacy 50° constant and 0.7 m step path.

| Task and issue | After | Write set | Build | Revision | Risk | Detector, red → green |
| --- | --- | --- | --- | --- | --- | --- |
| **A3.2a** Continuous sweeps · L · Part of #2386 | A1.1c, A2.1c, A3.1c | `+b/BodySweep.{h,cpp}` `common/systems/PhysicsSystem.cpp` `+test/physics/BodySweepCourse_test.cpp` | C T | I | Physics | `BodySweepCourse.RelativeCast` omit secondary shape or angular travel, reverse tied pairs → full-speed 10 mm wall and rotating corner stop, same earlier-rounded u16 TOI, obstruction/typed target/role/shape ordering and pair results under permutation. Extend A3.1 candidate adapter over `OverlayTerrainCollision` samples. |
| **A3.2b** Integrate and constrain · L · Part of #2386 | a | `+b/BodyMotion.{h,cpp}` `test/physics/BodySweepCourse_test.cpp` | C | I | Physics | `BodySweepCourse.Support` discard signed remainder, pass a roof or truncate candidates → checked wide arithmetic at 30 Hz, clipped tangent, three clear step casts and atomic expansion. Test 350/351 mm and 45°/just above, moving anchor, ≤2 mm penetration and drift in 120 idle ticks, progress in two eligible ticks, overflow at last safe point with reason. |

Count four passes, 64 world casts including posture and traversal, 16 environment
probes, 128 candidates and 64 neighbor pairs **per full body per tick** across
all callers. Test each limit and one more. Use `common/world/TerrainCollision.h`
(`kPlayerMaxSlopeDegrees`) only as legacy reference.

### A4.1 · input parity {#body-a-41}

**Opus brief.** Capture ordered keyboard, mouse and pad intent before a tick is
available. Extend bindings without renaming `user.controls.*`. Measure parity
after dead zones and gate ownership, preserving local and game commands.
Run `BodyDeviceParity`, existing pad and one-shot capture cases. A8.2 owns
live dispatch. Keep UI documents and router ownership policy unchanged.

| Task and issue | After | Write set | Build | Revision | Risk | Detector, red → green |
| --- | --- | --- | --- | --- | --- | --- |
| **A4.1a** Bind and normalize · M · Part of #2387 | A1.1c | `client/player/InputActions.h` `client/input/GamepadInput.{h,cpp}` `+client/player/BodyBindings.{h,cpp}` `+test/client/BodyDeviceParity_test.cpp` | L T | I | Input | `BodyDeviceParity.Reach` normalize half pace, omit a sector, conflate lean with use → `InputAction`, `kInputActionDefs`, `GamepadBindings::Defaults/Bind` and `GamepadInput::Poll` expose every manual verb, direction, chord, toggle, trim, bank and vertical input. Matched axes, signed trigger difference, mouse and integrated stick look produce matching bytes and one pace modifier. |
| **A4.1b** Capture and neutralize · M · Part of #2387 | a | `+client/player/BodyCapture.{h,cpp}` `client/app/InputCallbacks.{h,cpp}` `client/input/GamepadGate.h` `test/client/BodyDeviceParity_test.cpp` | L | I | Input | `BodyDeviceParity.Ownership` lose a rapid down/up or replay a dismissed press → optional `InputCallbackBindings` sink in `key_callback`, `mouse_button_callback`, `mouse_callback`, `window_focus_callback` and `RefreshInputOwnership` preserves poll order. `MakeGamepadGate` uses `client/app/UiInputRouter.h` (`GameplayAllowed`, `Revision`). On focus/capture/rebind/disconnect release once, quarantine until neutral, give immediate pending feedback, preserve photo, codex, farm and dismissal. |

## Third wave · fixed motion {#body-a-fixed-motion}

### A3.3 · isolated session {#body-a-33}

**Opus brief.** Integrate the primitive modules through an opt-in test roster.
Exercise `GameSession::TickSimulation` and `ServerWorldRunner::RunFixedTicks`
in both host modes. Keep the simulation clock, regional admission and existing
nonparticipants in order. Record visits and publication by typed key. No
production switch. Run `BodyTickOwnership` in common and runner tests.

| Task and issue | After | Write set | Build | Revision | Risk | Detector, red → green |
| --- | --- | --- | --- | --- | --- | --- |
| **A3.3a** Ordered step · L · Part of #2386 | A1.2c, A2.2b, A2.3b, A3.2b | `+b/BodyStep.{h,cpp}` `+b/BodyRegistry.h` `+test/common/BodyTickOwnership_test.cpp` | C T | I | — | `BodyTickOwnership.Stages` perturb proposal order, debit twice or inject a failed settle → sorted read, decide, propose, sweep, pose at both boundaries, contacts and one settled publication per eligible owner. No publication on fault, exact queue and next-step impulse on replay. |
| **A3.3b** Host ownership · L · Fixes #2386 | a | `common/world/GameSession.{h,cpp}` `common/animation/AnimationRuntime.{h,cpp}` `server/ServerWorldRunner.{h,cpp}` `+test/simulation/BodyHosts_test.cpp` | T | I | Session, Host, Physics | `BodyTickOwnership.Hosts` double-step mixed avatars, sample twice, skip an empty creature view or apply impulse early → one rigid update per admitted tick, one motion and pose writer, matches single steps on retries, catch-up and reordered storage. Participation off preserves current hashes. |

Use `PrepareSimulationCollisions` before either host can spend work.
Outer `RunFixedTicks` currently calls `PhysicsSystem::update` and
`update_avatars` before the session. Integrated `StepHostPhysics` calls the
latter only without physics creatures. `StepCreatureAvatars` also updates the
whole avatar list. Partition ownership before those calls. Apply prior rigid
impulses once, take A3.1's read view at the scheduled boundary, preserve
`CreatureTickAdmission::Capture/Allows/ElapsedTicks` and exclude participating
players from `SamplePosesOnTick`. Insert the same body dispatch after
`BlendCreatureSurvivalWishes` and before `RunMatingResolveOnTick`, with an
equivalent empty-roster branch. Publish anchors, hashes and events from the
same settled tick. The prediction adapter needs this pure step without ECS AI.

### A7.1 · body wire protocol {#body-a-71}

**Opus brief.** Add opt-in body admission and bounded versioned frames alongside
replication v1. Reuse the A1 canonical command, keep input and edge acknowledgements
separate and test real transport delivery classes. Preserve the old 19-byte
dispatch and lockstep Hello. Run `BodyWireRoundTrip` and the existing admission,
endpoint, delta, queue and loopback suites.

| Task and issue | After | Write set | Build | Revision | Risk | Detector, red → green |
| --- | --- | --- | --- | --- | --- | --- |
| **A7.1a** Positive handshake · M · Part of #2390 | A1.2c, A4.1b | `common/net/ReplicationAdmission.{h,cpp}` `common/net/ReplicationProtocol.{h,cpp}` `+test/net/BodyWireRoundTrip_test.cpp` | T | W | Net | `BodyWireRoundTrip.Tags` route a body command as Hello, admit changed pin or send before reply → `ReplicationAdmissionState::OnFrame`, `AdmittedReplicationTransport::PumpAdmission/SendFrame` and `PeekReplMessageType` separate setup/reply, commands, state, control and results by fresh tags. Reject before spawn. Keep v1 `DecodeUsercmd` and v4 `HelloMatches`. |
| **A7.1b** Consumption and receipts · L · Part of #2390 | a | `+common/net/BodyCommands.{h,cpp}` `common/net/ReplicationEndpoint.{h,cpp}` `test/net/BodyWireRoundTrip_test.cpp` | C | W | Net | `BodyWireRoundTrip.Commit` newest-only `UsercmdReceiver::Receive` drops reordered tap or a packet advances ack during refusal → `ReplicationClient::SendUsercmd` sibling sends current plus two prior commands and outstanding IDs. `PumpInbound` orders by epoch/tick/sequence, applies gaps and late expiry, emits contiguous consumption ack only on commit, one reliable result per edge. |
| **A7.1c** Baselines and transport · L · Part of #2390 | b | `common/net/ReplicationProtocol.{h,cpp}` `common/net/ReplicationDelta.h` `common/net/ReplicationEndpoint.cpp` `common/net/NetworkSim.h` `test/net/BodyWireRoundTrip_test.cpp` | — | W | Net | `BodyWireRoundTrip.Baselines` mutate one remainder, remove a parent, reuse an ID or reorder reliable results → lossless `BroadcastSnapshotEntities` companion, complete controlled-root interest, ordered reliable setup/results/effects and unreliable input/state. `MakeSnapshotDelta` / `TryApplySnapshotDelta` equivalents rebuild from acknowledged state only or request a replacement with no partial apply. |

Follow the [traffic table](@ref body-network). Match rules, seed, content,
30 Hz, precision, effective profiles, rig, item, module pins, features, policy
epoch and lead 0–8. Test stale/new generation, conflicting duplicates, missing
page, removal, full reset, oversized lengths and negotiated transport bound.
Cap owner state at 4096 bytes, remote record at 256 bytes and pages at 32
records. Test `common/net/LockstepSession.h` (`ILockstepTransport`, `FrameDelivery`)
through `common/net/GnsTransport.cpp` and `common/net/NetSocketsTransport.cpp`
(`SendFrame`) using their delivery seam. `NetworkSim::Send` jitters both
classes. Verify sequence handling even when a later reliable result arrives first.

## Fourth wave · biped {#body-a-biped}

### A4.2 · feel, stance and camera {#body-a-42}

**Opus brief.** Implement the [preset curves](@ref body-feel) and the single
[eye and body contract](@ref body-rig) as modules and presentation adapters.
Build an independent integer oracle for all three presets. Show blocked
stance transitions and both views of one generated biped. Leave live client
selection for A8.2. Run `BipedFeelOracle` in common and client tests.

| Task and issue | After | Write set | Build | Revision | Risk | Detector, red → green |
| --- | --- | --- | --- | --- | --- | --- |
| **A4.2a** Inertia and resources · L · Part of #2387 | A3.3b, A4.1b | `+b/BipedMotion.{h,cpp}` `+b/BodyResources.{h,cpp}` `+test/physics/BipedFeelOracle_test.cpp` | C T | I | — | `BipedFeelOracle.Curves` delay response or change a brake knot → 60 ticks per case, all exact velocity, remainder, distance, reversal, yaw, stamina, fatigue and injury samples. Balanced walk starts 0,600,1200,1800,2400,2700,3000,3300,3600 then brakes 2400,1200,800,400,0 mm/s. Check 40 kg load, limp, disabled resources and dead zone. |
| **A4.2b** Posture and clearance · M · Part of #2387 | a | `+b/BodyPosture.{h,cpp}` `test/physics/BipedFeelOracle_test.cpp` | C | I | Physics | `BipedFeelOracle.Posture` expand through a roof or reset a reversed peek → three adjacent shape sets, five trim stops and analog intermediates, four-tick lean to 25 cm/12°, swept partial pose and four-tick recenter. ±75°/45° free-look leaves travel and gameplay aim unchanged. |
| **A4.2c** Mapped eye and visibility · L · Part of #2387 | b | `+client/player/BodyView.{h,cpp}` `client/rendering/Camera.h` `client/rendering/passes/GBufferPass.{h,cpp}` `client/rendering/passes/ShadowPass.cpp` `res/shaders/shadow_map.vert` `+test/client/BodyView_test.cpp` | L T | 0 | Render | `BipedFeelOracle.Eye` view through cover, hide limbs or allow revoked third person → set `Camera` frame via `updateCameraVectors`, eye/midpoint matches observer pose, bob ≤25/8 mm walking/aiming, comfort only visual. Sweep boom and collapse immediately. `geometry_pass_skinned_meshes`, `prepare_shadow_casters`, `draw_shadow_casters`, `ShadowPass::execute` and shader `main` use one full-detail palette for legs, hands, shadow and reflections. Cull interior head only for local eye. |

### A4.3 · biped decision source {#body-a-43}

**Opus brief.** Bring one transient server biped through A3.3 by translating
the final AI wish into A1 intent. Preserve perception, planning and modifiers
and the existing nonparticipant path. Run `BodySourceEquivalence` with the
same fixture module set for human and NPC. Do not require the parallel A4.2
branch or turn on durable creature participation.

| Task and issue | After | Write set | Build | Revision | Risk | Detector, red → green |
| --- | --- | --- | --- | --- | --- | --- |
| **A4.3a** One writer · L · Part of #2387 | A3.3b, A4.1b | `common/ai/CreatureBrainSystem.h` `common/ai/InstinctLocomotionSystem.cpp` `common/ai/SteeringConsumer.h` `+common/ai/CreatureBodyIntent.{h,cpp}` `common/world/GameSession.cpp` `+test/ai/BodySourceEquivalence_test.cpp` | C T | I | Session, Physics | `BodySourceEquivalence.Writers` retain XZ, rest recovery or movement drain in `RunCreatureBrainSystemOnTick` → one base from `RunInstinctLocomotionOnTick` (`LocomotionIntentComponent::wish_xz`) or brain, `RunSteeringConsumerOnTick` and survival modifiers once. Mirror settled stamina once. Equal commands yield equal pose/contact/cost bytes excluding source, zero planner visits in prediction. |
| **A4.3b** Filter routes · M · Fixes #2387 | a | `common/ai/AStarGrid.h` `+b/BodyNavigation.{h,cpp}` `common/ai/BodyWish.cpp` `test/ai/BodySourceEquivalence_test.cpp` | C | I | Session | `BodySourceEquivalence.Replan` allow an obsolete jump after losing capability → `NavGrid` / `FindPath` filter links by clearance, reach, cost, slope, support, medium and resource. Invalidate on load, injury, policy or geometry revision, recheck on arrival, replan with a reason and no granted action or hit. |

Read `common/ai/InstinctPlanner.cpp` (`PlanInstincts`), `common/ai/CreatureBrain.h`
(`DecideCreatureAction`), `common/ai/UtilityAI.h` (`SelectAction`),
`common/ai/Perception.h` (`InVisionCone`) and `common/ai/Flocking.h`
(`ComputeFlockSteer`). Preserve their order. Inject neutral motion fixtures
until A4.2 lands. Repeat with real presets in the actions wave.

### A7.2 · predict, restore and interpolate {#body-a-72}

**Opus brief.** Drive the isolated step immediately for the owner and compare
at the correction's tick. Adapt the real replication endpoints and a new client
host. The skinned demo provides a remote interpolation example. Deliver
`BodyPredictionHistory` with seeded loss, moving supports, provisional effects
and bounded memory. T registers the net test with `world_open_refusal_test`,
adds `server/modes/Replicate.cpp` there in A7.2b and keeps the client case
in `input_capture_one_shot_test`.

| Task and issue | After | Write set | Build | Revision | Risk | Detector, red → green |
| --- | --- | --- | --- | --- | --- | --- |
| **A7.2a** Owner history · L · Part of #2390 | A3.3b, A7.1c | `+common/net/BodyPrediction.{h,cpp}` `common/net/ReplicationEndpoint.{h,cpp}` `+test/net/BodyPredictionHistory_test.cpp` | C T | I | Net | `BodyPredictionHistory.Restore` use `LocalPlayerPredictor::RecordInput/Reconcile` XZ replay on a vertical step or omit a support revision → ≤1 mm static zero-loss error. Store 128 pre/post boundaries, input, epoch, proxy and event IDs. Restore whole group at S, replay S+1 to frontier, unresolved edges once. Missing history/proxy suspends and requests a fresh baseline without durable effects. |
| **A7.2b** Remote and presentation · M · Part of #2390 | a | `+client/player/BodyPredictionHost.{h,cpp}` `common/net/ReplicationEndpoint.cpp` `server/modes/Replicate.cpp` `test/net/BodyPredictionHistory_test.cpp` `+test/client/BodyPredictionHost_test.cpp` | L T | I | Host, Net | `BodyPredictionHistory.Remotes` duplicate a provisional event, interpolate through relocation or wrap gait backwards → `RunReplicate` fixture through `NetworkSim::Tick` and `SnapshotInterpolator::Push/Sample` companion clamps 32 samples at newest complete tick minus three. Shortest rotation, unwrapped gait, stamped discrete state, reset on death/control/epoch/teleport. Smooth safe residuals over three ticks, cancel rejected events, no repeated send, audio or cost. |

## Fifth wave · actions {#body-a-actions}

Use A1.2 registration and private feature slices. Each brief owns its fixture
composition. A8.2 collects the production roster. This keeps these four branches
independent of one another's headers and registry edits.

### A5.1 · traversal {#body-a-51}

**Opus brief.** Add explicit jump, vault, mantle, climb and ladder requests
using `BodyNavigation`, `BodySweep` and `BodyRootPath`. Revalidate targets on
each tick for human and NPC. Use the [manual windows](@ref body-feel) at both
limits and one unit outside. Run `TraversalClearanceTrace` with moving and
disappearing obstacles and a separate debit ledger.

| Task and issue | After | Write set | Build | Revision | Risk | Detector, red → green |
| --- | --- | --- | --- | --- | --- | --- |
| **A5.1a** Entry and cost · M · Part of #2388 | A4.2c, A4.3b | `+b/TraversalAdmission.{h,cpp}` `+test/ai/TraversalClearanceTrace_test.cpp` | C T | I | Physics | `TraversalClearanceTrace.Entry` remove far landing, overreach or debit jump with vault → explicit selection wins, optional ties by distance then ID, check 360–1000 mm vault and >1000–1800 mm mantle. 5000 mm/s jump once, two grounded grace ticks, five buffered. Successful vault costs exactly eight. |
| **A5.1b** Follow and abort · L · Part of #2388 | a | `+b/TraversalAction.{h,cpp}` `+test/physics/TraversalPath_test.cpp` | C T | I | Physics | `TraversalClearanceTrace.Path` invalidate committed target, allow late cancel or blocked exit → swept 12/21 ticks, last legal cancel 2/4, first committed 3/5. Three-tick ladder alignment within 400 mm, 2 m/s reversible travel, climb 1.5 m/s. Recheck every reach and endpoint, explicit release or lost committed support falls, no root repayment. |

### A5.2 · ground, shore and recovery {#body-a-52}

**Opus brief.** Add momentum actions, surface buoyancy and a swept downed
proxy to the same motion step. Consume A3.1's published `MediumView` and the
admitted gravity once. Test both directions and all transition boundaries
with `TraversalMediumTimeline`. Leave diving below the surface and powered
recovery to B.

| Task and issue | After | Write set | Build | Revision | Risk | Detector, red → green |
| --- | --- | --- | --- | --- | --- | --- |
| **A5.2a** Slide and dive · M · Part of #2388 | A4.2c, A4.3b | `+b/GroundActions.{h,cpp}` `+common/animation/ActionPose.{h,cpp}` `+test/simulation/TraversalMediumTimeline_test.cpp` | C T | I | — | `TraversalMediumTimeline.Momentum` re-trigger held slide or ignore roof → 4.5 m/s entry, signed slope, 0.2 m/s decay, 1.25 sprint cap, 5° steering, cancel from tick 4, exit by 15 or below 2 m/s, 12-tick rearm and fresh press. Reverse dive and rising dolphin paths take 12/16 ticks, cancel in [0,2), Milsim restrictions hold. |
| **A5.2b** Water and impact · L · Fixes #2388 | a | `+b/Buoyancy.{h,cpp}` `+b/FallRecovery.{h,cpp}` `test/simulation/TraversalMediumTimeline_test.cpp` | C | I | Physics, Session | `TraversalMediumTimeline.Shore` chatter across shore, double gravity or lose impact tap → 250 mm wade at 70%, two ticks at ≥0.65 to swim or below 0.50 with support to leave. Current-relative drag, equilibrium, manual ascent and 25% air steering. Probe below/at 5 and 8 m/s relative descent, nine-tick stumble steering from three, blocked proxy recovery and single buffered debit. |

### A6.1 · held bodies and custody {#body-a-61}

**Opus brief.** Implement game-side exclusive claims using neutral hand and
pose services, generated items and a downed proxy. Reuse A3.2 casts and A2.2
socket constraints. Validate a single item graph through release, refusal,
drop and replay in `HeldObjectCustody`. Coordinate the identity handoff with
prop kit S1 without importing its future storage or M1 solver.

| Task and issue | After | Write set | Build | Revision | Risk | Detector, red → green |
| --- | --- | --- | --- | --- | --- | --- |
| **A6.1a** Claim and grip · M · Part of #2389 | A4.2c, A4.3b | `+b/BodyHands.{h,cpp}` `+common/game/BodyCustody.{h,cpp}` `+test/physics/HeldObjectCustody_test.cpp` | C T | I | Prop | `HeldObjectCustody.Claims` race two pickups or close a parent cycle → one stable winner, explicit loser, role reach and primary/support IK, one mass charge, reject overload. Join `common/game/ItemCatalogue.h` (`FindByType`) to `common/world/GroundObjectStore.h` (`find/erase/insert`) in scratch, preserve ID and rollback. |
| **A6.1b** Constrain and release · L · Part of #2389 | a | `+b/HeldMotion.{h,cpp}` `common/body/BodyCustody.cpp` `test/physics/HeldObjectCustody_test.cpp` | C | I | Physics, Prop | `HeldObjectCustody.Transfer` skip rotational clearance, double speed or drop into occupied space → up to four solids, actual intersecting coverage only, load affects pace and turn once. Charge ≤18 ticks, cancel or blocked release keeps grip, authority transfers at resolved socket once. Safe prop/body placement, stable replay graph and no duplicate impulse. |

### A7.3 · consumed ticks and replay {#body-a-73}

**Opus brief.** Add a bounded body replay family and canonical entity projection
alongside legacy empty-record playback. Reuse A7.1's command bytes, recompute
AI and prove complete checkpoints in `BodyReplayCheckpoints`. Use A3.3's
generic slices and fixture events for simultaneous action branches. Run
`common_tests` and `world_open_refusal_test` with both region settings.

| Task and issue | After | Write set | Build | Revision | Risk | Detector, red → green |
| --- | --- | --- | --- | --- | --- | --- |
| **A7.3a** Replay and boot codec · L · Part of #2390 | A3.3b, A4.2c, A4.3b, A7.1c | `common/replay/ReplayStream.{h,cpp}` `common/world/AuthorityBootDescriptor.h` `+common/replay/BodyTickRecord.{h,cpp}` `test/common/ReplayStream_test.cpp` | C | R | Net, Identity | `BodyReplayCheckpoints.Format` accept suffix, missing tick, stale roster pin or over-limit input → validate before boot, complete/suffix versions distinct, exact consumed source order, resolved gaps, late edges, control/epoch decisions and AI digest. Update `SupportedVersion`, `PlaybackVersion`, `ElidedVersion`, `ConfigurationMatches`, `ValidBootHeader`, `EncodeBootDescriptor` and `QueuedReplayRecorder`. Versions 3–8 unchanged. |
| **A7.3b** Capture and reproduce · L · Part of #2390 | a | `common/world/PlayerAvatar.{h,cpp}` `server/ServerWorldRunner.cpp` `server/modes/Replay.cpp` `+test/common/BodyReplayCheckpoints_test.cpp` | T | R | Host, Session | `BodyReplayCheckpoints.Consumed` feed body data to empty-only `RunReplay`, record a refused tick or flip a guard edge → `RunRecord` emits exactly one `InputRecord` per committed tick. `CaptureReplayHeader`, `RunReplay` and `CaptureCheckpoint` reproduce recomputed AI, schedule, entities, all sub-hashes every 30 ticks and final. Mutant diverges at expected tick/checkpoint. |
| **A7.3c** Lockstep bridge · M · Part of #2390 | b | `common/net/LockstepSession.{h,cpp}` `server/modes/Lockstep.cpp` `test/common/LockstepSession_test.cpp` | — | R | Net | `BodyReplayCheckpoints.Confirmed` reorder sources or record speculative input → `LockstepCollectInput`, `LockstepApplyStep`, `PumpTick` and `RecordReplayTick` use the same confirmed codec with separate lockstep ordering. Legacy empty fixture still byte-identical. |

Feed sorted body bytes and parent relations alongside `BuildAvatarEntitySnapshot`
into **both** `ComputeWorldSubHashes` and `ComputeWorldHashAndSubHashes`.
Exclude presentation, device, delivery order and telemetry. Keep the disabled
projection, existing weather metadata, schedule verification and
`common/ai/EcologyHash.h` (`ComputeEcologySubHash`) unchanged for A.

## Sixth wave · handling and authoring {#body-a-handling}

### A6.2 · aim and policy {#body-a-62}

**Opus brief.** Implement profile-driven view handling, ADS and optional
assistance in the shared body simulation. Use the [handling contract](@ref body-handling)
with synthetic game events. Compare owner, third person and AI in
`BodyAimTrace`. Keep the camera presentation separate from the resolved socket.

| Task and issue | After | Write set | Build | Revision | Risk | Detector, red → green |
| --- | --- | --- | --- | --- | --- | --- |
| **A6.2a** Transition and response · M · Part of #2389 | A6.1b | `+b/BodyAim.{h,cpp}` `+common/game/BodyItemProfile.{h,cpp}` `+test/common/BodyAimTrace_test.cpp` | C T | I | Prop | `BodyAimTrace.Reverse` reset a reversing fraction, use free-look origin or confirm an event twice → continuous 6/4-tick easing, profiled turn, arm lag, 90-tick sway and one deterministic recoil sequence per event. Same seeded direction for `BodyHands` and AI, obstruction denies invalid effects. |
| **A6.2b** Policy and view · M · Part of #2389 | a | `+b/AimAssist.{h,cpp}` `client/player/BodyView.cpp` `+test/client/BodyAimView_test.cpp` | C T | I | Render | `BodyAimTrace.Policy` select through cover or let local opt-in override denial → zero queries by default, on Milsim or any missing permission. Visible eligible targets rank by error, distance and ID under contract limits. Opposing input stops assistance. Prediction and authority agree, both camera views align to the same sight. |

### A6.3 · melee and game reactions {#body-a-63}

**Opus brief.** Use one phase machine for all nine preset/scheme pairs.
Compare against independent tick and geometry tables in
`MeleePhaseAndContactOracle`. Route game outcomes through a game-owned
effect interface, then publish deduplicated presentation events. Keep the
parallel aim module optional.

| Task and issue | After | Write set | Build | Revision | Risk | Detector, red → green |
| --- | --- | --- | --- | --- | --- | --- |
| **A6.3a** Windows and chains · L · Part of #2389 | A6.1b, A5.1b, A5.2b | `+b/MeleeClock.{h,cpp}` `+test/common/MeleePhase_test.cpp` | C T | I | — | `MeleePhaseAndContactOracle.Windows` shift a release or defense window one tick → every last legal and first illegal buffer, feint, morph, correction, cancel, parry, guard, chain, riposte and master strike matches the scheme tables. Balanced directional at 100 releases 109–114, recovery 115–124, ready 125. |
| **A6.3b** Relative contacts · L · Part of #2389 | a | `+b/RoleContacts.{h,cpp}` `+test/physics/MeleeContact_test.cpp` | C T | I | Physics | `MeleePhaseAndContactOracle.Swept` sample only endpoints, double turn or resolve behind a blocker → moving target, initial overlap, drag/accel and thin wall exercise four intervals. World, shield, guard, hurt ties in order, simultaneous independent trades, distinct glance/stop and bounded resweep, fail closed at 16 casts/128 candidate pairs per item. |
| **A6.3c** Outcomes and feedback · M · Fixes #2389 | b | `+common/game/BodyEffects.{h,cpp}` `+client/player/BodyFeedback.{h,cpp}` `test/common/MeleePhase_test.cpp` `test/physics/MeleeContact_test.cpp` | C L | I | Prop | `MeleePhaseAndContactOracle.Reactions` duplicate a confirmed event during hit-stop → distinct region, protection, footwork, charge and shield table outcomes, relative point travel once. Deduplicate action/target/ordinal. Flinch, stagger, knockdown and next-decision injury once. Presentation hold leaves simulation and buffers running. |

### A7.4 · effective values and trace player {#body-a-74}

**Opus brief.** Stage immutable profile edits and recorded input playback in
development sessions. Show effective values, source and rejection details
through the existing `player.state` widget service. Use an adapter outside
the UI lane. Run `BodyProfileEpoch` against a separately pinned golden for
each preset. Emit correctness evidence only.

| Task and issue | After | Write set | Build | Revision | Risk | Detector, red → green |
| --- | --- | --- | --- | --- | --- | --- |
| **A7.4a** Epoch activation · L · Part of #2390 | A7.2b, A7.3c | `+b/ProfileEpoch.{h,cpp}` `+common/replay/BodyTrace.{h,cpp}` `+test/common/BodyProfileEpoch_test.cpp` | C T | F | Net | `BodyProfileEpoch.Atomic` mutate mid-tick, hot-swap native, ignore one refusal or shorten committed duration → all peers admit at declared tick or retain the old generation. Pin in-flight revision, preserve spent costs, dispose queued edges explicitly, flush prediction. Rig, shape, state and module changes require restart. |
| **A7.4b** Widget and recorder · M · Fixes #2390 | a | `+client/app/BodyTuning.{h,cpp}` `client/main_client.cpp` `+test/client/BodyTuning_test.cpp` | L T | 0 | Input, Host | `BodyProfileEpoch.Trace` omit an edit tick or display a forbidden override as effective → `widgetServices` in `main` binds existing `BuiltinDeveloperWidgets` entry from `client/debug/DeveloperWidgetRegistry.cpp`. Show sources, queues, windows, paths, contacts, counters and restart reasons. Record boot, seed, geometry/field pins and edits, repeat twice per preset, off leaves authority unchanged. |

## Seventh wave · continuation and integration {#body-a-continuation}

### A8.1 · ordinary spawn and exact continuation {#body-a-81}

**Opus brief.** Add an offline body continuation codec and a transaction fixture
covering every committed biped action. Preserve legacy spawn inversion, refuse
incompatible exact continuations explicitly and leave the prior world intact
on every failure. Run `PlayerBodyContinuation` in client policy, common and
runner tests. Deliver frozen byte vectors and next-tick hashes before cutover.

| Task and issue | After | Write set | Build | Revision | Risk | Detector, red → green |
| --- | --- | --- | --- | --- | --- | --- |
| **A8.1a** Anchor policy · S · Part of #2391 | A5.1b, A5.2b, A6.2b, A6.3c, A7.4b | `client/player/SaveAnchor.h` `test/client/client_policy_test.cpp` | — | 0 | Input | `PlayerBodyContinuation.Feet` save live crouch or bob, invert using a new rig height → `StandingEyeHeight`, `SavedSpawnAnchorForFeet` and `FeetFromSpawnAnchor` retain walking feet via 1.8 × 0.95 m, camera anchor for Noclip, validated idle spawn only after identity and clearance. Exact state takes precedence. |
| **A8.1b** Controller scalar codec · L · Part of #2391 | a | `+b/BodyContinuation.{h,cpp}` `common/systems/PhysicsSystem.{h,cpp}` `common/world/PlayerAvatar.h` `common/world/PhysicsOwnerState.cpp` `common/persistence/WorldPersistenceRoundtrip.cpp` `+test/persistence/BodyOwnerCodec_test.cpp` | C T | S | Physics, Prop | `PlayerBodyContinuation.Scalars` mismatch precision, generation, float projection or size, or parse new bytes at legacy offsets → exact canonical round-trip and checked kind, lengths, allocator/reference ownership and total bytes. Old readers stay isolated. Unsupported exact import and oversized transaction refuse before allocation/publication. |
| **A8.1c** Scratch adoption · L · Part of #2391 | b | `common/world/GameSession.{h,cpp}` `common/core/SystemConfig.{h,cpp}` `+test/persistence/PlayerBodyContinuation_test.cpp` | T | S | Session, Identity | `PlayerBodyContinuation.Reopen` omit support, pending impulse/hit, shared owner or fail exact capture/write → no silent spawn fallback. Reopen at each traversal, medium, grip, aim, melee, downed and recovery boundary equals uninterrupted next ticks including queues, allocator, region hashes and journal. Rejection preserves source, destination, controls and journal. |

Extend `ControllerSchema`, `capture_player_owner`, `restore_player_owner`,
`capture_avatar_owner` and `restore_avatar_owner` behind the isolated selection.
The `GameSession::CapturePlayerOwner/RestorePlayerOwner` and avatar counterparts
are implemented at the **end of `PhysicsSystem.cpp`**. In `PhysicsOwnerState.cpp`
branch `OwnerSchema`, `ParseOwner`, `ValidateAvatarPhysics`, `ValidatePhysicsOwner`,
`ValidateAvatarOwner`, `EncodeAvatarOwner` and `DecodeAvatarOwner` by version.
Preserve the 40-byte avatar wrapper when the inner scalar suffices.
`ValidOwnerContinuation` reads kind at offset 4 and a frozen-avatar body ID at
20. Replace new-version offset assumptions with validated accessors.
Preflight 4096 canonical bytes, `PhysicsOwnerState::kMaxBytes` (64 KiB), aggregate
1 MiB payload and 1536 KiB record including encoding overhead. Test each +1.

Declare `OwnerContinuationOptions::owner_continuation` at creation.
`ConfigureOwnerContinuation`, `CaptureOwnerContinuation` and `SaveWorldStateToImpl`
must preflight a stable registry player, ordered avatars, shared links and
a full boundary snapshot. Refuse spawn-only saves stranding shared actions or
custody. Keep all [exact fields](@ref body-migration) including A surface state
needed for the next step. In `LoadWorldStateFrom`, `AdoptLoadedWorld`,
`AdoptWorldStateFrom` and `AdoptPreparedWorld` restore terrain, rigid references,
bodies, slices, then graph, supports and clearance in scratch. Publish only after
all validations. Reset network ephemera on rejoin. Keep pending offline commands.
Preserve `PrepareCreatureSave` and `AdmitSessionCreatures` refusals for B.
Prepare a body-only projection in `ComputeIdentityForRevision` exercised by
fixture values. Keep the effective live revision and production selection unchanged.

## Eighth wave · replacement {#body-a-replacement}

### A8.2 · replace the controller on every host {#body-a-82}

**Opus brief.** Take one five-PR stack in order. Prepare adapters and gate
migrations in the first four PRs with legacy defaults green. Switch the local,
dedicated and integrated paths together on the fifth, bump scoped authority,
remove the old class and rerun the complete `BodyHostCutover` inventory and
all prior proofs. Each PR builds on the preceding head. Never run two writers
against a live world.

| Task and issue | After | Write set | Build | Revision | Risk | Detector, red → green |
| --- | --- | --- | --- | --- | --- | --- |
| **A8.2a** Landing 1 · Local adapter · L · Part of #2391 | A8.1c | `+client/player/LocalBodyHost.{h,cpp}` `+client/player/PlayerCommands.{h,cpp}` `client/app/InputCallbacks.{h,cpp}` `client/app/DebugOverlays.{h,cpp}` `+test/client/BodyHostCutover_test.cpp` | L T | I | Input, Host | `BodyHostCutover.Local` replay captured shutter, allow detached gameplay or return under a roof → one dispatch, UI quarantine, permission on entry and exit, clear feet required, vertical and scroll multiplier preserved. Route `ProcessKeyInput`, `ApplyInputEvent`, `ProcessMouseScroll` and `ApplyKeyBindings` equivalents through explicit adapters. |
| **A8.2b** Landing 2 · Server adapters · L · Part of #2391 | a | `server/ServerWorldRunner.{h,cpp}` `server/modes/Replicate.cpp` `server/modes/NetRuntime.cpp` `server/modes/NetSoak.cpp` `server/modes/NetTcp.cpp` `server/modes/Gns.cpp` `server/modes/Steam.cpp` `+test/simulation/BodyServerCutover_test.cpp` | T | I | Host, Net | `BodyHostCutover.Server` route a packet by avatar slot or leave NPC direct wishes enabled → `Boot`, `SetAvatarMove` migration and `RunFixedTicks` use typed handles on the staged path, one accepted command, anchor and snapshot in every mode. Denied admission cleans up, no-creature and mixed rosters progress, headless links stay clean. |
| **A8.2c** Landing 3 · Composition and guards · L · Part of #2391 | b | `+common/game/BipedRoster.{h,cpp}` `common/world/GameSession.{h,cpp}` `common/systems/PhysicsSystem.cpp` `test/tools/test_region_authority_wiring.py` `test/physics/physics-replay.ps1` `tools/gates/validate-engine-frontier.ps1` `+test/tools/test_body_host_cutover.py` | C T | I | Physics, Session | `BodyHostCutover.Writers` feed inventory a retained singleton, missing admission guard or second avatar step → stage explicit registration of all prior modules and one motion writer per key. Prove old and new gate modes separately, retain the old assertions until removal. Check `ServerHeadlessHygiene`. |
| **A8.2d** Landing 4 · Migrate callers · L · Part of #2391 | c | `client/main_client.cpp` `client/app/SessionExit.h` `client/app/CreatureBodyAttachment.h` `client/app/InputCallbacks.{h,cpp}` `client/app/DebugOverlays.{h,cpp}` `client/player/LocalBodyHost.cpp` `client/input/GamepadInput.h` `test/client/LegacyBodyFrame.h` `test/client/gamepad_player_controller_test.cpp` `test/client/input_capture_one_shot_test.cpp` `tools/ci/tidy_suppression_baseline.json` | — | I | Input, Host, Session | `BodyHostCutover.Callers` omit autosave anchor or duplicate attachment → local host fixture exercises pad, camera, noclip, exit and re-entry with one dispatch and correct stream position. Production injects one legacy delegate from `main_client.cpp` into `LocalBodyHost` until landing 5. |
| **A8.2e** Landing 5 · Atomic switch and identities · L · Part of #2391 | d | `-client/player/PlayerController.{h,cpp}` `client/player/LocalBodyHost.cpp` `client/main_client.cpp` `common/world/GameSession.cpp` `server/ServerWorldRunner.cpp` `common/core/SystemConfig.{h,cpp}` `test/common/SystemConfig_test.cpp` `test/common/SimulationIdentityContract_test.cpp` `test/common/ReplayStream_test.cpp` `test/tools/test_system_config_identity.py` `test/tools/test_body_host_cutover.py` `tools/ci/test_engine_game_boundary.py` `tools/ci/engine_game_include_baseline.json` | L | A | Identity, Host, Session, Input, Render | `BodyHostCutover.Identity` accept a stale peer/save/replay under either region mode or leave an old include edge → reviewed independent identities agree across boot, admission, replay and save. Historical vectors retained. `BodyHostCutover.Production` detects a retained render-frame step or direct wish bypass → class scan empty, one settled step, debit, pose and snapshot per owner in local, server, remote and NPC scenarios, no added engine-to-game dependencies. |

**Stack boundaries and audits**

* Landing 1 converts `UpdateCodexObjectivesFarmHud`, `UpdatePhotoCapture`,
  `UpdatePhotoEnvironment` and `UpdatePhotoModeAndHud` to value/command
  access. Stage `BodyCapture`, `BodyView`, `BodyPredictionHost` and
  `BodyFeedback` behind `LocalBodyHost`. Keep the old callers building via a
  temporary adapter confined to this stack. Pass values or callbacks so no
  new engine file includes `PlayerController.h` or `GameSession.h`. Preserve
  all photo/exposure and codex consumers, `ProfileDriveNoclip`, `DrawDebugContents` and `SavedSpawnAnchor`
  behavior. Test permission denial before movement, blocked stand and held
  releases on lost ownership.
* Landing 2 moves every call in the six server modes to an input API with a
  disabled-path adapter until landing 5. Audit `RunReplicate` including its NPC
  `set_avatar_wish_velocity`, `RunNetHostServerMode`, `RunNetSoak`,
  `RunNetSoakClient`, `RunNetHost/RunNetJoin`, `RunGnsHost/RunGnsJoin` and
  `RunSteamHost/RunSteamJoin`. Replace newest-only application for body
  sessions. Preserve v1 decoder diagnostics. Compare `BuildAvatarReplStates`
  and `BuildEntityReplStates` membership to the new keyed projection.
* Landing 3 stages the body roster at `TickSimulation`, `StepHostPhysics` and
  `StepCreatureAvatars`. Audit `create_player_controller`, `update_player`,
  `set_player_crouched`, `player_has_space_to_stand`, `set_player_position`,
  `update_avatars` and `set_avatar_wish_velocity`. Keep only needed fixture,
  reader or nonparticipant behavior. Retain legacy negative coverage when
  replacing regex checks in `test_creation_callers_handle_admission_refusal`
  and the two PowerShell gates. Register the Python source-inventory mutation
  with T as `BodyHostCutover.Writers`.
* Landing 4 moves the last callers onto the adapter. In `main` replace creation,
  `release_player_controller`, `ApplyGamepadFrame`, `Update(deltaTime)`,
  `HandlePlayerVerbs`, mouse-to-camera writes, `player.state` binding and
  `controller_present` telemetry. Keep farming with its game owner. Sample
  through stalls. Move the outer `physics->update(deltaTime * timeScale)`
  responsibility to admitted fixed steps. Audit all `TickSimulation` loops,
  `SetLocalPlayerSimulationPosition`, both `SetSpawnPoint` sites,
  `SaveSessionWhenDue`, `SaveSessionOnExit`, streaming and
  `AttachMissingCreatureBodies`. Keep `tools/perf/validate_render_capture.py`
  metadata compatible without collecting performance data. Migrate frame
  fixtures offline before deletion. Extract small verb handlers and remove
  the `NOLINTNEXTLINE` tied to `HandlePlayerVerbs` and the corresponding
  baseline entry. Run `python3 -B tools/ci/check_tidy_suppressions.py --root .`.
  Check for stale source pins and shrink retired include entries at the switch.
* Landing 5 removes the last delegate, selects the staged composition once across
  hosts and binds the corresponding revisions in the same change. Drop the
  retired source from L. Require the production inventory and all host
  modes to pass before landing. Keep historical readers separate. For CI policy
  changes in the stack run `tools/ci/test_workflow_policy.py`,
  `tools/ci/test_check_workflow_trusted_checkout.py` and `tools/ci/test_ci_paths.py`
  with `python3 -B` and verify any affected hash pins.

## Ninth wave · qualification {#body-a-qualification}

### A8.3 · biped exit evidence {#body-a-83}

**Opus brief.** Qualify the shipped path in [all four proofs](@ref body-proofs)
using generated rigs only. Turn missing rows, mutated state and bad captures
into deterministic failures. Publish per-shard counts, seeds, digests, first
divergence and native eye/observer review. Close A only with independent visual
sign-off. No timing verdicts or comparative profiling.

| Task and issue | After | Write set | Build | Revision | Risk | Detector, red → green |
| --- | --- | --- | --- | --- | --- | --- |
| **A8.3a** Feel and conformance · M · Part of #2391, Part of #114 | A8.2e | `+test/client/BodyFeelMatrix_test.cpp` `+test/physics/BodyConformance_test.cpp` `+test/support/BodyCourse.h` | T | 0 | Input, Physics | `BodyAQualification.Course` remove a preset, shift one window, disable an angular sweep or perturb a foot → both adapters, player and NPC, every 60-tick feel segment and all nine scheme/preset pairs have nonempty independent oracles. Course below passes with missing clips, changed LOD, save/reload and denied actions. |
| **A8.3b** Headless soak · L · Part of #2391 | a | `+test/net/BodyPredictionSoak_test.cpp` `common/net/NetworkSim.h` `server/modes/Replicate.cpp` `test/support/BodyCourse.h` | T | 0 | Host, Net | `BodyAQualification.Soak` omit vertical replay, lose baseline, duplicate receipt or hide samples behind resets → zero unauthorized effects, lost receipts, duplicates or unexpected resets. Nine seeded shards meet same-tick errors, clean drain, history ceilings, exact final state and replay checkpoints. |
| **A8.3c** Native paired captures · L · Part of #2391 | a | `client/core/RuntimeScenarioConfig.{h,cpp}` `client/core/RuntimeScenarioHarness.h` `client/core/ScenarioRunnerImpl.h` `client/core/ScenarioRunnerDrive.cpp` `client/core/ScenarioRunnerCapture.cpp` `client/core/scenarios/SkinnedMeshTestAssets.cpp` `client/core/scenarios/SkinnedMeshVisualSmoke.cpp` `+test/rendering/BodyCapture_test.cpp` | T | 0 | Render, Host | `BodyAQualification.Views` hide local body, offset tracked socket or duplicate a contact → generated eye/observer frame pairs have ≤2 px projected error, one contact and ≤2 cm stance drift/ground error over two strides sampled four times per tick. Retain separate reviewer verdict for appearance. |
| **A8.3d** Completeness gate · S · Fixes #2391 | b, c | `+tools/ci/check_body_a_evidence.py` `+tools/ci/test_body_a_evidence.py` | U | 0 | Build | `BodyAQualification.Evidence` delete a cell, submit empty or stale image, non-finite count, wrong pin or unreviewed pair → exactly the expected matrix and verified metadata, two independent repeat digests, first failure located, native approval required. Register Python negative controls with CTest as `BodyAQualification.Evidence`. Verify evidence separately from generating captures. |

* **Course.** Use slopes, stairs, platform, waterline, ledge, low roof, wall,
  10 mm obstacle, intermediate rotating socket and opposing bodies. Test each
  limit and first out-of-range sample. Zero crossings, ≤2 mm penetration and
  ≤2 mm peak drift over 120 supported idle ticks, renewed progress within two
  eligible ticks. Require stable contacts and post-reopen checkpoints. Record
  count maxima against every applicable [budget](@ref body-counts), including
  32 detailed rigs with owner, four layers, eight IK chains and four passes.
* **Soak.** Add the soak to `world_open_refusal_test` using the mode linked
  in A7.2b. Pair `RunReplicate` and `ServerWorldRunner` with
  four simulated clients. Register separate cases by seed 17, 41, 97 crossed with
  `NetworkConditions` (delay, jitter, loss one in N) and lead
  `(0,0,0)/0`, `(2,1,20)/3`, `(5,2,10)/7`. Keep queued frames when changing
  conditions for drain. Include retries, reordering, moving support, combat,
  late join and epoch swap. Run 3600 committed ticks per cell including the
  final 30 neutral clean ticks (Q7). Sample pre-correction 3D error for **every**
  complete owner baseline aligned by intended tick. Static clean ≤1 mm,
  impaired nearest-rank p99 ≤0.50 m and max ≤2 m. No pending corrections
  after drain. Audit expected resets, receipts, effects and history separately.
* **Views.** Extend `ParseRuntimeScenarioConfig`, `driveSkinnedMeshVisual`,
  `captureSkinnedMeshVisual`, `WriteSkinnedTestAssets`,
  `SpawnSkinnedMeshVisualEntity`, `ApplySkinnedMeshVisualCamera`,
  `AnalyzeSkinnedMeshCaptures` and `WriteSkinnedMeshVisualAnalysis`. Use
  `luminumbra_client_qa_app` with `--scenario skinned_mesh_visual_smoke`
  and a body-specific option, always `--hidden-window --no-audio`.
  Pin simulation tick and resolution. Capture stance, peek, ADS, carry, wall
  stop, traversal, planted feet, LOD, swim, reactions, knockdown proxy and
  recovery. Include frame IDs, camera, driver, overlays, all input pins and
  review against approved references. Verify unobstructed eye, hands, body,
  shadow, continuity and no extra limbs. B owns flight, seats and physical
  get-ups. Generated-only must pass without a producer download.

  `--body-views` draws all twelve views from generated meshes and writes
  `body-views/captures.json`, or exits 2 if any view is missing:

  ```text
  luminumbra_client_qa_app --scenario skinned_mesh_visual_smoke --body-views --auto-create-world --auto-enter-world --timed-run 60 --no-audio --no-ui --no-menu-backdrop --hidden-window --resolution 1280x720 --runtime-artifact-dir <fresh-output>
  python3 tools/qualify/body_views.py <fresh-output> --commit <sha> --producer <name>
  ```

  The second command writes PNG files and evidence views with an empty review.
  ADS and carry are poses held by the stage, because the shipped profile has no
  aim or carry module yet. Traversal shows a 300 mm step for the same reason,
  and the swim view draws no water surface.

## Revision decisions {#body-a-revisions}

| Landing | Compatibility action |
| --- | --- |
| A1.1–A7.4 fixtures | Pin new schemas, module versions and digests separately. I never selects compiled live rules. No save bump for client settings, presentation, kit companions or isolated simulation. Leave `common/animation/SkinnedMeshFormat.h` constants, closed kit v1 and `LumHostApi` layout unchanged. |
| A7.1 W | Allocate a distinct body version and tags across setup, command, snapshot, delta and result in `ReplicationProtocol.h`. Preserve `kReplProtocolVersion` 1 and `kLockstepProtocolVersion` 4 on existing paths. Bind the negotiated body identity before spawn. |
| A7.3 R | Freeze `kLrec1Version` through `kLrec1WeatherElidedVersion` (3–8). Take next unused complete/suffix pair (9/10 if free). Advance `AuthorityBootDescriptor::kVersion` from 1 for the new layout, recompute `kMaxEncodedBytes`, retain v1's 25 gate/46 parameter slots and old bounds explicitly. Its codec lives in `ReplayStream.cpp`. |
| A8.1 S | Take next unused controller scalar (2 if free, precision bit 16). Update both validators and `ControllerSchema`. `PhysicsSystem.cpp` rigid `kOwnerVersion` 2 is independent from the **controller** `kOwnerVersion` 1 in `PhysicsOwnerState.cpp`. Keep `Persistence::OwnerContinuation::version` 2 under Q6. If outer layout changes, take its own next version with `ValidContinuationExtension`, `ValidOwnerContinuation`, `EncodeOwnerContinuation` and `DecodeOwnerContinuation` together, plus v1/v2 fixtures. |
| A8.2 A | Re-read the landing base. Assign next free `SimulationIdentityValues::kAuthorityRulesRevision` once for live membership/solver activation. Cover `EffectiveAuthorityRulesRevision`'s nonregional branch too (Q5). `ComputeIdentityForRevision` binds resolved body policy, rig, physical, item and module pins to admission, save, replay and baselines. Preserve disabled projections except reviewed identity changes. Refresh independent regional and nonregional vectors in the listed tests. |
| Untouched | `common/persistence/WorldSaveService.h` (`kContainerVersion` 2, `kIndexedMetadataVersion` 3, `kTerrainGenerationRevision` 1), chunk data, rigid layout, `common/ai/CreaturePersistence.h` (`kCreatureSchema` and Controller stamp) and ecology domain. Revisit creature activation in B only. |

## Concurrent work and ownership {#body-a-overlap}

Read-only survey on December 15, 2026. Examined `git log origin/devel..origin/feat/creatures-tiers-c --stat` and equivalent ranges
with expanded filenames on **186** remote tips outside devel with December
committer dates. These are overlap signals, including stacked and possibly
squash-landed work. Git history alone cannot establish open PR status. Check
the actual landing base and refresh the matching tests. Names below include
representative tops of stacks. Do not cherry-pick any of these lanes as a
prerequisite.

| Risk | Evidence and coordination |
| --- | --- |
| Physics | `origin/feat/creatures-tiers-c` (`96e399cb4d`) changes `common/systems/PhysicsSystem.{h,cpp}`, adds a creatures span to preparation and separate `create_creature_avatar` / `step_creature_avatar` handles. Also edits `common/ai/CreatureBrainSystem.h`, `common/world/CreatureRegions.cpp` and `GameSession.{h,cpp}`. Reconcile A3.1 overloads, budget and tier ownership first. Preserve its separate handles if present. Retest A3.3 mixed steps and A8.1 restore. |
| Prop | `origin/feat/prop-kit-v2-spec` (`27c1d913d1`) is **docs only**. Read its `docs/plans/prop-kit-v2-tasks.md` M1, `PropIslandContinuation`. M1 plans group reservations, compounds, sleep/warm start and a new 129/1024-owner rigid codec in the same wrapper, session and server harness. M2 drives, M3 fracture and M4 carve can invalidate support. A owns the sampled view, character casts and controller payload. M owns island state. Share stable geometry IDs and next-step impulse ordering. Agree one custody transfer with S1. No M1 prerequisite or raised 128-body legacy restore bound. |
| Session | `origin/slice/629-s8-perception-instinct` (`6d4c906b6f`) reorders ties in `InstinctLocomotionSystem.cpp` by stable identity. Preserve that key at the A4.3 handoff. `origin/feat/creatures-coarse-b` (`d129db4dd9`) moves tick branches. `origin/feat/distant-sim-140-b1-n4` (`70aec308ed`, `9e78aecd03`) edits `GameSession.{h,cpp}` save, hashes and adoption. `origin/feat/plant-v2-n7`, `origin/feat/active-regions-471-n6`, `origin/fix/foliage-completion-834`, `origin/feat/far-overlay-132` and `origin/int/far-mdi-1415` also touch the session or its headless tests. Re-locate the survival/mating seam and recheck rollback after each landing. Leave the parallel world generation and Atlas preset files alone. |
| Identity | `origin/fix/storm-drift-1582`, `origin/fix/water-cursor-authority-533`, `origin/feat/distant-sim-140-b1-n1`, plant and active-region stacks edit `common/core/SystemConfig.h`, `test/common/SystemConfig_test.cpp`, `test/common/SimulationIdentityContract_test.cpp`, `test/common/ReplayStream_test.cpp` and `test/tools/test_system_config_identity.py`. Coordinate revision allocation at landing. Never copy a branch's numeric pin. |
| Net | `origin/slice/629-s12-shipping-creation` (`05030c0988`) edits identity allocation in `server/modes/Replicate.cpp`. Recheck NPC keys in A7.2, A8.2 and A8.3. Water cursor (`0666ba393a`) touches `common/net/LockstepSession.cpp` and `GameSession.cpp`. Protect region scheduling and cursor comparisons on A7.3. Recheck v1 and lockstep coexistence after replay changes. |
| Host | `origin/feat/residency-route-2228` and `origin/fix/save-crash-bugs-v034` (`a48a5e6c17`) touch `server/ServerWorldRunner.cpp`, including refused-boot cleanup. `origin/feat/anomaly-sweep-followups-2432`, `origin/feat/native-qual-2227-n5`, `origin/feat/traversal-soak-1422` and `origin/int/far-ladder-stack` edit `client/main_client.cpp`. Preserve early argument scan, lifetime and exit order. |
| Input | `origin/feat/perf-1169-n5` edits `client/app/DebugOverlays.cpp` and `tools/ci/tidy_suppression_baseline.json`. Shrink the retired entry against the latest file. `origin/int/far-mdi-1415` also changes `test/client/client_policy_test.cpp`. The parallel UI/container lane owns `client/ui/`, `client/debug/` and RmlUi documents. Use `client/app/` adapters and existing widget service. Coordinate callback, binding and widget lifetime changes before A4.1, A7.4 and A8.2. |
| Kit | `origin/feat/canopy-2249-n3`, `origin/feat/ground-cover-2248-n3`, `origin/feat/biomass-visuals-2250` and `origin/feat/part-acoustics-2247` change `client/app/WorldContentKit.{h,cpp}`. Keep companion admission adjacent. Coordinate producer pins with `origin/feat/parts-library-2370`. |
| SDK | `origin/fix/1973-python-hang-guards-a` and `origin/fix/2037-1570-startup-root-and-version-scan` touch `test/sdk/test_installed_sdk.py`. Preserve current subprocess guards and root discovery when extending `PUBLIC_HEADERS`. |
| Render | `origin/perf/v033-lever-timing` touches `RuntimeScenarioConfig.{h,cpp}`, `ScenarioRunnerImpl.h` and `ScenarioRunnerCapture.cpp`. Preserve options and capture routing in A8.3. Canopy and `origin/int/far-mdi-1415` touch `GBufferPass.cpp` and `ScenarioRunnerDrive.cpp`. The far stack and `origin/feat/rhi-step9-n7` touch `ShadowPass.cpp`. RHI also changes `tools/ci/test_engine_game_boundary.py`. Coordinate caster interfaces, draw ownership and capture hooks. |
| Build | Shared source/test manifests, including creature, renderer and region stacks. `origin/fix/ratchet-stale-selection` changes strict review selection. Rerun the shipping checker after combining manifests. Use a separate review file per PR. |

### Same-wave edits {#body-a-wave-ownership}

Each batch registers only files it actually supplies. The first owner below
coordinates the named manifest and checks the combined list. Others append
only their own entries in the stated order. Do not add speculative sources.
No same-wave production translation unit needs two owners.

| Wave | Shared writes, owner and resolution |
| --- | --- |
| 1 | A1.1 coordinates `common/sources.cmake` at Core and `test/CMakeLists.txt` by `SimulationClock_test.cpp`. A2.1 uses the Animation block only and owns `tools/CMakeLists.txt`. A3.1 registers beside `SimulationTerrain_test.cpp`. Land ledger first, then either sibling. No other shared files. |
| 2 | A1.2 coordinates C then A2.2, A2.3, A3.2. A2.3 owns L then A4.1. A1.2 coordinates T then A2.2, A2.3, A3.2, A4.1 by target. K belongs to A1.2 and U to A2.3. A2.2 owns `AnimationRuntime`. A2.3 reads pose interfaces from the base. |
| 3 | A3.3 owns C and T first, A7.1 adds net entries. Only A3.3 edits the hosts. |
| 4 | C and T in A4.2, A4.3, A7.2 order. L in A4.2, A7.2 order. A4.3 alone edits `GameSession.cpp`. A7.2 owns `Replicate.cpp`. |
| 5 | C and T in A5.1, A5.2, A6.1, A7.3 order. Only A7.3 edits runner, replay and projections. |
| 6 | C and T in A6.2, A6.3, A7.4 order. L in A6.3, A7.4 order. A6.2 owns `BodyView.cpp`, A6.3 owns feedback and A7.4 owns `main_client.cpp`. |
| 7–9 | Single batch in each wave. A8.1 owns save seams, A8.2 the sequential host stack, A8.3 the evidence harness. No concurrent sibling edits. |

## Owner questions and spec defects {#body-a-rulings}

The [recorded decisions](@ref body-owner-choices) already select Balanced,
Directional, present-tick contacts, refusal of incompatible exact saves and
immediate safe AI takeover on mounted disconnect. The issue plan's request
to resolve these is stale. Keep them fixed. The following are proposals
for gaps in the contracts, pending owner review.

**Owner decisions, 2026-12-15.** The owner accepted all eight proposed
rulings below (Q1–Q8) as written. The first three batches (A1.1, A2.1, A3.1) start now,
ahead of v0.3.3. Session integration, the revision bump and the cutover
keep their existing gates.

| Question | Proposed ruling and affected work |
| --- | --- |
| Q1. How are edge payloads, command capacity and rollover encoded? | A1.1/A7.1 use explicit u8 namespace and verb/sector tags, i16 axes excluding −32768, i16 look deltas clamped to ±30° per tick and bounded optional target/seat fields. Encode tick, command and edge identity separately. Reject excess by byte **or** edge cap with explicit disposition. Renew epoch before sequence reuse. Apply 256 bytes per logical command, bound the three-record envelope separately. |
| Q2. Which generation supplies collision and fields in each host mode? | A3.1/A3.3 reserve anchors and edit identity before the step, then freeze post-rigid supports and last published fields at Read. Use the same canonical grid provider in nonregional body sessions with explicit solids supplied by the game. Block unknown geometry and refuse missing mandatory providers. The current successful no-op outside durable regions supplies no collision contract. |
| Q3. What pins full source names after LMS2 import? | A2.1 verifies full strings and source-node paths during import, writes their digest and the expanded LMS2 projection pin in the companion. Validate both on reimport. Runtime checks the projection and trusted companion. LMS2 alone stores only hashes. |
| Q4. Which reference profile values fill unlisted actions and effects? | A4.2–A6.3 inherit Balanced traversal where a preset has no override, preserve all explicit restrictions, leave 351–359 mm outside automatic step/vault, and use explicit generated game tables for unspecified curves, dimensions, costs, limits and recovery. Approve those values and independent vectors before live selection. Keep A's recovery proxy separate from B's powered get-up. |
| Q5. Which hosts opt in and which identities change? | A8.2 selects the shared path for all participating local, server and transient NPC bodies, including nonregional hosts. Bind the next reviewed rules revision in both modes for participating sessions and retain old disabled projections. Confirm body negotiation versus v1-only peers. Propose explicit refusal on a body session with no downgrade, keep v1 for compatibility fixtures. |
| Q6. Can exact A saves fit the current envelope? | Use the existing player and avatar scalar slots with typed IDs and bounded links. Refuse an unrepresentable shared group, never silently demote to spawn. If an independently durable shared record is required, approve an outer version before A8.1. Preserve durable creature refusal through A. |
| Q7. How should the soak count and memory be interpreted? | A7.2/A8.3 count the 30 clean drain ticks inside 3600. Share adjacent post/pre boundaries or account separately for the oldest pre-state. The cited 512 KiB covers 128 × 4 KiB once. It cannot hold 128 independent pairs at that size. Report actual state, input, proxy and event storage separately. |
| Q8. Who closes #114 and approves the paired native views? | Attach slope/idle evidence from A3.2 and A8.3, leave #114 open for owner review and name an independent native reviewer and pinned references before qualification. |

**Source corrections for coders.** The design quotes rules 17. This base
has regional 18 and nonregional 17. `AuthorityBootDescriptor.cpp` does not
exist here. The codec is in `common/replay/ReplayStream.cpp`. The save
inventory omits `common/world/PhysicsOwnerState.cpp` and the outer reader's
fixed offsets. `GamepadGate` is a type in `GamepadInput.h`, while
`MakeGamepadGate` lives in `GamepadGate.h`. There is no existing common
stance system or production client prediction host to extend. The current
local toggle is `PlayerController::UpdateWalking` plus `PhysicsSystem::set_player_crouched`.
The endpoint predictor covers XZ, and `client/core/scenarios/NetworkedSessionDriver.cpp`
is a lockstep harness. Preserve that harness and add the explicit body host.
