# Body controller implementation lanes

This is a proposed issue backlog for the [Astra design](body-controller.md).
All issues are **planned**. Start A only after **v0.3.3 has shipped and
the owner has approved the specification**. Resolve the
[owner choices](@ref body-owner-choices) in review. Start B after A exits.
These are scheduling dependencies, without a new release allocation.
Neither milestone depends on release of producer assets.

## How to use the plan {#body-plan-use}

For milestone A, assign one coder per [Opus batch](@ref body-a-batches).
Start with the [three contract briefs](@ref body-a-contracts) and use the
[owner questions](@ref body-a-rulings) to resolve gaps before activation.

The dependency waves below give the earliest start for each issue. Each
lane owns one subject across waves. Read the numbered issue dependencies
as cumulative, including the entry gate. A review or fixture alone cannot
activate live authority. Develop in isolated fixtures until session,
persistence and compatibility work can land together. A change of compiled
authority requires the scoped revision at the landing that enables it.

| Milestone | Dependency wave | Issues that can start together |
| --- | --- | --- |
| A, 8 lanes | Contracts | A1.1, A2.1, A3.1 |
| A | Primitives | A1.2, A2.2, A2.3, A3.2, A4.1 |
| A | Fixed motion | A3.3, A7.1 |
| A | Biped | A4.2, A4.3, A7.2 |
| A | Actions | A5.1, A5.2, A6.1, A7.3 |
| A | Handling and authoring | A6.2, A6.3, A7.4 |
| A | Continuation and integration | A8.1 |
| A | Replacement | A8.2 |
| A | Qualification | A8.3 |
| B, 7 lanes | Creature contracts | B1.1, B2.1, B3.1, B4.1, B5.1 |
| B | Runtime and transfer | B1.2, B2.2, B3.2, B4.2, B5.2 |
| B | Control | B6.1 |
| B | Seats | B6.2 |
| B | Coupled simulation | B6.3, B7.1 |
| B | Activation | B7.2 |
| B | Qualification | B7.3 |

**Evidence rules.** Every issue adds the named deterministic detector,
with the red case reproduced against the old path wherever it exists.
For new facilities first run the stated broken fixture or mutation through
the detector. Require its specific failure, fix the input or implementation,
rerun the identical detector and retain the negative case. Record seed,
effective identities, nonzero sample counts, first divergence and independent
repeat digests. Missing dependencies, empty runs and changed expectations
cannot count as red or green. Apply the [count budgets](@ref body-counts)
and [four proofs](@ref body-proofs) throughout. Preserve existing tests and
timeouts. Native images need separate visual review using `--hidden-window`.
All timing, profiling and comparative A/B evidence stays in milestone 7,
v0.8.0. The trace tooling below supplies reproducible input and correctness
checks only.

Paths use the [engine evidence abbreviations](@ref body-engine-evidence).
`common/body/` and the detector names below are proposed. File areas
describe ownership. Integration issues own the final shared host edits.
Generated proxy rigs, shapes and clips must suffice for all gates. Keep
the producer licence decision and optional production asset admission
separate.

## Body controller A · milestone 16

### A1 Intent, profiles and trusted features

#### A1.1 Define the fixed-tick body state and command ledger

- **Depends on** A entry gate.
- **Scope** Specify typed identities, generations, state encoding, tick sealing, command gaps, held axes, ordered edges, per-channel queues, cancellation, expiry and receipts. Supply a pure single-step test host and a legacy frame adapter.
- **Areas** `common/body/` intent and state codecs, `common/core/SimulationClock.h` boundary, `client/player/PlayerController.h` fixture adapter, `test/common/`.
- **Detector** `BodyIntentLedger` compares canonical bytes and terminal receipts per event.
- **Red** Collapse a press and release in one poll, advance a refused tick or remove one edge at capacity.
- **Green** Identical tick inputs survive zero to four host ticks, retries and duplicates. Each edge gets one terminal result, including expiry or overflow. Invalid ranges and trailing bytes refuse without mutation.

#### A1.2 Compile profiles and expose the feature API

- **Depends on** A1.1, A2.1.
- **Scope** Implement the [feature contract](@ref body-features), immutable profile resolution, dependency ordering, state slices, authority digest, server restrictions and optional trusted-native registration through a C adapter.
- **Areas** `common/body/` profile compiler and module registry, `common/mods/NativePluginLoader.*`, `include/luminumbra/abi/`, public C++ headers, `test/mods/` and `test/sdk/`.
- **Detector** `BodyFeatureAdmission` compares module order, effective capabilities, digest and bounded state round trips.
- **Red** Inject a dependency cycle, two exclusive writers, an untrusted binary, an absent required role or a client attempt to restore forbidden slide.
- **Green** Reordered equivalent JSON yields identical bytes. Invalid profiles refuse before activation. A trusted module and built-in equivalent produce the same trace. Disabled features spend zero queries. Native teardown leaves no callback.

### A2 Semantic rigs and animation prerequisites

#### A2.1 Compile role maps and independent physical geometry

- **Depends on** A entry gate.
- **Scope** Implement the [semantic map](@ref body-rig), virtual frames, capability extraction, authority and visual digests, expanded ancestor validation and independent fixture generator. Prepare all four synthetic skeleton topologies.
- **Areas** `common/animation/SkinnedMeshFormat.h` readers, new rig companion loader, `tools/asset_processor.cpp`, `tools/blender/validate_glb.py`, `test/authoring/`.
- **Detector** `RigRoleReadback` compares reimported rest frames, sockets, roles, shapes and capabilities.
- **Red** Swap left and right bindings, remove an ancestor, stale the skeleton digest, collide hashes, submit 129 producer joints or 257 engine joints.
- **Green** Renamed equivalent rigs with updated maps yield identical authority geometry. Producer 128 and engine 256 boundaries pass. Invalid inputs retain the last complete generation. Legacy LMS2 and both LANM versions round-trip unchanged.

#### A2.2 Add masked layers, additive pose, retargeting and IK

- **Depends on** A2.1.
- **Scope** Provide ordered masks, bind-relative additive transforms, role retargeting, analytic two-link and bounded long-chain IK, support-local planting and a procedural biped gait.
- **Areas** `common/animation/AnimationRuntime.*`, rig pose and constraint evaluators, `common/animation/MorphMesh.*` separation tests, `test/common/`.
- **Detector** `BodyPoseConstraints` records role transforms, plant drift, contact ordinals and legacy pose checksums.
- **Red** Let a hand mask rotate a planted foot, invert a pole, inject a duplicate contact or alter the legacy nlerp path.
- **Green** Unmasked joints remain unchanged. Different limb lengths reach equivalent goals within 2 cm or clamp explicitly. Two strides pass the stance bounds, including without clips. Legacy and static morph checksums remain stable.

#### A2.3 Bake root paths, warp targets and remap bone LOD

- **Depends on** A2.1, A1.1.
- **Scope** Extract root translation/yaw across loop seams, provide procedural path equivalents, validate warp limits, strip consumed root deltas and compile protected ancestor palettes. Stage immutable kit companions with optional biped core clips.
- **Areas** `tools/asset_processor.cpp`, `common/animation/` path and palette utilities, `client/app/WorldContentKit.cpp` boundary, `test/authoring/` and `test/rendering/`.
- **Detector** `BodyRootPathAndLod` compares accumulated path, root residual, normalized weights and critical attachment transforms.
- **Red** Apply the same root delta twice, drop an eye ancestor, shift a grip or require a producer GLB to run a fixture.
- **Green** A loop, missing clip and procedural fallback agree on authority. A clipped path cannot repay lost motion. Near/mid/far keep required attachments and fit count budgets. Closed kit v1 stays readable.

### A3 Common motion and collision

#### A3.1 Freeze collision and medium inputs at the preparation barrier

- **Depends on** A entry gate.
- **Scope** Expose tick-tagged terrain, obstacle, support, flow and wind queries behind engine types. Map geometry to stable IDs, retain full coverage and partial wait results, and instrument owner and column counts.
- **Areas** `common/systems/PhysicsSystem.*`, `WaterSystem.h` and `WindFieldSystem.h` query adapters, `common/world/GameSession.cpp` preparation boundary, `test/physics/`.
- **Detector** `BodyCollisionAdmission` records sorted geometry samples, owner visits, generations and retry counts.
- **Red** Integrate an uncovered owner, accept a stale edit, consume a tick on global refusal or discard an overhanging solid.
- **Green** Refusal leaves tick and inputs intact. An uncovered owner waits while covered owners advance. Permuted registration preserves contact IDs. Saturation respects 64 owners, 128 columns and terrain headroom.

#### A3.2 Resolve multi-shape movement and continuous contacts

- **Depends on** A1.1, A2.1, A3.1.
- **Scope** Implement integer integration with remainders, shape casts for translation and rotation, support-relative stepping, sliding, slopes, posture clearance, dynamic pair order and safe refusal on excess work.
- **Areas** `common/body/` solver, `common/systems/PhysicsSystem.*` geometry adapter, `common/world/TerrainCollision.h` query contract, `test/physics/`.
- **Detector** `BodySweepCourse` checks time of impact, penetration, idle drift, forward progress and exact accepted path.
- **Red** Disable a secondary volume or angular cast, reverse pair order at a tie or let a step clear a low roof.
- **Green** Walkable and forbidden slope/step boundaries, a moving platform, thin wall, rotating corner and blocked stance pass the conformance thresholds. Overflow stops safely with an explicit diagnostic.

#### A3.3 Join the fixed-tick stages in an isolated session

- **Depends on** A1.2, A2.2, A2.3, A3.2.
- **Scope** Assemble read, decide, propose, sweep, pose, settle and publish stages. Preserve existing scheduling for unrelated actors. Test integrated and outer-host ownership with no production switch.
- **Areas** `common/body/` scheduler, `common/world/GameSession.cpp` tick seams, `server/ServerWorldRunner.cpp` host seam, `test/common/` and `test/simulation/`.
- **Detector** `BodyTickOwnership` hashes ordered stage visits and published state by stable body ID.
- **Red** Run both legacy and body updates, sample pose twice, skip a no-creature tick or apply an impulse in the wrong step.
- **Green** One rigid step and one motion writer per eligible owner across host modes, empty and mixed rosters. Retry, storage permutation and catch-up match single-tick reference traces. Participation off preserves old outputs.

### A4 Manual control, feel and biped AI

#### A4.1 Capture equivalent keyboard, mouse and controller intent

- **Depends on** A1.1.
- **Scope** Bind all verbs and explicit modifiers, analog lean and pace, stance trim, free-look and ordered edge feedback. Retain gate revisions, neutralization and non-body commands.
- **Areas** `client/player/InputActions.h`, `client/input/GamepadInput.*`, client input router and binding adapters, `test/client/`.
- **Detector** `BodyDeviceParity` compares canonical traces at matching deflections and checks action reachability for each device.
- **Red** Drop a rapid tap, normalize half pace to full speed, leak a trigger through UI capture or fire on a lean chord.
- **Green** Both devices reach every manual action, including directional changes. Analog intermediate values survive encoding. Focus change, dismissal, disconnect and rebind release controls without replaying blocked actions.

#### A4.2 Tune mass, stance and the full-body camera

- **Depends on** A3.3, A4.1.
- **Scope** Implement [preset curves](@ref body-feel), turn inertia, gear load, stamina, fatigue and injury, fine posture, lean and head look. Attach first person to the evaluated eye and gate third person on policy.
- **Areas** `common/body/` motion modules, `client/player/` view adapter, `client/rendering/Camera.h`, `test/client/` and `test/physics/`.
- **Detector** `BipedFeelOracle` compares integer velocity, travel, turn, stance, resource and eye samples per tick for all presets.
- **Red** Delay the first response, change one brake knot, move the eye through cover or accept forbidden third person.
- **Green** Every target and transition matches the independent oracle. A 40 kg load, limp, fatigue and blocked stand change only expected outputs. Owner eye and observer body agree at the mapped frame.

#### A4.3 Drive a humanoid NPC with the same stream

- **Depends on** A3.3, A4.1.
- **Scope** Adapt planner, perception, utility, flock and steering results to a single intent source. Suppress direct position and stamina writes. Filter traversal links by capability and invalidate paths on policy or injury changes.
- **Areas** `common/ai/CreatureBrainSystem.h`, `InstinctLocomotionSystem.cpp`, `SteeringConsumer.h`, `AStarGrid.h`, body navigation adapter, `test/ai/`.
- **Detector** `BodySourceEquivalence` compares identical human and NPC commands on the same fixture excluding source identity.
- **Red** Keep direct XZ integration or double resource drain, or plan a jump after capability removal.
- **Green** State, contact and cost digests agree across sources. A blocked link triggers replanning. AI never writes an unearned traversal or hit, and only the server runs live planning.

### A5 Traversal and medium changes

#### A5.1 Resolve jumps, vaults, mantles, climbing and ladders

- **Depends on** A4.2, A4.3.
- **Scope** Implement approach and landing queries, manual action selection, swept path warping, ladders, moving targets, explicit release and safe abort to fall.
- **Areas** `common/body/` traversal modules, `common/animation/` root proposals, physics and navigation queries, `test/physics/` and `test/ai/`.
- **Detector** `TraversalClearanceTrace` compares admitted target, shape path, costs, support and cancel tick.
- **Red** Remove a far landing, invalidate a target mid-action, pass a blocked ladder exit or charge a jump with a vault.
- **Green** Each valid obstacle is traversed once, including both limit heights. Unsupported paths refuse or fall safely. Last legal cancel and first committed tick agree for player and NPC. A vault spends exactly eight points.

#### A5.2 Implement sliding, dives, surface water and falls

- **Depends on** A4.2, A4.3.
- **Scope** Add momentum and rearm limits, directional dive and dolphin-dive, wade/swim hysteresis, current-relative drag, airborne steering, stumble and downed recovery proxy.
- **Areas** `common/body/` actions and Buoyancy, water query adapter, `common/animation/` procedural poses, `test/simulation/`.
- **Detector** `TraversalMediumTimeline` checks action and medium transitions, velocity, landing severity and duplicate debits.
- **Red** Retrigger a held slide, chatter on a water threshold, apply gravity twice or lose a buffered press on impact.
- **Green** Uphill/downhill, reverse dive, blocked landing, shore oscillation and impact thresholds match the specification. Milsim refuses restricted actions. A downed proxy retains a recoverable pose for B.

### A6 Items, ranged handling and melee

#### A6.1 Bind weighted items to grips and resolve custody

- **Depends on** A4.2, A4.3.
- **Scope** Add role-local held collision, two-hand constraints, shield coverage, throw charge and release, carry of props and downed bodies, exclusive pickup and safe drop.
- **Areas** `common/body/` hands, attachments and claims, `common/systems/PhysicsSystem.*` casts, `common/animation/` socket IK, `test/physics/`.
- **Detector** `HeldObjectCustody` counts owners, motion contributions, swept clearance and release events by ID.
- **Red** Duplicate simultaneous grabs, cross a wall with a held object, double inherited speed or drop a body into occupied space.
- **Green** One stable claim wins, the loser receives a reason, heavy loads change pace, shield shapes cover only intersecting paths and every accepted release transfers once. Replay retains the same owner graph.

#### A6.2 Add aim transitions, recoil, sway and server assistance policy

- **Depends on** A6.1.
- **Scope** Implement handling stats, ADS reversal, arm lag, deterministic sway, recoil, obstruction and server-controlled opt-in AimAssist. Share role-derived aim with AI and all camera modes.
- **Areas** `common/body/` ADS and AimAssist modules, item profile compiler, client camera and presentation adapters, `test/client/` and `test/common/`.
- **Detector** `BodyAimTrace` compares authoritative direction, sight alignment, transition fractions, recoil sequence and assist query count.
- **Red** Use a third-person camera origin, accept assistance behind cover, reset a reversing transition or apply a kick twice.
- **Green** A six-tick raise and four-tick lower reverse continuously. Identical seeds reproduce aim. Opt-out or policy denial yields zero assistance queries. Occlusion blocks invalid effects on both adapters.

#### A6.3 Implement one melee machine and continuous role contacts

- **Depends on** A6.1, A5.1, A5.2.
- **Scope** Implement [all three schemes](@ref body-handling), phase and defense windows, feint, morph, drag, accel, chains, riposte, master strike, swept region contacts, momentum, wall and shield response, injury, hit-stop and flinch.
- **Areas** `common/body/` melee clock and contact resolver, gameplay pose queries, game effect interface, presentation event adapter, `test/physics/` and `test/common/`.
- **Detector** `MeleePhaseAndContactOracle` compares per-tick phase, accepted edges, ordered contacts, role, damage class, recoil and hit ledger.
- **Red** Move a window by one tick, use endpoint-only traces, count turning twice, resolve through terrain or repeat a hit during hit-stop.
- **Green** Every preset/scheme combination matches the oracle. A moving target and thin wall exercise all release subintervals. Edge, blunt and tip tables, footwork, charge, shield, tie, glance and stop produce distinct expected outcomes. Confirmed reactions change the next legal move once.

### A7 Replay, networking and tuning

#### A7.1 Version admission, commands, snapshots and receipts

- **Depends on** A1.2, A4.1.
- **Scope** Negotiate profile identity, command lead and epochs. Separate the new handshake and body message tags from the legacy length-based dispatch. Add lossless owner baselines, remote records, command redundancy, gap handling, ordered reliable results and delta equality. Keep legacy decoders isolated.
- **Areas** `common/net/ReplicationAdmission.*`, `LockstepSession.h`, `ReplicationProtocol.*`, `ReplicationDelta.h`, `ReplicationEndpoint.*`, `GnsTransport.cpp` and `NetSocketsTransport.cpp` delivery seam, `test/net/`.
- **Detector** `BodyWireRoundTrip` verifies canonical byte vectors, recipient membership, transport class, acknowledgements and decoded limits.
- **Red** Misroute a variable-length command as Hello, advance acknowledgement before commit, drop a tap with a newest-only receiver, apply a stale generation or admit a changed digest.
- **Green** A 19-byte legacy command and new body messages dispatch correctly. Shuffled and duplicated messages preserve one final reply per edge. Version, identity and size failures leave state untouched. Missing baselines request replacement. Reliable and unreliable frames use their declared paths.

#### A7.2 Predict, reconcile and interpolate the same body core

- **Depends on** A3.3, A7.1.
- **Scope** Replace XZ-only prediction in body sessions, keep a bounded input and proxy history, reconcile vertical and support motion, deduplicate provisional effects and interpolate remote poses.
- **Areas** `common/net/ReplicationEndpoint.*`, `NetworkSim.h`, client prediction host, `server/modes/Replicate.cpp` and `test/net/`.
- **Detector** `BodyPredictionHistory` compares same-tick errors, restored fields, resimulated commands, history peaks and effect IDs.
- **Red** Omit vertical replay, reuse a changed platform generation or replay a provisional event twice.
- **Green** Static zero-loss motion agrees within 1 mm. An authoritative correction restores the full state. A missing proxy or history entry requests a fresh baseline. Remotes clamp across gaps and reset on relocation.

#### A7.3 Record and verify consumed body ticks

- **Depends on** A3.3, A4.2, A4.3, A7.1.
- **Scope** Version the replay boot and body input family, validate bounded records before boot, project canonical state into hashes, recompute AI and preserve region schedule checks. Share encoding with lockstep where enabled.
- **Areas** `common/replay/ReplayStream.*`, `common/world/AuthorityBootDescriptor.*`, `PlayerAvatar.*`, `common/net/LockstepSession.*`, `server/modes/Replay.cpp` and `server/ServerWorldRunner.cpp`.
- **Detector** `BodyReplayCheckpoints` compares ordered input sets, AI digests, entities, schedule, periodic and final checkpoints.
- **Red** Use the empty-only admission path, alter one guard edge, record a refused tick or play a suffix as a complete session.
- **Green** Two runs reproduce identical committed records and checkpoints. Changed inputs diverge at the expected boundary. Malformed and incompatible streams refuse. Existing empty-record and legacy version fixtures remain unchanged.

#### A7.4 Expose development tuning and deterministic trace playback

- **Depends on** A7.2, A7.3.
- **Scope** Provide the live effective-value panel, input recorder, trace replay, epoch activation, rejection diagnostics and restart requirements. Cover server override precedence and mismatched peers.
- **Areas** Client developer UI and debug adapters, `common/body/` profile manager, `common/replay/` trace codec, `test/client/` and `test/common/`.
- **Detector** `BodyProfileEpoch` checks trace identity, edge disposition and state at each declared activation tick.
- **Red** Mutate a profile mid-tick, change a committed action's duration, hot-swap a native module or ignore a peer refusal.
- **Green** Compatible edits publish together at the chosen tick. Incompatible changes preserve the old profile. Replaying a trace twice against each pinned preset yields that preset's own golden. Recording off changes no authority bytes.

### A8 Save boundary, replacement and qualification

#### A8.1 Version exact biped continuation and ordinary spawn admission

- **Depends on** A5.1, A5.2, A6.2, A6.3, A7.4.
- **Scope** Apply the [migration contract](@ref body-migration) to player and avatar state. Preserve standing-eye inversion, distinguish exact from anchor-only loads, validate complete continuations in scratch and include approved authority revisions in fixture identities.
- **Areas** `client/player/SaveAnchor.h`, `common/systems/PhysicsSystem.*` controller codec, `common/persistence/WorldPersistenceRoundtrip.cpp`, `common/world/GameSession.cpp`, `common/core/SystemConfig.*` and `test/persistence/`.
- **Detector** `PlayerBodyContinuation` compares uninterrupted versus reopened bodies at each committed action boundary, including allocator and journal state.
- **Red** Restore crouch from the live eye, omit a pending hit or support, silently downgrade a failed exact capture to a spawn anchor, confuse precision versions or load an over-limit record.
- **Green** Anchor-only saves preserve feet. Exact saves resume the same next tick through traversal, aim, carry and recovery. Rejected conversions leave source and live state intact. Unrelated rigid and terrain versions remain unchanged.

#### A8.2 Remove PlayerController and activate the common path

- **Depends on** A8.1.
- **Scope** Replace every live controller and direct wish shortcut, preserve non-body bindings, photo/codex, farming, noclip, profiling, camera, stream and save anchors. Activate scoped identities across client and server together.
- **Areas** `client/player/PlayerController.*` removal, `client/main_client.cpp`, client input callbacks and debug consumers, `common/world/GameSession.cpp`, `server/ServerWorldRunner.cpp`, server replication modes and host regression tests.
- **Detector** `BodyHostCutover` inventories retired production symbols and compares one-step, state and side-effect traces across hosts.
- **Red** Retain a singleton update, dispatch a captured shutter twice, bypass permission on noclip exit or suppress movement without a creature roster.
- **Green** No live old controller or second motion path remains. Walking, noclip, pad, local save, remote avatar and NPC scenarios use one admitted step. Headless operation has no client dependency. Disabled sessions preserve reviewed compatibility.

#### A8.3 Qualify biped behavior, prediction and appearance

- **Depends on** A8.2.
- **Scope** Run the four proofs for player and NPC, all preset/scheme combinations, rollback and count limits. Publish deterministic failure diagnostics and separately reviewed native eye/observer views.
- **Areas** `test/client/`, `test/physics/`, `test/net/`, `test/rendering/`, `client/core/scenarios/`, headless server scenarios and CI evidence checks.
- **Detector** `BodyAQualification` validates coverage, feel curves, conformance, prediction bounds, capture metadata and projected attachment coordinates.
- **Red** Remove a preset, inject a missed wall contact, duplicate a receipt, hide the first-person body or substitute an empty capture.
- **Green** All A rows of the four proofs pass with nonzero counts, valid seeded soaks, role overlays and reviewed native images. The generated-only fixture passes without producer assets. This closes A.

## Body controller B · milestone 17

### B1 Persistent creatures and simulation tiers

#### B1.1 Design and validate the creature continuation codec

- **Depends on** A8.3.
- **Scope** Add the [creature continuation](@ref body-migration) in a versioned, bounded scratch codec. Keep v1 Controller semantics and existing admission refusal until B activation. Resolve references only after all typed IDs are available.
- **Areas** `common/ai/CreaturePersistence.*`, `common/components/CreatureComponents.h`, `common/ai/EcologyHash.h`, `test/persistence/creature_persistence_test.cpp` and [creature format](../creature-entities.md).
- **Detector** `CreatureBodyCodec` checks canonical reprojection, byte and node budgets, reference resolution and refusal atomicity.
- **Red** Infer participation from velocity alone, remove LocomotionState with a true bit, exceed the v1 allowance or reference an absent parent.
- **Green** Legacy absent and empty stamps adopt false. Valid physical records round-trip with stable IDs and exact float bits. Unknown versions, duplicate IDs, invalid graphs and excessive totals fail before allocation or publication.

#### B1.2 Transfer full, coarse and suspended bodies without drift

- **Depends on** B1.1.
- **Scope** Implement the [tier contract](@ref body-creatures), due-window ownership, coarse profile motion, route certification, hysteresis, grouped reservations and promotion into an isolated controller pool.
- **Areas** `common/world/CreatureRegions.cpp`, `common/ai/CreatureTickAdmission.h`, `common/body/` tier adapter, regional scheduler and `test/ai/`.
- **Detector** `CreatureTierContinuity` counts visits and compares tier, integer pose, phase, energy, identity and ownership at every crossing.
- **Red** Integrate both tiers on a transfer, spend a frozen tick, cross an unverified segment or let a newborn inherit an old window.
- **Green** Repeat 100 promotion cycles with ≤1 mm conversion drift, no double step and exact retained velocity, resources and gait. Crowded horizons defer whole groups. Travel waits at frozen boundaries and resumes once after admission.

### B2 Quadrupeds and shared creature content

#### B2.1 Compile quadruped, fish and bird kit companions

- **Depends on** A8.3.
- **Scope** Extend synthetic examples with proportions, role masks, sockets, gait references, contact events, procedural fallbacks and optional producer readback for all creature plans.
- **Areas** `tools/asset_processor.cpp`, rig compiler, kit companion importer, `test/authoring/` and `test/fixtures/` generated assets.
- **Detector** `CreatureRigCapabilityMatrix` compares role sets, supported verbs, palette limits and compiled contact measurements.
- **Red** Require a biped hand on a fish, swap fore/hind labels, omit a required wing or make an optional production clip a boot dependency.
- **Green** All plans admit generated rigs with no producer release asset. Wrong required roles fail by name. Optional clips leave physical digests unchanged. Extreme proportions and ancestor counts satisfy the importer limits.

#### B2.2 Resolve four-foot support and gait transitions

- **Depends on** B2.1, B1.1.
- **Scope** Add quadruped fore/hind collision, stride groups, diagonal trot, turning envelope, procedural foot planting and injury feedback. Expose mount-ready sockets without requiring occupancy.
- **Areas** `common/body/` support and gait modules, `common/animation/` IK and retargeting, `common/ai/` navigation adapter, `test/physics/`.
- **Detector** `QuadrupedSupportCourse` measures paw drift, contact order, spine limits, support count and clearance.
- **Red** Run a capsule through a hind-body obstruction, duplicate a foot contact at gait change or ignore a leg injury.
- **Green** Slopes, ledges, banks and turns respect the full volume. Walk/trot contact schedules and limp meet the pose bounds for two strides. AI and injected human traces give matching results without authored clips.

### B3 Swimming and diving

#### B3.1 Generalize buoyancy and three-axis swim control

- **Depends on** A8.3.
- **Scope** Extend the A surface module with immersed volume, carried mass, flow-relative drag, trim, pitch, depth hold, manual ascent/descent and bottom/roof sweeps for any capable profile.
- **Areas** `common/body/` Buoyancy and Swim, `common/systems/WaterSystem.h` query adapter, body navigation links, `test/simulation/`.
- **Detector** `SwimDepthOracle` compares immersion, flow-relative speed, signed vertical intent, equilibrium and medium changes.
- **Red** Apply current twice, drop an ascent edge, let depth hold override manual input or tunnel into the bed.
- **Green** Still and moving water produce the predicted signed displacement. Hysteresis prevents repeated state flips. A submerged roof blocks ascent and a cleared route resumes motion within the conformance bound.

#### B3.2 Prove fish and diving player on the same solver

- **Depends on** B3.1, B2.1, B1.1.
- **Scope** Bind fish trunk, fins and tail, biped limb strokes and procedural oscillators. Enable vertical routes and grounded stranding. Preserve eye and pose phase across medium changes.
- **Areas** `common/animation/` swim pose, `common/body/` profile fixtures, `common/ai/` vertical steering, `test/ai/` and `test/rendering/`.
- **Detector** `SwimBodyEquivalence` checks shared module visits, relative velocities, fin/limb phase and surface crossing counts.
- **Red** Branch by player identity, let the fish swim on dry ground, reset the pose on dive or use a visual water surface for authority.
- **Green** Fish and diver obey their own speed and capability limits through a common course. AI and manual control can dive, hold and surface with identical input. Missing clips and LOD changes leave gameplay unchanged.

### B4 Flight and air navigation

#### B4.1 Add lift, drag, flap, bank and stall modules

- **Depends on** A8.3.
- **Scope** Add wind-relative motion, profile curves, takeoff clearance, flap effort, glide, controlled dive, bank cap, stall hysteresis and touchdown classification.
- **Areas** `common/body/` Lift and air controls, `common/systems/WindFieldSystem.h` and regional wind query adapters, `test/physics/`.
- **Detector** `FlightEnvelopeTrace` compares speed, height, effort, bank, stall duration, impact and swept clearance by tick.
- **Red** Double the wind contribution, gain energy from an unpowered climb or recover one tick before stall hysteresis permits.
- **Green** Dive trades altitude for speed within the cap. Glide spends no flap effort. Stall and recovery occur at the specified thresholds. A low roof rejects takeoff and collision prevents travel through a thin ledge.

#### B4.2 Bind bird roles, injury and landing routes

- **Depends on** B4.1, B2.1, B1.1.
- **Scope** Drive wing/tail phase, map per-bone injury to flight capability, add vertical clearance and landing choices and validate the eye frame on a possessable bird.
- **Areas** `common/body/` role health and effective capability, `common/animation/` flight gait, `common/ai/` route filters, `test/ai/`.
- **Detector** `BirdCapabilityTrace` compares wing contacts, route generation, lift state, touchdown and clip-free flap phase.
- **Red** Continue powered flight after a disabling wing hit, follow a stale route or hide an unsafe landing behind visual motion.
- **Green** The next movement decision removes lift and invalidates the route. AI and manual traces fall, recover when eligible or land under the same constraints. The bird controls and animates without hand-authored clips.

### B5 Powered animation and ragdoll

#### B5.1 Build bounded authoritative motor proxies

- **Depends on** A8.3.
- **Scope** Derive mass, joint frames, limits, self-filters and compact collision proxies from semantic roles. Add powered tracking, shoves, partial response, knockdown, death and deterministic rest detection.
- **Areas** `common/body/` reaction state, `common/systems/PhysicsSystem.*` proxy constraints, `common/animation/` gameplay landmarks, `test/physics/`.
- **Detector** `PoweredBodyProxy` compares ordered constraint visits, segment state, drive weights, joint limits and contact hashes.
- **Red** Use visual bones as authoritative input, exceed the proxy budget, leave a struck chain rigid or restore drive on death.
- **Green** A shove displaces and recovers the targeted chain, major impact enters passive motion and death remains terminal. Counts fit six segments and four passes. Varying client detail leaves the server trace identical.

#### B5.2 Blend detailed reactions and validate recovery

- **Depends on** B5.1, B2.1, B1.1.
- **Scope** Add detailed client motors, proxy correction and LOD fallback, grounded face-up/down get-up, obstruction cancellation, camera attachment and held or carried interactions.
- **Areas** Client pose presentation, `common/animation/` joint blending, `common/body/` recovery, `test/physics/` and `test/rendering/`.
- **Detector** `RagdollRecoveryCourse` measures proxy alignment, rest ticks, recovery branch, eye attachment, collision and terminal states.
- **Red** Get up through cover, restart from bind pose, recover a restrained body or let a visual impulse change authoritative pose.
- **Green** Both orientations wait for six stable ticks, blend over 24 ticks and safely abort on obstruction or new impact. Partial flinch and full recovery retain mapped eyes and sockets. Detail reduction preserves contact results.

### B6 Possession, seat control and mounted motion

#### B6.1 Transfer control of any profiled body

- **Depends on** B1.2, B2.2, B3.2, B4.2, B5.2.
- **Scope** Add atomic grants, promotion before transfer, epoch revocation, neutralization, AI takeover and restoration of previous control. Reject concurrent claims and invalid targets.
- **Areas** `common/body/` control registry, server authority and AI adapters, client input and camera binding, `test/net/`.
- **Detector** `BodyControlEpoch` records the writer of every channel per tick and each transferred body's state before and after the grant.
- **Red** Replay a stale command, drive one body from two sources or give possession to a suspended actor before promotion.
- **Green** Possess and release biped, quadruped, fish and bird in succession with identical pre-transfer momentum, costs and injuries. Death, disconnect, simultaneous requests and denied admission leave one lawful writer and explicit edge results.

#### B6.2 Bind riders to ground and flying mounts

- **Depends on** B6.1.
- **Scope** Reserve seats, split driver and passenger channels, attach at a clear pose, resolve combined clearance and inherited motion, validate dismounts and implement emergency separation.
- **Areas** `common/body/` parent graph and intent routing, `common/animation/` seat constraints, `common/ai/` navigation envelope, `test/physics/`.
- **Detector** `MountSeatGraph` validates acyclic typed IDs, seat occupancy, channel ownership, anchor error and motion application count.
- **Red** Allow steering from a passenger, seat two riders in one slot, fit a rider under an unsafe roof or lose parent velocity on detach.
- **Green** Ground and flying mounts transfer control and restrict movement with added mass. A blocked normal exit keeps the rider attached. Forced separation inherits movement once and reaches a legal fall state.

#### B6.3 Resolve mounted charges and coupled reactions

- **Depends on** B6.2.
- **Scope** Compose the mount, seat, rider, braced item and target contact frames. Share impact handling, knockdown, carried bodies, wing loss and emergency exit with the existing action machinery.
- **Areas** `common/body/` melee, attachments and reaction resolvers, gameplay socket queries, `test/physics/`.
- **Detector** `MountedMomentumOracle` compares world contact speed and impulse ledger with an independent parent-transform calculation.
- **Red** Double-add mount speed, retain the charge bonus in reverse or continue a braced trace after a shield or terrain stop.
- **Green** Stationary, running, mounted and couched-lance fixtures yield the expected bounded contact values. Rider and mount react once. An injured flying mount and detached rider resolve distinct safe trajectories.

### B7 Network, persistence and four-plan exit

#### B7.1 Extend replication, replay and recovery for coupled bodies

- **Depends on** B6.2.
- **Scope** Version group baselines, reliable grants, seat changes, compact ragdoll anchors, drive state, melee events and replay identities. Support interest changes, rejoin and atomic group reconciliation.
- **Areas** `common/net/` admission, protocol and endpoints, `common/replay/`, `server/modes/Replicate.cpp`, client prediction and remote pose adapters, `test/net/`.
- **Detector** `CoupledBodyReplay` checks baseline completeness, action/event identity, acknowledged tick, group hash and correction cost in records.
- **Red** Apply the rider without its parent, revive a retired seat generation or infer a second impact from a late ragdoll snapshot.
- **Green** Out-of-order, lost and duplicate packets preserve a single ownership history. Late joins reconstruct partial and full reactions. A corrected rider and mount replay from the same tick. No detailed visual joints enter authoritative records.

#### B7.2 Activate durable physical creatures and group continuation

- **Depends on** B6.3, B7.1.
- **Scope** Enable physical creature admission, save and restore together. Validate typed links, reconstruct controllers in scratch before any step, bind scoped revisions and ensure transactional ownership, regional hashes and disabled-path compatibility.
- **Areas** `common/world/GameSession.cpp`, `CreatureRegions.cpp`, `common/ai/CreaturePersistence.*`, `EcologyHash.h`, `common/core/SystemConfig.*`, persistence transaction and populated replay tests.
- **Detector** `PopulatedBodyContinuation` compares uninterrupted and reopened rosters, phases, regional ownership, ledger, allocator, profile identity and subsequent server hashes.
- **Red** Leave the current session refusal in place for a valid physical record, step before reconstruction, omit a mount link or accept a changed profile under the old rules.
- **Green** Restart during coarse travel, a dive, a mounted charge, wing loss and get-up. Exact continuation matches every subsequent checkpoint. A corrupt parent, failed write or over-limit roster leaves all members intact. Legacy disabled and anchor-only paths retain reviewed behavior.

#### B7.3 Qualify every body and transition

- **Depends on** B7.2.
- **Scope** Run the complete preset, body, tier, possession, seat, recovery, continuation and impaired-network matrix. Capture native motion, first-person and observer views with generated content and independent visual review.
- **Areas** `test/ai/`, `test/physics/`, `test/net/`, `test/persistence/`, `test/rendering/`, `client/core/scenarios/` and CI evidence checks.
- **Detector** `BodyBQualification` requires every [proof row](@ref body-proofs), nonempty counts, exact repeat hashes, bounded same-tick prediction errors and valid projected landmarks.
- **Red** Omit the diving player, reorder two seat events, let a wing injury leave flight active, hide a stalled client behind resets or introduce a visible joint jump at promotion.
- **Green** Biped player and NPC, quadruped, fish, diver and bird pass applicable cases and reject unsupported ones. Four-client soaks converge, count budgets hold and both camera views pass review without licensed producer assets. This closes B.
