# Body controller design for Astra

**Review draft, December 14, 2026.** Implementation starts after v0.3.3 ships
and this design passes owner review. This proposal changes no executable,
asset, protocol, authority rule or save. The [issue plan](body-controller-tasks.md)
defines the work and its exit tests. Milestone numbers identify workstreams,
without assigning a release version to either.

Read the [tick sequence](@ref body-core), [preset targets](@ref body-feel),
[rig and camera contract](@ref body-rig), [handling model](@ref body-handling),
[creature and mount rules](@ref body-creatures) and
[prediction contract](@ref body-network). The [exit tests](@ref body-proofs)
and [open decisions](@ref body-owner-choices) close the review.

## Owner decisions in force

| Delivery | Required result |
| --- | --- |
| Body controller A, milestone 16 | One fixed-tick intent pipeline, biped player and NPC, manual posture and traversal, first-person body, items, ranged and melee handling, prediction, replay and complete replacement of `PlayerController`. Includes wading and surface swimming. |
| Body controller B, milestone 17 | Same pipeline on a quadruped, a fish, a diving biped and a bird. Prove arbitrary possession, ground and flying mounts, physical animation, full falls and recovery. |
| Both | Responsive control with visible inertia, keyboard/mouse and pad parity, server policy and optional features. Physics owns travel except for bounded action proposals. AI obeys the same rules. Ship independently of producer asset clearance. |

All numbers below are **proposed starting contracts for review** unless marked
as existing limits. Input and phase intervals count simulation ticks. The four
proofs gate correctness and native appearance. Reserve timing, profiling and
comparative A/B evidence for milestone 7, v0.8.0.

## Engine evidence and consequences {#body-engine-evidence}

In the source notes below, paths starting with `client/`, `common/`
and `server/` abbreviate `src/luminumbra_client/`, `src/luminumbra_common/` and
`src/luminumbra_server/`. The named symbols locate each observation.

### Input, hosts and collision

| Existing source and symbol | Observed behavior and consequence |
| --- | --- |
| `client/player/PlayerController.h`, `MovementMode`, `PlayerReplayInputFrame`, `PlayerReplaySnapshot` | Walking and Noclip share wish direction, moveScale, jump/crouch edges and sprint hold. The snapshot has frame, mode, position, velocity, crouch and pending flags, initialization and noclip multiplier. It lacks aim, per-edge identity and contact state. Extend the semantics in a common tick record. |
| `client/player/PlayerController.cpp`, `ReadLiveInputFrame`, `ApplyGamepadFrame`, `ApplyReplayInput`, `UpdateWalking`, `UpdateNoclip` and `ApplyInputEvent` | View-relative wishes are normalized, lone stick magnitude scales pace, right stick turns the camera. Walking toggles crouch with standing clearance. Noclip moves directly and re-enters at feet. Defaults in `PlayerController.h` are 8/15/4 m/s walk/sprint/crouch and jump 9. Keep bindings and behaviors distinct from new tuning. |
| `client/player/InputActions.h`, `kInputActionDefs` and `client/input/GamepadInput.h`, `GamepadGate`, `GamepadInput::Poll`, `GamepadFrame` | Named key bindings include photo, codex and farming. Pad state includes trigger axes, pressed/held sets, gate revision and quarantine through release. Keep ownership and screen dismissal at capture. |
| `client/main_client.cpp`, `main` and `client/player/SaveAnchor.h`, `SavedSpawnAnchorForFeet`, `FeetFromSpawnAnchor` | Live `Update(deltaTime)` follows pad sampling. Exit saves use `PlayerController::SavedSpawnAnchor`. Walking encodes standing eye over feet regardless of crouch (1.8 × 0.95 m), noclip uses camera. Decouple save anchor from the future moving eye. |
| `common/core/SimulationClock.h`, `kCanonicalTickRateHz`, `kMaxCatchUpTicksPerFrame`, `return_unconsumed_ticks` and `common/world/GameSession.cpp`, `GameSession::TickSimulation` | 30 Hz, at most four catch-up ticks per frame. Failed collision preparation returns unused ticks. Host physics precedes regional scheduling. Pose sampling precedes instinct and brain work. Define one insertion point and leave unrelated entities in place. |
| `common/systems/PhysicsSystem.cpp`, `FeetCapsule`, `PrepareController`, `update_player`, `set_player_crouched`, `update_avatars` and `common/world/TerrainCollision.h`, `kPlayerMaxSlopeDegrees` | Jolt CharacterVirtual uses a feet-relative capsule, radius 0.4 m, mass 80 kg, slope 50°. Player, avatar and creature controllers use ExtendedUpdate with 0.7 m step-up. SetShape can refuse a standing capsule under a roof. Avatar updates follow creation order with XZ wishes. |
| `common/systems/PhysicsSystem.h`, `prepare_simulation_collisions`, `kSimulationOwnerBudget`, `kSimulationColliderBudget`, `kTerrainBodyHeadroom` and `PhysicsSystem.cpp`, `prepare_simulation_collisions_impl` | A one-chunk ring, 64 character owners, 128 simulation columns and 8,192 terrain slots reserved for streaming constrain admission. Private columns use a heightfield or a [layered mesh](@ref terrain-layer-contacts) with cave floors and ceilings. |
| `server/ServerWorldRunner.cpp`, `SetAvatarMove`, `RunFixedTicks` and `common/world/GameSession.cpp`, `StepHostPhysics`, `StepCreatureAvatars` | Server maps axes to a 4 m/s wish. The outer runner steps physics/avatars outside integrated mode. In integrated mode the session splits work between host and creature paths. Prevent two updates of the same owner. |
| `common/systems/WaterSystem.h`, `get_water_level_at`, `get_water_flow_at`, `common/systems/WindFieldSystem.h`, `SampleWind` and `common/world/GameSession.h`, `SampleRegionalWind` | Surface height and horizontal flow/wind queries provide field inputs. Freeze their published values for the tick and supply vertical control in motion modules. |

### Skeletons, AI and persistence

| Existing source and symbol | Observed behavior and consequence |
| --- | --- |
| `common/animation/AnimationRuntime.h` and `.cpp`, `SamplePose`, `BlendPoses`, `ComputeJointPalette`, `SamplePosesOnTick`, `PoseChecksum` | Fixed-tick sampling produces local transforms and a palette. Two-pose blending lerps vectors and nlerps rotations. The API has no semantic rig, masked layers, IK, retargeting or root extraction. Preserve sampling and checksum behavior. |
| `common/animation/SkinnedMeshFormat.h`, `kMaxJointsPerSkeleton`, `SkinnedVertexData`, `HashJointName`, `LoadSkinnedMeshAsset`, `LoadAnimClipAsset` and `AnimInterpolation` | LMS2 version 1 admits 256 parent-ordered joints, four byte indices and weights summing to 255. LANM v1 uses legacy linear sampling, v2 adds step, linear and cubic spline tracks keyed by 32-bit name hash. Readers check exact lengths. Use companion assets. |
| `common/animation/MorphMesh.h`, `MorphMeshAsset`, `EvaluateMorphMesh`, `tools/asset_processor.cpp`, `ImportSkeleton`, `PrepareAnimationClips`, `process_skinned_gltf` and `tools/blender/validate_glb.py`, `MAX_JOINTS_PER_SKELETON` | CPU morph evaluation yields vertices separately from skinning. The importer remaps ancestors and prepares clips. The Blender profile caps joints at 128. Validate the expanded palette against the producer contract as well. |
| `client/app/WorldContentKit.cpp`, `LoadWorldContentKit`, `LoadParts` and `Fields` | The kit loader checks closed fields and resolves pinned GLB payloads. Keep body metadata in a separately reviewed manifest under [world content layers](world-content-layers.md). |
| `common/ai/CreatureBrain.h`, `DecideCreatureAction`, `UtilityAI.h`, `SelectAction`, `Perception.h`, `InVisionCone`, `Flocking.h`, `ComputeFlockSteer` and `CreatureBrainSystem.h`, `RunCreatureBrainSystemOnTick` | Decisions use sensed inputs and steering. Ordinary creatures retain the brain’s wish, stamina changes and direct XZ integration when no physics component is present. A transient body participant leaves motion and stamina to the shared step. |
| `common/ai/InstinctPlanner.cpp`, `PlanInstincts`, `InstinctLocomotionSystem.cpp`, `RunInstinctLocomotionOnTick`, `SteeringConsumer.h`, `RunSteeringConsumerOnTick` and `AStarGrid.h`, `FindPath` | The transient biped adapter selects one base wish before mate seeking, steering and survival. Explicit routes filter directed links before search and recheck them at each waypoint. |
| `common/ai/CreatureTickAdmission.h`, `Capture`, `Allows`, `ElapsedTicks` and `common/world/CreatureRegions.cpp`, `AdvanceCreatureRegions`, `Demote`, `StepTravel` | Admission caches pre-motion ownership and elapsed windows for full creatures. Due distant owners have integer coarse travel, frozen owners wait. Preserve this distinction from visual LOD. |
| `common/ai/CreaturePersistence.h`, `kCreatureSchema`, `kCreatureControllerStampBytes`, `kCreatureControllerStampNodes` and `CreaturePersistence.cpp`, `AdoptLegacyController`, `CheckController`, `BuildCreatureSnapshot`, `ApplyCreatureSnapshot` | [Creature v1](../creature-entities.md) stamps Controller participation independently of velocity. Absent legacy metadata means false. True needs LocomotionState. Compact stamp allowances are at most 63 bytes and eight nodes per record. Runtime avatar slots are excluded. |
| `common/world/CreatureRegions.cpp`, `AdmitCreature` and `common/world/GameSession.cpp`, `AdmitSessionCreatures`, `PrepareCreatureSave`, `LoadWorldStateFrom`, `StepCreatureAvatars` | A runtime physics bridge exists. Persistent sessions refuse physical participation at admission, save and restore. Enable all three together only after reconstruction works. |
| `common/systems/PhysicsSystem.cpp`, `ControllerSchema`, `capture_player_owner`, `restore_player_owner`, `kOwnerVersion` and `PhysicsSystem.h`, `Persistence::OwnerContinuation` | The [controller save format](@ref player-controller-save) uses scalar 1 for legacy Jolt flags and scalar 3 for isolated biped continuations. Rigid scalar 2 and the outer version 2 record retain their layouts. |
| `common/world/GameSession.h`, `OwnerContinuationOptions::owner_continuation` and `GameSession.cpp`, `SaveWorldStateToImpl`, `CaptureOwnerContinuation` | Exact owner capture defaults off. It requires a tick boundary and a full snapshot. An explicit biped plan requires its stable registry player and ordered avatars. Legacy callers still capture the singleton when present. |

### Replication, replay and extensions

| Existing source and symbol | Observed behavior and consequence |
| --- | --- |
| `server/modes/Replicate.cpp`, `RunReplicate` and `common/world/PlayerAvatar.h`, `BuildAvatarReplStates`, `BuildEntityReplStates` | Loopback smoke sends a constant move, pumps the latest command and broadcasts avatar plus typed ECS snapshots. Its NPC example converts plans to avatar wishes. This is a useful integration fixture. |
| `common/net/ReplicationProtocol.h`, `kReplProtocolVersion`, `kUsercmdPayloadBytes`, `UsercmdMsg`, `UsercmdReceiver`, `ReplEntityState`, `SnapshotMsg` | Version 1 carries a 19-byte command with tick, player, XZ, yaw and action bits. Newest wins. Snapshots carry baseline, acknowledgement, transform, flags, type and animation state/phase. A missed tap cannot be recovered from a later hold alone. |
| `common/net/ReplicationAdmission.cpp`, `ReplicationAdmissionState::OnFrame` and `common/net/LockstepSession.h`, `HelloMsg`, `kLockstepProtocolVersion` | Admission shares the reliable version 4 lockstep Hello. A command with the same type byte is distinguished by the 19-byte payload length. Allocate distinct tags for new body traffic. |
| `common/net/ReplicationEndpoint.cpp`, `ReplicationServer::BroadcastSnapshotEntities` | Snapshot generation sets the acknowledged tick from the latest inbound command, scopes interest around the client's avatar and can delta against acknowledged snapshots. Separate consumption from receipt and anchor interest to the controlled body. |
| `common/net/ReplicationEndpoint.h`, `LocalPlayerPredictor::Reconcile` and `SnapshotInterpolator::Sample` | The legacy path replays constant-speed XZ steps and clamps remote interpolation at the ends. The isolated body fixture binds `BodyPrediction` and `BodySnapshotInterpolator` explicitly. |
| `common/net/GnsTransport.cpp`, `GnsTransport::SendFrame`, `NetSocketsTransport.cpp`, `NetSocketsTransport::SendFrame`, `ReplicationEndpoint.cpp`, `ReplicationClient::SendUsercmd` and `NetworkSim.h`, `NetworkConditions`, `NetworkSim::Tick` | GNS maps delivery through the shared sockets adapter. Commands use unreliable delivery. The simulator schedules seeded delay, jitter and unreliable loss in ticks. Exercise that seam. |
| `common/replay/ReplayStream.h`, `ReplayHeader`, `InputRecord`, `SupportedVersion`, `QueuedReplayRecorder` and `server/modes/Replay.cpp`, `RunRecord`, `RunReplay`, `CaptureCheckpoint` | The ordinary headless modes keep empty inputs on LREC1 versions 3–8. The explicit body fixture writes consumed inputs in version 9. Version 10 retains a diagnostic suffix. Both paths compare checkpoints every 30 ticks and at the end, plus region schedules where enabled. |
| `common/world/AuthorityBootDescriptor.h`, `AuthorityBootDescriptor::kVersion`, `EncodeAuthorityBootDescriptor` and `common/ai/EcologyHash.h`, `ComputeEcologySubHash` | Boot version 1 keeps 25 gates and 46 parameters. Version 2 appends the pinned body identity, session epoch and initial source roster. Regional ecology v3 still hashes the serialized creature snapshot. |
| `server/ServerWorldRunner.cpp`, `ComputeWorldHashAndSubHashes`, `common/world/PlayerAvatar.h`, `BuildAvatarEntitySnapshot` and `common/core/SystemConfig.h`, `SimulationIdentityValues::kAuthorityRulesRevision` | Both server hash paths use `BuildSessionEntityProjection`. An empty body roster preserves the avatar snapshot exactly. Body fixtures use the existing effective authority revision for the selected region setting. |
| `common/mods/NativePluginLoader.h`, `NativePluginLoader::load` and `include/luminumbra/abi/luminumbra_abi.h`, `LumHostApi`, `LumPluginInfo` | Trust and exact binary pins are explicit. The C boundary has version, residency, rules revision and procedure lookup. Supply a typed C++ wrapper and retain that boundary. |

## One body, one tick {#body-core}

Follow [architecture](../architecture.md) and [engine/game ownership](../engine-game-boundary.md).
An optional common body module owns neutral mechanisms and bounded state.
The game supplies profiles, permitted actions, equipment, effects, damage
tables and rules. The client owns bindings, rendering, audio and UI. A dedicated
server must compute the same contacts and socket positions with no renderer,
device library, authored clip or game-specific species switch.

**Data flow** — device, server AI or replay → quantized intent → fixed-tick
arbitration → enabled feature proposals → collision and physics resolution →
gameplay pose and contacts → state, events and snapshot → presentation pose.
A human can steer a fish and a planner can steer a biped by changing the
intent source. A body always has one motion writer.

### Intent and acknowledgements

| Proposed `BodyIntentV1` group | Encoding and meaning |
| --- | --- |
| Address | Session epoch u32, typed stable body ID u64 with generation u32, control epoch u32, tick u64, command sequence u32. Authority binds sender and target. IDs distinguish avatar, creature and other entity namespaces. |
| Continuous | Signed normalized i16 strafe, forward, vertical, lean, stance trim and bank. Unsigned u16 pace and analog effort. Signed yaw/pitch look deltas in 1/256 degree units, clamped before encoding. A u64 held mask includes sprint, free-look, guard, aim and grab. Zero encodes neutral. |
| Discrete | Ordered records with unique u32 edge sequence, verb, down/up, direction sector and optional stable target or seat. Include press and release within a tick. Validate verb payloads against the effective feature set. |
| Result | A local receipt shows a pending edge and its deadline. Its final result is a start tick, cancellation, expiry or explicit refusal reason. Return final disposition by epoch and sequence. Keep command acknowledgement separate from action completion. |

Capture every delivered edge in poll order with a stable device tie-break.
Show local intent feedback on capture, including a faint pending indicator
during a stall. Sum look deltas, sample the latest axes and assign edges once
to the next unsealed tick. Retain across zero-tick frames. On catch-up carry
holds, consume deltas and edges once. On a refused preparation retry the same
sealed input. Later events wait behind it. No edge may silently disappear.
Capacity excess returns a visible refusal, records the range and requests
resynchronization on the wire. Never evict an earlier accepted action.

Normalize combined keyboard/left-stick movement to the unit disc, preserve
lone stick radius as pace, then apply the selected walk modifier once.
Use mouse delta or integrated right-stick rate for look, keyboard lean keys
or a pad modifier with signed trigger difference for lean. Offer stepped
pace/stance keys, analog trim, independent ascent/descent and roll, hold or
toggle, directional attack selection by motion or explicit sector binding,
and remappable chords for every action including feint and dismount.
Resolve context before emitting a verb so lean cannot fire an item. A change
of UI owner, focus or device cancels pending local holds with explicit release
and quarantines controls until neutral. Keep photo, codex and dismissal
local and forward farming commands to their game owner.

Process down/up edges in order even when the final held mask is zero. Queue
valid blocked presses FIFO per exclusive channel until the first legal tick.
A window of N ticks includes receipt through receipt + N − 1. Test legality
before expiry on the last tick. Release cancels a pending hold, a tap remains
a tap. Reject unsupported actions immediately. Explicit cancel consumes only
its addressed action inside the allowed interval. Conflicting simultaneous
requests use death/forced reaction, detachment, defensive interrupt, committed
action, traversal, then ordinary motion priority, with edge sequence and stable
module ID as ties. Independent look and legal movement keep responding.
Never turn a held button into repeated presses unless a repeat rate is profiled.

### Session schedule and numerical contract

1. **Prepare.** At the next 1-based simulation tick seal inputs, owner/seat
   changes and stable IDs. Use `GameSession::PrepareSimulationCollisions`
   with the same host anchors on each peer. Reserve scratch and required
   columns for existing owners and pending promotions. Global refusal consumes
   no tick, receipt, stamina or RNG. On partial coverage, mark uncovered owners
   waiting, retain velocity and report blocked edges. Do not integrate through
   missing terrain or accumulate a later burst of motion.
2. **Read.** Retain the outer rigid-body step exactly once at its existing
   host boundary. Apply last tick's ordered rigid impulses there. In body
   sessions suppress the legacy character updates for participating owners.
   Run the regional scheduler, tier decisions and admission capture. Read
   a frozen collision/field view, including support transforms and velocities,
   edits, water and wind, tagged by tick and content generation. Leave legacy
   animation sampling in its slot. Exclude body-owned animation players there.
3. **Decide.** Run perception, planning, brain and wish modifiers in session
   order. Sample time-varying facts from the frozen view. Route AI and player
   commands to the same body input stage where `StepCreatureAvatars` would
   run, after survival wishes and before mating resolution. Run the body
   stage even with an empty creature roster. Resolve seats and capabilities,
   arbitrate action windows, then compute acceleration, constraints and
   optional root deltas from start-of-tick state.
4. **Move.** Resolve all paths against the same world and other proposed
   paths. Sort by typed persistent ID, never ECS iteration, pointer, Jolt
   allocation or packet order. Carry support displacement once. Sweep all
   structural shapes, solve coupled contacts in stable pairs, recheck world
   clearance after each correction. A fault that belongs to one body (a sweep,
   cast, probe, pair or candidate budget, a refused gather, an arithmetic
   overflow, a posture change that cannot be certified) ends only that body's
   tick: it keeps the pose it stopped at, or its start pose with no velocity,
   whichever is proven free at the end of the tick against the world and every
   neighbour's final path, else its start pose marked unproven. The fault and
   the outcome are counted and named in the step's outcomes.
   Derive new grounded, medium, speed, gait and energy values from actual
   displacement. Attached bodies follow their resolved parent once.
5. **Pose and interact.** Build deterministic role transforms at both tick
   boundaries. Collect swept contacts against moving targets, resolve by
   sub-tick order, and publish ordered game events. Reactions affect remaining
   legal actions and queue motion impulses for the next step. Commit state
   once, update transforms, ownership and anchors, then feed subsequent
   consumers, hash, save, record and replicate the same settled boundary.
   A fault of shared state blocks publication: a fault after publication
   began, a hook that changes shared state without staging, a step with no
   checkpoint hook, a body whose begin state cannot be encoded or settled, a
   step that keeps finding new module faults after four restarts. A fault of
   one body never does, including a fault of its modules. Each module reports
   one fault per body and the step answers it for that body only:
   `decide_modules` holds the body (no turn, no motion, no cost; its modules
   are put back as they were before the step), `attachments` drops the
   attachment change (Rolled), an encoding or settlement that fails at the end
   holds the body, and a melee pass whose `contacts` hook faults drops that
   attacker's contacts for the tick (Rolled) and resolves the rest again from
   the same snapshot, once per attacker at most. A held body counts its
   consecutive held ticks in its outcome so a permanent fault shows (never
   hashed or saved). Its ledger advances once like everyone's, it keeps its velocity
   only if it stopped (a held body has none), its support and remainders stay as
   at the start of the tick, its decision still costs stamina once (a held body:
   none), and queued impulses from earlier ticks are consumed. The next tick decides afresh from
   the new pose, so the body walks out of a trap. A prediction that does not run
   the host's modules may end a held tick elsewhere until the host's correction
   arrives; the correction replays the inputs after it and converges. Renderers interpolate
   published data.

Express positions in signed 64-bit millimetres, velocities in signed 32-bit
mm/s, angles in signed 1/256 degrees and normalized weights in 0…65535.
Keep signed integration remainders for division by 30. Use widened checked
products, round nearest with halfway away from zero unless retaining a
remainder, wrap yaw, clamp pitch to ±89° and reject invalid authored ranges
before admission. Normalize quaternions with a canonical sign. Use pinned
integer tables for authoritative curves and fixed iteration counts. Index
randomness by session seed, body, tick, module and event ordinal. Serialize
little-endian fields in declared order with lengths, no padding or raw handles.

Keep Jolt behind `PhysicsSystem`. Use it for the rigid world and spatial
candidate queries. Gather conservatively with a quantization margin, map
colliders to stable geometry IDs, deduplicate and sort. Resolve character
casts against canonical local-space shape data with a fixed arithmetic
narrow phase. For terrain use the same admitted grid, triangle split and
edit generation as collision preparation. For ledges, ceilings and ladders
require explicit solid faces and authored traversal descriptors in the
collision view. A height sample cannot imply a free corridor. Include the
support point, normal, local anchor, relative speed and contact age in state.
Treat unknown geometry as blocked. Pin precision and solver settings for
server replay. Cross-build equality needs proof on each supported pair.
Quantization alone cannot guarantee identical Jolt results. During prediction
use revisioned proxies for external dynamics, then reconcile from authority.

Sort hits by quantized time of impact (0…65535, round earlier), obstruction
priority, stable target, role and shape. Clip inward velocity, retain the
tangent and sweep the remainder. A step requires clear up, across and down
casts with a walkable landing. Reject a shape expansion atomically under
a roof. Sweep through orientation changes with conservative angular bounds.
A solver or candidate overflow stops at the last certified position and
emits a count failure. No unordered truncation. Structural shapes block
movement, hurt volumes classify impacts, sockets position held solids and
sensors only request actions.

The shared 30 Hz step uses the same frozen proposals for both directions of
a body pair. Contacts constrain this tick's travel and supply equal and
opposite momentum changes for the next tick. An authored box retains its
local centre, half extents and rotation through a turn. Its faces and edges
participate in the sweep.

On terrain up to **45° inclusive**, idle feet hold their supported position
without a downward velocity. The solver removes inward motion on an ascent
and snaps a supported descent down within the profile limit. Steeper faces
leave the body unsupported and gravity drives downhill motion. A jump
launches without ground snap and reacquires support on descent.

## Profiles and module contract {#body-features}

A resolved profile is immutable. The following is a schema outline for a
JSON source and an equivalent compiled asset. Names are proposed.

| Field group | Required meaning |
| --- | --- |
| `schema, id, revision, base` | `luminumbra.body_profile.v1`, stable asset ID, positive revision and optional single base. Flatten acyclic inheritance once. |
| `rig, physical, capabilities` | Semantic map and authority digest, dimensions in mm, mass in grams, material IDs, permitted media, shape sets and traversal limits. Derive effective capabilities by intersecting rig, modules, injury, load and policy. |
| `features[]` | Unique stable ID, API major/minor, state schema, authority or cosmetic residency, parameters with explicit units, required roles/services, exclusions and phase dependencies. Absence disables a feature. |
| `curves, actions, controls` | Integer knots, gait/contact schedule, tick durations, action channels, buffers, interrupts, handling stats, directions, combo graph and allowed root paths. Bind actual keys locally. |
| `policy, limits, presentation` | Allowed camera modes, assistance bounds, module allowlist, count budgets, optional clip/retarget/LOD IDs and comfort gains. Visual assets have a separate digest. |

Apply defaults → base → profile → game mode → server restrictions. A later
restriction can only narrow permissions. Apply dynamic equipment and injury
within the resulting bounds. Reject duplicate keys, cycles, unknown fields,
missing required roles, unsupported versions, mutually exclusive writers,
negative costs, invalid windows and excessive counts. If a restriction
removes a dependency, disable its dependents explicitly with diagnostics or
refuse a mandatory profile. Canonicalize sorted IDs and integer values,
preserve meaningful array order and hash resolved authority bytes, module
versions/pins and policies together. Include that digest in admission, saves,
replay and prediction baselines. Separate cosmetic variations from rules.

Proposed C++ API signatures for engine code and trusted native mod authors
are shown as contracts only.

| Signature sketch | Contract |
| --- | --- |
| `FeatureDesc describe() const` | Stable identity, phase, reads, writes, before/after IDs, required capabilities, bounded state, command and query counts. |
| `Status validate(ProfileView, RigView, Limits) const` | Pure validation before registration. Resolve masks and indices here. |
| `Status initialize(SpawnView, StateWriter)` | Initialize a host-owned state slice with deterministic defaults. |
| `Status propose(TickView, IntentView, StateView, ProposalWriter) const` | Read-only snapshot, explicit tick, bounded query service and seeded stream. Emit typed motion, pose, action, cost or constraint requests. |
| `Status settle(ResultView, StateWriter, EventWriter)` | Write only the module's slice and ordered effects from accepted results. |
| `Status encode(StateView, CanonicalWriter) const` and `Status restore(Reader, StateWriter)` | One bounded schema for rollback, hashing and continuation. Decode into scratch and reject trailing bytes. |
| `void present(PoseView, VisualWriter) const` | Optional client pass with no write access to authority. Quiesce all callbacks before teardown. |

Sort the dependency graph within declared phases by stable ID for ties.
Arbitration picks one root proposal, combines additive forces in order,
intersects constraints and charges accepted costs once. Reject cycles and
undeclared writes. A failed authoritative callback faults the tick before
publication. Features cannot access wall time, global RNG, file/network I/O,
the registry, rendering or native physics handles. Example modules include
`Slide`, `Mantle`, `TurnInertia`, `Stamina`, `Buoyancy`, `Lift`, `Melee`, `ADS`
and `AimAssist`. A minimal swimmer needs neither feet nor item logic.

For the trusted-native tier, expose a size/version checked procedure table
through `LumHostApi::get_proc_address`. The C++ surface wraps POD views,
status codes and host-owned buffers. No C++ object, exception or allocator
crosses the C ABI. Require explicit local trust of the exact platform binary,
compatible residency and rules revision on participating peers. Network
content cannot authorize native loading. Registration is session-scoped.
Native changes require restart. Other content selects approved modules.

Feature caps are session policy, not fixed constants. One set of caps
travels with the session's rules revision and residency into profile
compilation and native plugin admission: features per plugin (default 32,
ceiling 256), declared state bytes per feature (default 1,024, ceiling 4,096,
the owner state budget), identifier length (default 64, ceiling 128) and
events per settle (default 16, ceiling 256). A session may raise or lower
each cap. Zero or a value above its ceiling is refused. A compiled profile
binds non-default caps into its authority digest, so peers whose caps differ
fail the body digest match at admission. The rules revision and residency
still have to match exactly, and a client plugin can never register an
authority feature.

The dev tuning panel displays effective values, their source, rejected
overrides, queued edges, phase windows, projected trajectory, contact roles
and counters. Stage edits in scratch, validate and publish at a declared
tick with an incremented profile epoch. For compatible parameter changes
retain spent resources, finish committed actions under their pinned revision
and record both revisions. Flush prediction on epoch change. Incompatible
state, shape, module or rig changes require a fresh session. Shared dev
sessions require all peers to admit the new digest before activation. On
refusal keep the prior generation. Record canonical input traces with boot
state, field/collision identities, seed and edit ticks for deterministic A/B
playback. Compare correctness to each preset's own oracle here. Collect
comparative tuning and performance evidence in v0.8.0.

Open `player.state` and start **Body tuning (isolated course)** to step a
fresh biped against a floor and a wall. The panel can stage use duration
and turn cap edits, record the consumed commands and replay them under
Balanced, Agile or Milsim. It has no live player input or save binding.
An edit closes queued presses with terminal receipts. The active action
keeps its original end tick and debit. A missing or negative peer vote
leaves the old profile in force. Publication suspends prediction on a
successful change until the host installs the new baseline.

The development companion `BTRC` v1 embeds a v2 authority boot descriptor
and A7.3 body tick records. It pins the build, seed, compiled preset bundle,
rig and modules, each edit boundary and each owner's action revision. Replay
requires the frozen terrain, support and field revisions and a matching
digest of the integer collision candidates at every tick. Recording stops
at 4096 ticks or 64 MiB and discards an incomplete recording. The existing
`LREC1` reader, authority rules and save versions are unchanged.

## Feel and movement {#body-feel}

The intended middle ground is immediate input feedback with a body that
takes time to redirect. The eye can start moving while shoulders, a carried
object and finally the feet catch up. A player can ask for the next action
before the last one ends. No clip completion callback can delay a legal start.

### Reference study

These sources describe mechanics. **Every number in the last column is a
Luminumbra proposal**, never a measured constant from another game. The
community references are qualitative. No game assets, movesets, animation
curves or proprietary timings are required.

| Reference and source | Useful behavior | Initial translation at 30 Hz |
| --- | --- | --- |
| [Arma 3 field manual](https://community.bistudio.com/wiki/Arma_3%3A_Field_Manual_-_Infantry_Controls) | Fine adjustment, lean and independent head look retain control under cover. | Three postures, five trim stops each, ±75° free-look, four-tick lean. |
| [DayZ SA movement update](https://dayz.com/article/game-update/1-19-Experimental-Release) | Sprint inertia makes a fast reversal legible. | Balanced sprint turns at 9° per tick, walk at 15°. Brake before reversing. |
| [Hunt: Showdown manual](https://www.huntshowdown.com/manual) and [player guide](https://www.huntshowdown.com/player-guide/wiki) | Separate exertion cues and variable sway communicate effort. | Add two recovery ticks under low stamina, use a 90-tick breathing cycle. |
| [Escape from Tarkov patch notes, reported by Gfinity](https://www.gfinityesports.com/article/patch-notes-eft) | Equipment load changes inertia. | A 40 kg load adds four acceleration ticks to the reference biped. |
| [Red Dead Redemption 2 horse animation talk](https://media.gdcvault.com/GDC%2B2021/making_horses_gdc2021.pdf) | Rider motion follows mount locomotion through shared animation information. | One gait phase, two rider masks and a six-tick seat blend. |
| [Battlefield 6 update](https://www.ea.com/games/battlefield/redsec/news/battlefield-6-game-update-1-4-1-0) | Speed gating and deliberate retriggering keep a slide intentional. | 4.5 m/s entry, fresh edge and 12-tick rearm after exit. |
| [Call of Duty: Black Ops 6 movement](https://www.callofduty.com/blog/2024/06/call-of-duty-black-ops-6-worldwide-reveal-announcement) | Directional dives preserve movement choice while looking elsewhere. | Full-circle wish, 12-tick dive, two cancellable startup ticks. |
| [Star Wars Battlefront II patch discussion](https://forums.ea.com/discussions/star-wars-battlefront-2-en/release-notes---patch-1-2/10704126/replies/10704134) | A short resistance interval rewards deliberate evasion timing. | Optional three-tick reduction of light flinch during dive, zero invulnerable ticks. |
| [Apex Legends beginner guide](https://help.ea.com/en/articles/apex-legends/how-to-play/) | Downhill slides exploit momentum. | Keep tangent speed on entry, cap downhill travel at 1.25 times sprint. |
| [ARC Raiders update](https://arcraiders.com/news/live-update-2-6-0) | Vault and jump costs need distinct accounting. | One eight-point debit for a successful vault, zero duplicate jump costs. |
| [Subnautica swimming notes](https://subnautica.fandom.com/wiki/Swimming_Speed) | Equipment and surface versus submerged travel change pace. | Biped surface 2.4 m/s, submerged 2.0 m/s, optional fins gain 15%. |
| [Sea of Thieves release notes](https://www.seaofthieves.com/release-notes/2.3.0) | Independent ascent works with keyboard and pad. | One signed vertical axis, 1.5 m/s biped ascent cap. |
| [The Falconeer flight manual](https://shared.fastly.steamstatic.com/store_item_assets/steam/apps/1135260/manuals/The_Falconeer_Game_Manual_EN.pdf) | Diving trades height for speed and climbing spends it. | Bird cruise 10 m/s, dive cap 18 m/s, stall below 5 m/s. |
| [Mordhau developer notes](https://steamcommunity.com/groups/mordhau/announcements/listing?p=3) and [community turn-cap discussion](https://steamcommunity.com/app/629760/discussions/0/3476150824935992651/) | Windup choices and bounded steering shift contact timing within release. | 9/6/10 ticks for windup/release/recovery, release yaw ≤5° per tick. |
| [Chivalry 2 combat FAQ](https://chivalry2.com/faq/) | A successful guard creates an immediate reply opportunity. | Four-tick riposte input, shorten next windup by two ticks. |
| [Kingdom Come: Deliverance I codex transcription](https://kingdom-come-deliverance.fandom.com/wiki/Codex_entry%3A_Advanced_Combat) | Five zones and ordered chains give stance changes meaning. | Five sectors, three links, six-tick input buffer for the stance scheme. |
| [Kingdom Come: Deliverance II developer interview](https://wccftech.com/kingdom-come-deliverance-2-qa-half-of-the-voiced-lines-arent-related-to-the-story-at-all/) | Fewer directional controls in the sequel reduce input burden. Keep the requested five-way scheme with explicit selection and quick correction. | Acknowledge at capture, change free stance within one tick, correct during the first four windup ticks. |
| [Exanima developer notes](https://store.steampowered.com/oldnews/?appgroupname=Exanima&appids=362490&feed=steam_community_announcements) | Physics traces expose differences between intended and actual motion. | Log every release sweep and compare contact order with four subdivisions. |
| [For Honor input analysis](https://www.ubisoft.com/en-us/game/for-honor/news-updates/4qgcoZf3m61lpWD8GlN4JO/input-delay-in-for-honor) | Preserving the order of cancel and defense inputs matters during transitions. | Zero artificial delay for legal defense, ordered edge IDs, five-tick default queue. |
| [Blade and Sorcery overview](https://store.steampowered.com/app/629730/Blade__Sorcery/) | Weighted objects and full-body contacts make obstruction visible. | Two grip constraints, up to four held shapes, two-tick visual impact hold. |

### Preset oracles

Use the same 80 kg unloaded biped on level ground. Speed entries are m/s.
`A/B` here means acceleration ticks from rest and braking ticks to rest.
Stance durations cover stand to crouch and crouch to prone, in either direction.
The last column is the default action buffer and the default directional
windup/release/recovery. A server can choose any melee scheme independently.

| Preset | Walk / sprint / crouch / prone | A/B | Yaw cap per tick, walk / sprint | Stance ticks | Queue and directional ticks |
| --- | --- | --- | --- | --- | --- |
| Balanced | 3.6 / 6.0 / 1.4 / 0.6 | 8 / 5 | 15° / 9° | 5 / 9 | 5 and 9/6/10 |
| Agile | 4.2 / 7.2 / 2.1 / 1.2 | 6 / 4 | 18° / 12° | 4 / 7 | 4 and 7/5/8 |
| Milsim | 3.0 / 5.4 / 1.5 / 0.6 | 10 / 7 | 12° / 6° | 6 / 12 | 6 and 11/7/12 |

On a stable request, interpolate velocity from segment start to target.
Acceleration passes through 0, 2/3 and 1 of the change at elapsed ticks
0, A/2 and A. Braking removes 0, 2/3 and 1 by ticks 0, floor(B/2) and B.
Interpolate linearly between knots, evaluate the rational fraction once
before rounding. Balanced walk samples in mm/s must be
`0, 600, 1200, 1800, 2400, 2700, 3000, 3300, 3600`. Release yields
`2400, 1200, 800, 400, 0`. Integrate with the new velocity each tick.
A negative dot product first brakes the opposing component to zero. Redirect
the remaining tangent within the turn cap. On changed targets rebase at
resolved speed and cap vector change by the applicable first-segment bound.
Use the last nonzero pace for braking. Stick noise inside the dead zone
cannot restart a segment. Serialize start, target, elapsed and remainders.

At capture give feedback in zero simulation ticks. Unblocked intent must
change velocity, view, guard or action state on the first eligible update
(≤1 tick). A queued action starts on the first legal tick. Cap view input
independently at 30° per tick, constrain aim relative to the torso and
apply the smallest active body turn cap. `TurnInertia` ramps yaw speed
from half cap on the first tick to full on the second and brakes in two
ticks. Apply sweep limits even if the desired view turns faster.

**Load and health.** Sum base, gear, inventory and supported carry mass once.
For the biped reference let L be added mass / 40 kg clamped to 0…1.
Add round(4L) acceleration ticks and round(2L) braking ticks, reduce top
speed by 20% × L and yaw cap by 25% × L. General profiles express that
denominator relative to rated mass. Resolve impulses by effective mass.
A load above the carry rating refuses the pickup. Use a 100-point stamina
pool, drain 0.4 per sprint tick and regain 0.3 per rested tick after 15
idle ticks. Each 90 ticks of exertion reduces the recoverable ceiling by
five to a floor of 60. Restore five per 150 resting ticks. Below 15 points,
forbid a new sprint, release an existing sprint and extend new melee recovery
by two ticks. Track fractional costs in hundredths. Optional resource modules
supply neutral modifiers when absent. An injured leg shortens its stride,
reduces speed to 65% and produces a limp. An incapacitated wing clears
powered flight immediately. Recompute navigation capability on injury,
healing, load change and equipment swap.

### Isolated biped fixtures

The A4.2 fixture selects exactly one authority feature from
`motion.balanced`, `motion.agile` and `motion.milsim`. API major 1 uses a
52-byte schema 1 module slice for velocity segments, turn inertia, resource
clocks and posture. Existing state fields carry position remainders, gait,
stamina and fatigue. The optional `stamina` and `injury` features contribute
only when authority enables them. The fixture rig has a 1.2 m stride. The
shipped rig has 3.6 m, a full cycle of two steps at walking speed. Each preset
scales the stride for its gaits and shortens it at lower speed, so Balanced
walks at 2 steps per second and sprints at 3. At full speed each two-contact cycle
covers twice the preset speed divided by the contact rate. Balanced crouch walk keeps
140 contacts per minute and crawl keeps 80, which is 1.2 m and 0.9 m per cycle on the
default rig, as the authored clips do. Agile and Milsim keep 90 and 45 contacts per
minute. Footsteps follow half turns of the phase from actual supported travel. A blocked
body takes no steps. The fixture uses a 65% injured stride and a dead zone of 1/32 of full
travel. The step hooks stage the slice and clearance shapes until the entire roster can publish.

The V1 stance edge has no direction payload. A second press reverses a
transition. At crouch the fixture uses positive trim to rise and otherwise
lowers to prone. Hosts can also specify a stance target and a lean lock.
The generated standing, crouching and prone capsules measure 1.8, 1.2 and
0.6 m. Sweeps include upper volumes and any supplied carried volumes.

The presentation fixture uses a 3 m boom, 100 mm camera clearance and a
250 mm minimum boom length. An obstructed shorter boom returns to the eye.
Only the local eye pass omits the mesh's declared interior triangles.
The body caster needs explicit startup selection and a prepared body frame
for the shadow pass. Existing clients select none of these adapters.
These fixture choices remain subject to review before live selection.

### Sliding along walls {#body-wall-slide}

The biped controller turns the previous (wall-clipped) velocity toward the
wish by at most its turn cap and rescales it to the full desired speed. A
body pressed into a wall at an angle steeper than the cap therefore slid at
about cos(cap) of its walking speed whatever the angle, and on a lumpy voxel
wall each facet re-inflated the speed so a head-on walk carried the body
10 to 20 m along the wall (#2982).

The controller now reports its horizontal wish. The sweep clips the wish by the
same contacts as the velocity and, on a wall it cannot walk on, caps the
horizontal speed at the clipped wish's share of the travel direction; the
remaining displacement is scaled the same way. The result is integer math on
the same inputs on every host, guest and prediction. It applies only while
the velocity is still the controller's own: a later module that rewrites it
(an action, a traversal, a fall recovery, buoyancy) turns the limit off, and
a knock adds to the wish. Shallow approaches (velocity equal to the wish),
open ground, walkable ground, solids that push, other bodies, coasting and
bodies without a wish (creatures, AI) are unchanged. Two almost parallel facets
of a lumpy wall differ by less than `kSlideToleranceMm`; the crease fold
skips such a normal so the slide is not zeroed. A facet that leans against the
travel by at least 90 degrees minus the approach angle stops the body, as it
stops a straight-line walker.

A contact no longer drops the turn (#3003). The sweep still turns only the
part of the turn that came before the first contact, but it keeps the rest and,
after the translation has ended, asks for it in a separate step. That step casts
the pure rotation through the world and the peers' end paths, stops at the
first closing contact, and then checks the end yaw with `Separation` against
the pose the body already holds. It tries the whole remainder and then four halvings of it:
the first yaw that does not close the gap (the body may already
be touching, but may not get deeper) is granted, else none. It is integer math
on the same inputs, so every host, guest and prediction agrees; it spends the
body's cast budget and faults like any other cast. A body turning on the spot
against a wall, in a corner, crouched or crawling therefore turns; a long
crawling body whose end would swing into the wall turns only as far as it fits
and finishes the turn once it has walked away.

### Isolated traversal fixture

The [A5.1 fixture](@ref body-a-51) registers the authority feature
`traversal` with API major 1. Its 114-byte schema 1 slice retains the
two-tick jump grace counter, solid address, landing support, original
path anchors and cumulative proposal. The step debits stamina in
hundredths on the accepted start. The generated profile charges 300
for jump and 800 for vault. A refused step spends neither.

Both sources use core jump and traverse. A V1 target of kind `Other`
addresses an explicit solid by provider in the upper 32 bits, subshape
in the lower 32 and the solid generation. Without a target the fixture
can select the nearest legal descriptor. Module verbs 2 through 5 select
vault, mantle, ladder and climb respectively. A release detaches from
a climb or ladder. Module verb 6 addresses the starting sequence to
cancel an active action. Core cancel still addresses queued presses.

On entry the grip must lie strictly ahead of the body (+Z at zero yaw)
and the feet must be outside the approach face. A rear or side grip
refuses an explicit request with `Reach`. Contextual selection continues
to the next candidate. A ledge tags the top of the box, so use the local
Z rim facing the approach and keep the body heading through the crossing.
A ladder still requires its tagged local +Z face. A ledge also supplies
the explicit climb hold. The fixture uses a 20 mm hand probe and a 20 mm
margin beyond the body radius for rail alignment and landing.

Vault and mantle feet follow two parabolic segments meeting with zero
vertical speed 120 mm above the top, at tick 7 of 12 and 13 of 21
respectively. On each side, multiply the drop to that endpoint by the
squared fraction of the interval measured from the apex. Round the drop
to millimetres. For elapsed fraction `t` of the whole action, horizontal
progress is `t² / (t² + (1-t)²)` for a mantle and
`(t + 63 t² / (t² + 5 (1-t)⁵)) / 64` for a vault. The latter moves
past the far rim before the steep descent. Pin these fractions to the
nearest ten-thousandth at tick boundaries, then round cumulative local
displacement to millimetres. Admission sweeps each segment in the frozen
frame. Including hand and endpoint checks, one candidate needs 14 casts
for a vault or 23 for a mantle. The feature requires a budget of at least
23 casts within the shared 64. A clipped root step ends the action at the
achieved pose, cancelling before commitment and falling afterwards without
repaying lost travel.

Climb and ladder exits cross 18 mm above the top to avoid early support
snap. Recheck the remaining corridor and endpoint each tick. Limit each
exit displacement to 50 mm, including the final descent to 9 mm and the
last millimetre settled by the shared support cast. The fixture's 340 mm
ladder crossing takes seven ticks and its 570 mm climb exit takes twelve.
These fixture parameters require review before live selection.

### Manual posture and traversal

Standing, crouching and prone use separate shape sets. Move one adjacent
stance at a time. Trim by −10, −5, 0, +5 or +10 cm in each pose, scaled by
rig and limited by clearance. Support continuous analog movement between
stops. Lean sweeps the torso, head, eye and carried sockets up to 25 cm
and 12° over four ticks. Permit partial peeks, hold or lock. Free-look turns
head/eyes ±75° yaw and ±45° pitch independently of travel and aim. Recenter
over four ticks on release. Obstruction shortens the request with feedback.
An opposite stance or lean request reverses from the current clear pose.

All windows below use zero-based elapsed ticks with an exclusive upper bound.
Each verb can be selected explicitly. Optional contextual selection ranks
admitted geometry by distance then stable ID. A missing required sensor,
capability or landing produces a reason and leaves motion under control.

| Action | Entry, travel and exit contract for Balanced |
| --- | --- |
| Step, jump, climb | Step to 0.35 m and slope to 45° inclusive on the standard biped, with 0.7 m and 50° on layered terrain. Jump applies 5 m/s vertical once with two grounded grace ticks and five buffered ticks before landing. Climb explicit holds at 1.5 m/s. Sweep each reach and allow release to fall every tick. |
| Vault, mantle | Vault clear rails 0.36–1.0 m high with a far landing in 12 ticks. Mantle a supported top above 1.0 through 1.8 m in 21. Require hand reach, head and landing clearance. Cancel in [0,3) or [0,5) respectively. Revalidate moving targets each tick. Lost support after commitment enters fall. |
| Ladder | Request attach within 0.4 m of a tagged rail, align in three ticks, move along its axis up to 2 m/s, allow reverse and detach on every tick. Require endpoint clearance before exit. |
| Slide | Require grounded sprint speed ≥4.5 m/s and crouch clearance. Retain tangent velocity, project gravity downhill, subtract 0.2 m/s per tick, cap at 1.25 times sprint. Steer ≤5° per tick. Exit after 15 ticks or below 2 m/s. Cancel to crouch or jump from elapsed tick four. Require rearm and a fresh press. |
| Dive and dolphin-dive | A dive follows the chosen direction over 12 ticks. A dolphin-dive needs sprint, adds a swept rising arc, then lands prone over 16 ticks. Cancel either in [0,2). Use optional half light-flinch response in [2,5). Preserve look, buffer recovery commands and fall if no landing remains. |
| Wade and surface swim | At depth 0.25 m slow walking to 70%. At 0.65 body immersion for two ticks enable buoyancy. Return to wade below 0.50 for two ticks with support. Project current-relative velocity, restore toward surface equilibrium and retain manual ascent. B extends the same module below the surface. |
| Fall and stumble | Lose support to enter ballistic fall. Compare support-relative downward speed on impact. Below 5 m/s resume gait, from 5 to below 8 use a nine-tick stumble with steering from tick three. At 8 or more enter knockdown. A uses a swept downed proxy and recovery. B drives partial or full ragdoll from the same event. |

Use gravity from the admitted world. Clamp steering in air to 25% of ground
acceleration. Buffer jump through landing once. Each action defines shape,
resource debit, allowed hand usage and target. Reject incompatible simultaneous
actions before spending. Milsim disables slide, dolphin-dive, aim assist and
third person. The server can independently forbid third person, restrict an
action or disable slide on any preset.

### Isolated ground and shore fixture

`TraversalMediumTimeline` opts into `ground.actions` with the compiled biped
profile. No live host selects this adapter. Schema 1 stores the initiating
edge sequence, world dive direction, slide rearm, consecutive water samples
and last impact speed in a 14-byte slice. The common state carries the
action, phase and medium. The ledger owns buffered presses and receipts.
Module verbs 1–3 request slide, dive and dolphin-dive. Verb 4 addresses an
active sequence. Core cancel still addresses a pending press. The fixture
checks sprint at the last settled gait and allows a new slide after twelve
complete ticks out of the action.

The generated fixture charges one, two and three stamina points respectively
on entry and four for its buffered jump. A dive covers 1.92 m and a
dolphin-dive covers 3.2 m with a 360 mm peak. The solver sweeps the
crouching or prone set and discards blocked travel. The downed body uses
the prone set for at least twelve ticks. It tries both adjacent expansions
in scratch and stays down until the full rise clears.

The water fixture uses the frozen surface relative to the feet and the
standing envelope height. At 70% immersion displacement balances unloaded
mass. Each tick removes one quarter of the velocity error relative to the
current and swimming wish, capped at 600 mm/s per component. Leaving the
water removes thrust and drag immediately, even while the mode awaits a
supported exit. The shared sweep applies world gravity once. These generated curves,
costs and recovery values need review before live selection.

## Semantic rigs, motion and camera {#body-rig}

### One map, two consumers

Compile a versioned `luminumbra.body_rig.v1` companion against each
[character asset](../character-assets.md). An author binds roles explicitly
by source joint identity. Resolve once to the expanded LMS2 index and verify
the skeleton digest over parent order, names, bind transforms and inverse
binds. Runtime modules query roles, chains and capabilities. No runtime
matching by English bone name, fixed humanoid index or mesh silhouette.

The rig source accepts an optional `root_paths` array. Move the former
`paths` array from `*.body_root_source.json` into `*.body_rig_source.json`
under that key, remove the sidecar and reimport. Each entry names a declared
`action_path`, a Boolean `loop`, cumulative integer `knots` in tick, x, y, z
and yaw order, and an optional `clip`. A clip must match the knots before
the importer strips its root motion.

The `luminumbra.body_rig.manifest.v2` generation requires `root_paths`,
including an empty array for rigs without paths. Each entry contains the
authored `definition` and the baked file's `file`, `bytes` and `sha256`.
Admission recomputes the steps and checks the companion authority digest
and any stripped clip digest. Version 1 manifests and standalone root
sources are refused. Review and repin the regenerated manifest for BodyKit.

| Record | Contents and checks |
| --- | --- |
| Basis | Length units, handedness, up and forward axes, scale and reference pose. Convert to metres, Y up. Reject singular or inconsistent frames and unexplained mirrored sides. |
| Role | Stable semantic ID, side, ordinal, parent role, bound joint or virtual frame relative to a mapped ancestor, local transform, swing/twist limits, importance. A single motion root is required. Optional pelvis, spine chain, neck, head and eye/eye pair are explicit. |
| Chains | Ordered limb segments with hand, foot or paw effectors, bend pole and contact plane. Wing, fin, tail and flexible spine chains allow arbitrary counts. Validate ancestry, finite lengths, legal ranges and contiguous chain order. |
| Sockets | Typed grip, support hand, sight, item origin, shield, carry, seat, stirrup and attachment frames with local transforms and allowed occupants. Validate references and required reach. |
| Physics | Role-local structural shapes, sensors, per-bone hurt boxes, region IDs, mass fractions, motor limits, adjacent self-filter pairs and ragdoll joint frames. Validate positive dimensions, mass sum and non-cyclic constraints. |
| Motion | Gait groups, stance intervals and phase offsets, stride, action path IDs, masks, role correspondences, LOD ancestor remaps and conservative motion bounds. Require protected ancestors for all active effectors. |

A role may bind through helper joints. Missing cosmetic bones collapse onto
declared ancestors. A head-relative virtual eye is valid if authored as the
rig's eye frame and evaluated in the same skeleton. A playable rig requires
an eye frame. Require a pair of functional wings for this bird's Lift, four
supports for this quadruped gait and a grip for item use. Reject a required
missing binding at validation. Omit unrelated optional capabilities. Derived
virtual roles do not consume extra LMS2 joint indices.

**Socket frames (proposed).** Every socket is a right-handed frame in metres
with no scale. +Z points along the socket's working direction and +Y is its
up side, matching glTF's +Z front and Y-up asset basis. A held item's matching
socket uses the same convention, so attaching aligns the two frames exactly.

| Socket | Origin | +Z | +Y |
| --- | --- | --- | --- |
| Grip | Centre of the primary hand's grip contact on the handle | Toward the muzzle, blade tip or working end | Toward the top of the item (thumb side) |
| Support hand | Centre of the support hand's contact | Same as grip | Same as grip |
| Sight | Eye point at the intended eye relief | Line of sight | Up in the sight picture |
| Item origin | Item pivot used for holstering, dropping and storage | Item front | Item up |
| Shield | Centre of the forearm strap | Away from the bearer, out of the face | Toward the top edge |
| Carry | Contact point on the carrier, such as a back, hip or shoulder | Carrier forward | Carrier up |
| Seat | Hip point on the seat surface | Seat forward | Seat up |
| Stirrup | Centre of the foot tread | Mount forward | Up |
| Attachment | Centre of the mounting interface | Out of the mounting face | Toward the host's up side |

Lock these with `luminumbra.body_rig.v1`. Validation refuses non-orthonormal
or scaled socket frames.

Compile **authority geometry** as quantized rest chains, limits, sockets,
motion envelopes, collision and gait data with a separately pinned digest.
A headless host can evaluate this compact pose without a mesh. Keep the
**visual binding** to palette indices, skin, material, clips and LOD separate.
Changing visuals cannot change reach, view origin, hit volumes, step heights
or whether an entity exists. A cosmetic skin must fit the same approved
semantic envelope. A differing physical scale needs a new authority digest.

### Pose evaluation and asset flow

1. Advance a shared integer gait phase from resolved support-relative travel
   divided by stride. Freeze planted effectors in support-local space until
   lift-off. Solve analytic two-link chains using the mapped bend pole, clamp
   unreachable goals and use fixed-pass chain IK on longer limbs. Adjust
   pelvis within clearance. Give grips, eyes, planted feet and seats ordered
   constraints. Emit one contact event per body, foot and cycle.
2. Physics leads ordinary travel. Match clip phase and stride to distance,
   warp stride by 0.8–1.2 and fill remaining reach procedurally. For mantle,
   vault, dive, stumble and melee lunge only, permit a root-led action. Extract
   local root translation/yaw deltas at import, handle loop seams and remove
   them from the visual track. Review and bake the intended path into the
   profile, or generate it from contact anchors. The resulting tick curve is
   authoritative and clip-independent. Warp remaining deltas toward the
   admitted target by at most 20% length and 5° yaw per tick. Sweep each
   proposal. Feed achieved displacement back into pose. Never apply a second
   root translation or repay blocked distance through geometry.
3. Retarget source bind-relative rotations through role bases, scale limb
   travel by length ratio, distribute twist by authored weights and preserve
   unmapped bind joints. Evaluate base gait, masked override layers for torso,
   hands and action, then additive offsets relative to a named reference
   (translation difference and normalized rotation delta). Apply constraints,
   final IK and motor blend, then compute globals and skin palette. Pin layer
   order and normalize masks. Keep cosmetic motion off authority sockets.
   Morph evaluation remains separate with no contribution to contact queries.
4. Keep LMS2 and LANM bytes and readers intact. A companion manifest binds
   source digest, role maps, mask/path versions, compiled outputs and review
   measurements. Stage, validate and read back the entire generation before
   publishing. Reject stale digests, name-hash collisions, non-parent order,
   missing ancestors and invalid weights. Keep 256 as the engine ceiling
   and 128 including ancestors for producer rigs. A format extension would
   require a new reader/version and compatibility fixtures.
5. The parts-library producer supplies immutable manifests and GLBs, contact
   markers, measured stride, bind and socket sheets and core clips. Request
   biped idle/walk/run/stance, quadruped idle/walk/trot, fish idle/swim/turn
   and bird perch/flap/glide/land. Connect through separate rig and
   `luminumbra.creature_visual.v1` bindings as proposed in the
   [fauna plan](world-content-layers.md). Keep closed kit v1 unchanged.
   Use generated joint chains and simple original proxy meshes for every
   gate. Procedural legs, tail waves, fins and wing oscillators cover absent
   clips. The producer licence gate is independent. Until cleared, require
   no producer release asset in builds, packages, tests or visual baselines.
   Later admission needs recorded clearance, exporter qualification, pinned
   hashes, compiled readback and motion review.

### One body in both views

Attach the first-person camera to the evaluated eye or midpoint of mapped
eyes. Drive gaze first, solve neck and spine inside limits, then evaluate
the eye. Feed gait displacement into the head transform, with a proposed
vertical excursion of at most 25 mm walking and 8 mm aiming. Comfort gain
0…1 attenuates procedural motion on the rendered head, never gameplay aim.
The same rendered rig supplies legs, hands, shadow and reflections. Hide
only obstructing interior head faces for the local eye pass. Never spawn
separate arms. Keep the owner full detail. Sweep head and camera clearance
against cover, retract the lean or pose on collision and prevent a view
through a wall. Blend corrections on the whole presentation root.

Third person requires server permission and a local toggle. Sweep a boom
from the eye, collapse it under obstruction, preserve authoritative sight
and item origins and return immediately to first person on revocation.
At distance retain mapped ancestors and critical sockets, collapse unused
branches to the nearest retained parent, remap weights with deterministic
normalization and expand conservative bounds. Crossfade from the same phase
on LOD changes. Mid/far LOD can drop visual IK or motors. Gameplay hitboxes,
attachment events and contact phase never depend on renderer visibility.

## Handling and interaction {#body-handling}

### Shared hands, ranged aim and weighted objects

Store item ID, grip transforms, mass, moment, reach, obstruction fraction,
aim state and bounded secondary motion. Attach a primary grip to the mapped
hand and solve an optional support grip by IK. Sweep held shapes each fixed
tick through both translation and rotation. On obstruction limit extension,
redirect the pose and deny any action whose origin would cross a solid.
Use the same pose and origin tests in first person, third person and AI.
The server derives aim from commanded orientation constrained by torso,
handling offsets and the resolved socket. Free-look never steers an item.

* **ADS.** Profile raise/lower, turn multiplier, inertia, sway amplitude and
  period, recoil impulse and decay. Reference raise/lower is 6/4 ticks.
  Reversals resume from current fraction. Interpolate a fixed ease curve,
  scale body turn cap to 70% at full ADS, and drive sight alignment from
  the socket. A mass-dependent damped offset follows turn acceleration,
  capped at 3°. Start at 1/4 correction and 1/2 retained offset velocity
  per tick. Use a deterministic 90-tick breathing wave of ±0.6° lowered
  and ±0.2° raised, doubled at low stamina. A confirmed fire action adds
  a profile angular kick, retaining 3/4 per tick until below one angle
  unit. Keep the visual kick separate. Game rules own item effects.
* **AimAssist.** Default off. Require the server feature, mode permission
  and user opt-in. Evaluate the same eligible, visible interaction targets
  on authority and prediction. Rank within 4° by angular error, distance
  and stable ID. Bound correction to 0.5° per tick with active look, stop
  on occlusion or opposing input, and record the selected ID and correction.
  A disabled feature consumes zero queries and applies zero correction.
* **Throw and carry.** Acquire a free item, prop or downed body by validated
  reach and exclusive claim. Two grips reduce available hand actions.
  Carry adds supported mass, widens swept clearance and limits turns.
  In a throw, charge for up to 18 ticks, allow cancel before release and
  transfer custody once at the resolved socket with inherited velocity
  and a mass-limited profile impulse. A blocked release retains the grip.
  Drop on valid support or keep a constrained pose pending safe placement.
  Use a server-owned carry proxy for downed bodies in A. B attaches its
  physical pose to the same anchors. Reject cycles and duplicate custody.
* **Shields.** Occupy a hand and add mass and a swept solid. Guard has a
  raise interval, facing bounds and a physical coverage shape. Resolve the
  actual contact before a covered hurt volume. A broken guard consumes the
  configured cost and starts stagger. Drop, transfer, interruption and
  replay cannot apply a second impulse or duplicate an item.

The isolated A6.1 fixture enters through `game::StepCustody`. Its `hands`
feature keeps a 28-byte schema-1 slice with the typed object key, grab,
charge and pending drop sequences, charge ticks and obstruction. The V1
`handling.throw` press starts charging. Hands module verbs 1 and 2 address
that press to release or cancel. Verb 3 addresses the grab to drop, and
releasing grab also requests a drop. A blocked drop retries while attached.
After a blocked throw the holder can cancel or issue another release.

The fixture resolves claims in typed body order and stages catalogue
objects in a copy of the ground store. A carried or thrown object retains
its ground record and ID. A downed proxy keeps its actor key and has no
independent movement writer. After all sweeps, the optional attachment
hook checks placement against the resolved roster and other cargo before
sampling end poses. A successful tick publishes the graph, body slices,
ground changes and transfer events together. Live hosts leave the hook unset.

The isolated A6.2 fixture selects `game::StepItemAim` around the same
custody transaction. A catalogue item binds a grip, a sight socket and
integer tuning to the resolved profile. The `ads` feature stores 55 bytes
in schema 1, including the exact transition phase, eased fraction, lag,
retained kick, last event, sight offset, constrained direction and assist
selection and correction. The fixture uses a 2 kg reference mass and a
synthetic impulse of 1° pitch and seeded ±0.25° yaw. The game confirms
a newly started `handling.use` by its edge sequence on that tick. Repeated
confirmations consume one response. A blocked grip or sight path suppresses
the response, and refusal discards the entire tick including the RNG advance.

The optional `aim_assist` feature requires server and mode permission and
owner opt-in. Milsim and free-look disable it. The resolved
`assist_max_ppm` scales the correction limit. Prediction and authority use
the same integer solver and frozen target points. Both camera modes ease
to the published sight while the action ray starts at the settled grip.
The third-person boom and visual head pose remain presentation-only.

### A single melee clock

`Ready → Windup → Release → Recovery → Ready` owns an action ID, elapsed
ticks, attack sector, variant, committed path, hit set, cost, cancel history
and queued follow-up. Guard is a compatible defensive channel with raise,
held, parry and break states. Damage, reaction and combo eligibility come
from game tables. All actions use the same clock on the server and owner.

| Server-selected scheme | Inputs and phase lengths in ticks | Legal choices |
| --- | --- | --- |
| Directional, Mordhau / Chivalry inspired | Sector and attack variant. Use preset windup/release/recovery. | Feint in [0,W−2), morph once in [1,W−2) with at least three remaining windup ticks. Cap release yaw at 5° per tick. Drag and accel vary the swept arc timing. |
| Five-way, KCD inspired | Five ordered sectors, explicit attack and guard, 10/6/9, buffer six. | Sector correction in [0,4), cancel in [0,6), perfect block, manual master strike and profile combo chains of up to three links. |
| Simple | Separate light and heavy actions or a remappable modifier. Light 6/4/7, heavy 12/7/12. | Feint before half windup, held block and timed parry. No morph or directional requirement. |

Let W denote windup duration. Sample at elapsed zero on the start tick.
Balanced directional starting at tick 100 winds up through 108, releases
109–114, recovers 115–124 and returns ready at 125 absent interruption.
Feint enters a three-tick reset. Morph keeps the action ID, charges the
difference once and cannot loop. Time-warp normalized release progress
by up to one tick forward or back, monotone with fixed endpoints. Sweep
the entire intervening arc. Root and shoulder rotation have a shared cap.
No view acceleration bypasses it. Release cannot be voluntarily cancelled.
Allow guard interruption during the last three recovery ticks and chain
selection during the last four. A valid chain starts at the next legal
boundary. Miss, wrong sector, timeout or stagger resets the chain.

Guard starts on the input tick. Parry covers elapsed [0,3), held block
from tick three while held and within coverage. A successful parry opens
a four-tick riposte from the next tick. A valid reply cuts windup by two,
minimum three. In the five-way scheme, matching guard in [0,2) is a perfect
block. An explicit counter edge within the next two ticks plus the required
opposing sector selects a master strike through the same phase machine.
No automatic forced exchange. Consume the opportunity once. Evaluate guard
against the incoming contact time, charge costs once and allow a legal
buffered defense immediately. This keeps the desired KCD weight with more
responsive selection, reversal and recovery input. The target is an internal
latency contract, with no claim of measured superiority.

### Contact, momentum and feedback

1. Each release tick derives previous and current hand/socket frames from
   the gameplay rig, including root, step, torso turn and carried motion.
   Sweep item volumes with labeled edge, blunt and tip regions along the
   intervening curve in four subintervals. Use continuous relative casts
   against moving per-bone boxes and capsules. Inflate subdivision bounds
   for angular travel, refine the earliest hit with fixed iterations and
   reject excessive curvature at profile admission. Test initial overlap,
   thin solids and a target crossing between endpoint poses.
2. Merge contacts in time order. For ties, world/terrain precedes shield,
   active guard then hurt volume. Resolve equal-time independent actors
   from one pre-contact snapshot to allow trades. A wall or shield truncates
   the valid arc. A grazing contact may slide along the face for the
   remaining interval with reduced energy and a second sweep. Otherwise
   stop, apply recoil-on-block and bounce into recovery. Never hit behind
   a blocking surface. Deduplicate by action, target and permitted hit
   ordinal, including during replay.
3. Compute game-space closing speed at the contact from relative point
   displacement over the subinterval. Include footwork, angular contribution
   and any mount velocity once. Use a bounded multiplier
   `clamp(closingSpeed / referenceSpeed, 0, 2)` on a profile damage value
   indexed by edge/blunt/tip, struck role and protection. Cap momentum
   using the profiled effective mass and speed. Use the same measure for
   charges. A couched lance selects a braced socket path and a charge
   threshold on a mounted profile. The mount contributes through the parent
   transform. Reversing the mount must remove the forward bonus.
4. Publish a stable impact ID, role, contact point, severity and reaction.
   Combine item mass, closing speed and location weights into a clamped
   severity 0…1. Map light contact to three ticks of flinch, severity ≥0.6
   to eight of stagger and ≥0.9 to knockdown for the reference profile.
   Queue role injuries for the next movement decision. Hit-stop holds
   presentation for one or two ticks and drives bounded camera kick, audio
   and recoil. Simulation, buffering and the phase clock continue. Match
   predicted effects by ID and suppress duplicates on confirmation.

### Isolated melee fixture

The [A6.3 fixture](@ref body-a-63) runs `game::StepMelee` inside the
custody transaction. Its authority feature `melee` uses schema 1 and 274
bytes. Directional is the default. Set one of `five_way_flag` and
`simple_flag` to 1 to choose a different scheme. The V1 melee edge needs
a sector even for a Simple light attack, where the adapter ignores it.
Guard uses the V1 press and release. Module verbs 1 through 8 select heavy,
feint, morph, stance, correction, cancel, chain and counter respectively.
Address a started attack by its initiating sequence for feint, morph,
correction, cancel and chain. The ledger owns cancellation of queued input.
The clock refuses presses outside the scheme buffer even if their V1
deadline is later.

The generated game table charges 300 or 500 stamina units for light or
heavy attacks. The three-link chain uses sectors 1, 3, 5. The opposing
sectors for 1 through 5 are 4, 5, 3, 1, 2. A parry costs 100, a shield
block 200 and a weapon block 400. The fixture permits one hit per target
per action. The attack arc is signed by sector and the braced path follows
the socket. Hurt boxes follow body yaw and reject tilted local frames.
Capsules follow their compiled role frames. Each active item shares the
cast and pair counters with movement, including the initial overlap check
and any tangent sweep.

At 10 m/s the edge, blunt and tip values are 100, 70 and 125. A braced
tip uses 175 at or above 8 m/s. Mass and closing speed cap at 4 kg and
20 m/s. Region 1 multiplies by 1.5 and region 2 by 0.75. Protection and
a glancing slide each halve the result. Region 2 damage of at least 30
affects the next movement decision. The reference severity reaches 1
at 20 kg·m/s before location, protection and slide adjustments. These
values are generated test data pending review before live use. Published
impacts drive `ImpactFeedback` independently of the simulation clock.

## AI and additional bodies {#body-creatures}

### Server decisions and simulation tiers

The [A4.3 fixture](@ref body-a-43) uses `GameSession::AddBodyParticipant`
in a transient world. Set the creature’s `BodyWishSource` profile and
choose `Brain` or `Instinct` to produce server input. An empty profile
leaves command capture to the external controller. The adapter converts
the final world velocity into axes relative to the post-look yaw and pace
against the neutral 4 m/s walk speed. Only a published step mirrors stamina
back to the ecology view. No creature save or live spawn policy changes.

An optional `NavigationFollower` receives the observed cell and frozen
link measurements from the host. A changed route stops the approach for
that tick and records why. A jump or traversal request still passes through
the ledger and host legality check. Losing the link revokes a pending
request even if its input window is still open.

For profiled actors adapt `LocomotionIntent.wish_xz` or the brain's final
wish, selecting one base source per profile. Apply flocking, pack, territory,
survival and migration modifiers once, normalize to a requested direction
and pace, and encode the same axes, gaze, action and release edges as human
input. A target supplies intent, never a teleport or a forced hit. Remove
the direct XZ write and duplicate stamina drain for participating actors.
Mirror settled resources back to the creature view. Preserve perception
and planning order. Execute AI only on authority and rerun it in full
session replay. An NPC and a human submitting identical intents from
identical state must produce identical body state excluding their controller ID.

Expose a read-only navigation query combining current effective profile,
body dimensions, load, injury, attached riders and world generation.
Return admissible modes, clearances, slope, step, reach, medium/depth,
takeoff, landing and stamina requirements with costs and reason codes.
Filter grid edges and explicit traversal links before path search. Add
vertical waypoints for swimming and flight. Key the cache by capability
revision and geometry generation. Recheck each link on arrival and replan
on loss of clearance, injury or a disabled module.

| Simulation tier | Rules and transition |
| --- | --- |
| Full | Anchor proximity or explicit interaction reservation, due region and complete collision horizon. Run fixed ticks, all enabled mechanics and authoritative role pose. Pin controlled, mounted, carried, reacting, attacking or threatened groups as one unit. |
| Coarse kinematic | On due regional cadence use the same profile, effective speed, resource rates and intent goal against certified route segments. Retain integer travel, orientation, medium, velocity, support, gait, injury, fatigue, cooldowns and remainders. No per-bone work, attacks or interactive shortcuts. Preserve X-before-Z ordering for legacy travel. Stop at an unverified edge, forbidden medium, frozen boundary or impending interaction and request promotion. |
| Suspended | Frozen region or denied admission. Preserve continuation. No motion, sensing, action clocks or damage. Keep a blocking proxy where needed. Never burn the next eligible tick on catch-up through solids. |

Use server anchor distance with hysteresis, for example enter full at 48 m
and demote beyond 64 m after 30 eligible ticks. Reserve interaction groups
before ordinary candidates, then order by distance bin and persistent ID.
Expand reservation by relative closing distance to the next due cadence.
Respect region eligibility and `CreatureTickAdmission`. A denied request
waits at the last safe point. Promote before validating a distant interaction.
If the group cannot fit, refuse the interaction visibly. Camera distance
only controls rendering.

Demote at a settled, uncommitted boundary after persisting the precise
transition record. Pause outstanding non-kinematic actions by retaining full
tier until safe. Quantize once into coarse units. Restore into scratch on
promotion, reacquire contacts, verify overlap and references, then atomically
exchange representations before the next input. If obstructed, retain the
prior state and request a new route. Neither tier spends the other's tick.
Test that zero-time conversion changes position by at most 1 mm, preserves
velocity, phase and resource bits and emits no duplicate plant or step event.

### Body plan proofs

| Profile and milestone | Modules and mechanics | Required exercise |
| --- | --- | --- |
| Biped player and NPC, A | Two leg chains, pelvis, spine, head/eye, hand sockets. Alternate foot phases by half a cycle. Posture, gait, traversal, surface buoyancy, items and combat selectable independently. | Exchange human and server-generated traces. Fit under cover, wade, swim, climb, carry and recover. |
| Quadruped, B | Four leg chains, spine and head. Fore and hind structural shapes. Walk at quarter-cycle offsets, trot diagonal pairs. Limit torso twist on short turns, adjust fore and hind support heights separately. | Step a bank, traverse a cross-slope, limp, change gait and carry a rider. |
| Swimmer, B | Fish uses trunk, fins and tail. Biped diver uses limbs and the same Buoyancy and Swim modules. Allow pitch, depth hold and manual ascent/descent. Propagate a phase-delayed wave along mapped chains. | Cross the surface with hysteresis, dive against flow, avoid bottom and roof, resurface. Refuse unsupported dry travel on the fish. |
| Flyer, B | Bird uses wings, tail, body, feet and eye. Lift, drag, steering, landing and optional seat share the intent stream. Flap effort and glide phase move the wings independently of clip availability. | Launch, bank, dive, stall, recover, land and lose flight on wing injury under AI, possession and mounted control. |

Use the published water level, actual depth and support to estimate immersed
volume at mapped sample points. Apply upward acceleration proportional to
displaced volume divided by total mass, then subtract gravity and bounded
drag relative to flow. Surface hold targets the profile's equilibrium.
Diving changes the target toward neutral buoyancy. A vertical command
overrides hold and releasing it captures the current depth. Use fish
cruise 3 m/s, a 20-tick tail cycle and a per-segment phase delay. A dry
fish gets grounded collision and a stranded response, never air swimming.

For flight resolve relative airspeed from velocity minus sampled wind.
Apply profile lift and drag curves indexed by squared forward speed and
pitch, bank the lift vector, add bounded flap thrust and gravity, then
sweep. A flap cycle takes 15 ticks. Require clearance and effort for
takeoff, allow glide with zero thrust, cap bank at 55° and turn at 6° per
tick. Below stall speed for three ticks reduce lift and retain limited pitch
control. Recover above 6 m/s for three ticks with functional wings. A disabled
wing removes powered lift, triggers a controlled fall and requests a safe
landing. Use actual support-relative speed for touchdown/stumble. Collision
and resource constraints apply to a mount carrying extra mass.

### Possession, seats and physical animation

A server grant binds source, body ID, epoch and effective tick. Validate
ownership, policy, eye capability, tier and reach conditions. Promote first.
Swap AI and player writers atomically, neutralize prior holds and explicitly
cancel outstanding edges from the previous epoch. Keep momentum, injuries
and committed actions. Send a full baseline to the new owner. On release,
death or disconnect revoke, increment epoch, restore the assigned AI or
safe idle policy and return the player to a validated body. A transfer
cannot leave two sources driving the same channel.

A seat is a typed socket with capacity, reach, allowed profiles, controls,
exit poses and emergency behavior. Reserve by stable request order. Validate
the seat and swept rider clearance, attach at a tick boundary and blend the
visible pelvis over six ticks. The driver sends travel, pace and lift intents
to the mount. Riders retain look, posture limits, their own hands and combat.
Passengers cannot steer. The mount's AI can own unassigned channels only.
Resolve mount root once, derive seat and rider pose, then rider grips and
contacts. Sweep combined clearance and filter internal seat contacts.
Invalidate the pair's navigation envelope on occupancy changes. A normal
dismount tests sorted exits and inherits seat velocity. If blocked, remain
attached and report why. Forced separation uses the last verified free
pose and inherited velocity, then falls or goes down. Disallow cycles and
reserve the entire group during transfer, save and correction.

`Animated → Powered → Partial → Downed → GetUp → Animated` is a set of
allowed transitions, with death terminal in full ragdoll. A shove can
enter Powered directly and return without falling. Derive body masses,
shapes, limits and rest frames from the role map. For each driven joint
apply a bounded spring toward the target orientation minus damping times
relative angular velocity. Weight drive by role, injury and reaction age.
Lower drive on struck chains, preserve support elsewhere and restore over
eight ticks when stable. Enter full passive motion on knockdown or death.

Authority simulates a compact pelvis/trunk, head and selected extremity
proxy with fixed constraints and reduced motors. Anchor remaining gameplay
volumes to those segments by canonical pose. Clients run detailed physical
animation against the interpolated proxy and may blend out secondary motion
at distance. Cosmetic joint impulses never feed navigation, aiming, hit
results or get-up eligibility. After six supported ticks below 0.25 m/s,
test face-up/down orientation, headroom and the swept recovery path.
Blend from settled joints to a supported kneel then stand over 24 ticks,
restoring drive and contacts progressively. Recheck each step. A new
impact, restraint or blocked roof cancels recovery safely. Death never
auto-recovers. Keep eye attachment and bounded comfort motion throughout.

## Authority, network and replay {#body-network}

### Wire contract and prediction

Negotiate a new body-capable protocol at `common/net/ReplicationAdmission.h`
(`ReplicationAdmissionState`, `AdmittedReplicationTransport`). Match rules,
tick rate, precision, body, rig, item and trusted-module digests, allowed
features and policy epoch before spawn. Version the command, snapshot and
delta codecs together, including baseline equality and removal. Keep the
v1 decoder isolated. Refuse incompatible peers before entity allocation.
Bind stable IDs to compact network IDs with generations. Do not assume a
player ID equals a Jolt slot.

Give the new handshake a distinct reliable message tag. Negotiate the body
codec alongside the existing Hello identities and require a positive reply
before sending commands. Reserve separate tags for variable-length body
commands, snapshots and results. Retain the legacy length rule only in v1.
Scope interest around the controlled root and include linked bodies even
when a seat or carry socket is just outside the radius. Reject a group that
cannot fit the bounded baseline. On control change reset the interest origin
and send the entire group.

| Traffic | Authoritative contents | Receiver behavior |
| --- | --- | --- |
| Reliable setup and control | Identity and policy, spawn/despawn, attachment and possession epochs, profile swaps, reset and full-baseline requests, terminal edge results and durable impact events | Apply once in effective-tick order. Keep retransmission and deduplication bounded. Refuse unknown epochs and request a baseline on gaps. |
| Unreliable sequenced input | Current command and two prior tick records, unacknowledged edge IDs, intended tick and last applied snapshot | Server inserts by epoch, tick and sequence. Repeat outstanding edges until receipt or explicit expiry. Deduplicate before simulation. |
| Owner correction | Settled server tick, contiguous resolved input tick, receipt bitmap, command dispositions, state digest, full or lossless delta of canonical body state and required world proxy revisions | Restore exactly, then replay later inputs. Include all motion remainders, support, pending actions, hit ledger, resource, injury, equipment and module state. Missing baseline forces full refresh. |
| Remote snapshot | Tick, baseline, ID/generation, profile, root pose/velocity, support or medium, stance/lean, aim, gait phase/rate, item and reaction | Interpolate continuous values, step discrete state at the stamped tick. Derive clip, IK, masks, sway from replicated phase and profile, and local visual detail. |
| Melee and throws | Action ID, scheme/variant, sector, start tick, phase, warp target, guard/cancel, custody, release and ordered contact event with role, result, severity and impulse | Predict handling and provisional feedback only. Confirm, replace or retract by event ID. Only the server commits hits or creates an owned thrown object. |
| Mount and possession | Source and control epoch, parent and rider IDs, seat, channel grants, attach/detach tick, parent root and inherited velocity | Baseline and correct the entire group at one tick. Derive seat constraints, rider animation and camera locally. |
| Ragdoll | Mode, transition tick, drive mask, compact segment transforms and velocities, impulse role/vector, support, recovery branch and progress | Blend local joints to anchors, rebuild on late join and snap major correction. Never stream skin matrices or every motor. |

Use `FrameDelivery` on GNS and the same transport seam for loopback and
simulation. Preserve reliable control ordering across jitter by message
sequence. Unreliable snapshots delta only against an acknowledged baseline.
A new generation, change of interest or missed parent replaces the affected
baseline. Send parent dependencies together. Use absolute server ticks for
phase transitions. Do not infer a hit from a remote pose.

* **Input admission.** Negotiate a command lead of 0–8 ticks. Reject
  unauthorized IDs, stale epochs, invalid ranges or conflicting duplicates.
  On missing continuous input retain axes for at most two ticks, with zero
  look delta and no synthetic presses, then neutralize. Seal every committed
  tick including gaps. A late unique edge inside its original buffer may
  start at the next legal tick, otherwise return an explicit expiry. It
  cannot rewrite settled world state. Record the actual applied tick. Mark
  acknowledgement after consumption or gap resolution, never on mere packet
  arrival. A gap acknowledgement does not retire an unresolved edge.
* **Prediction.** Keep 128 tick-indexed entries of pre/post state, inputs,
  external proxy versions, profile epoch and provisional event IDs. Run the
  same body solver in an isolated prediction world. Include vertical motion,
  collision, moving support and any owned mount. Approximate unknown remote
  decisions using last confirmed proxies. Never advance world AI or mutate
  durable state during replay. Missing terrain or incomplete dependencies
  suspend dependent prediction while capture and acknowledgement continue.
* **Reconcile.** Compare the saved prediction at server tick S against the
  lossless correction for S. On mismatch restore the whole group, discard
  settled commands, reinsert eligible unresolved edges once and replay
  S+1 through the local frontier with recorded environment revisions. Cancel
  rejected predicted events. Send no new network, audio or resource effects
  while resimulating. Smooth small render residuals over three ticks.
  Teleport, epoch change, history exhaustion or missing revision forces a
  fresh baseline and discontinuity reset. No smoothing through a wall.
* **Remotes.** Sample three ticks behind the newest complete snapshot.
  Interpolate position, shortest rotation and unwrapped gait between
  bracketing ticks. Clamp outside the buffer. Never interpolate through
  relocation, death, ownership change or a different seat. The proposed
  default evaluates contacts at the current authoritative tick for everyone.
  See the [owner choices](@ref body-owner-choices).

The A7.2 overload in `src/luminumbra_server/modes/Replicate.cpp` drives
the admitted endpoints through `NetworkSim`. The CLI keeps its existing
loopback smoke. The fixture carries the entire sorted group, including
next-step impulses, in the existing 4 KiB owner payload. Adjacent history
entries share a boundary and account for the oldest pre-state separately.
An incomplete group or missing replay dependency leaves the published group
intact and requests a full replacement with state acknowledgement sequence
zero. The client adapter in `src/luminumbra_client/player/BodyPredictionHost.cpp`
smooths displacements up to 100 mm only while the presentation path is clear.
These fixture choices leave live authority and saves unchanged.

### Reproduction

The A7.3 server fixture takes a `BodyRecording` before tick one. It uses the
compiled neutral biped and a deterministic patrol. A 24-byte module slice
stores the source ID, policy epoch, first tick of the current control grant
and a running digest of discrete actions. Repeated edge IDs add no action.
It leaves default CLI recording and save authority unchanged. The fixture
pins body, rig, item and module digests through the body Hello codec.
Offsets use signed millimetres relative to the resolved spawn. The bounded
roster names at most 64 owners by typed key and includes initial parent links.

LREC1 version 9 uses authority boot descriptor 2. A tick has at most 128 KiB
of body input and carries one grant per source in increasing source ID order.
Each external source carries up to three canonical intent packets, its resolved
gap length and its late receipts. A late press retains its original deadline
and records any terminal decision reached on the consuming tick. A source
transfer advances the target's control epoch and excludes commands from
before the grant. A policy change advances the policy epoch. AI sources carry
only the digest of the command to recompute. Playback validates the stream
and the grants before world creation, then checks AI on each committed tick.
Version 10 records the elided prefix boundary and digest for diagnostics.

In the two-peer fixture, the lower client ID owns the first external typed
key at boot. Peer slots stay separate until both commands are available.
Only the settled result reaches the recorder, in source order. Client ID,
lookahead and arrival order are absent from the consumed set.

Project canonical bodies sorted by typed ID into the entities check alongside
avatars, including authority digests, action queues, control links, motion,
contacts, resources and compact reactions. Give persistent creatures the
same state projection in ecology and region digests. Hash shared relations
in stable parent order. Exclude device IDs, visual joints, telemetry, camera
smoothing, packet arrival order and local feedback. Preserve old projections
when body participation is absent.

Bridge `PlayerReplayInputFrame` wishes, pace and edges through a transition
fixture. Compare `PlayerReplaySnapshot` fields that remain meaningful at
matching fixed boundaries. Old frame data cannot reconstruct unknown aim,
delta times or mode changes. Reject incomplete imports for authoritative
playback. Retain offline diagnostics with their original declared semantics.

For body sessions allocate a new LREC1 complete/suffix version pair with
a versioned boot descriptor carrying profile and dependency identities,
initial roster and policy. Keep versions 3–8 frozen. Advance
`AuthorityBootDescriptor::kVersion` for the new layout. Record exactly one
length-bounded input set per consumed tick, sorted by source, with resolved
gaps, accepted external commands, late-edge decisions, control transfers
and dev epoch changes. Record AI intent digests for comparison and recompute
AI from the boot state. Never inject both AI output and its decisions.
Validate before boot, replay through the same input stage, compare region
schedule, entities, other sub-hashes and terminal checkpoint. Refuse a
suffix as a standalone boot, a missing tick or a changed digest. Keep
lockstep input ordering and confirmation separate from predicted snapshot
transport. Exercise the same body codec under both where enabled.

## Replacement and continuation {#body-migration}

**No revision changes in this lane.** At implementation review, re-read
the constants on the shipping base. Allocate the next free values at each
actual compatibility boundary. Milestone numbers and revision numbers are
independent.

1. **Characterize and isolate.** Capture walking, blocked stand, jump,
   analog, capture quarantine, noclip, spawn, save and server fixtures.
   Adapt legacy frames in an isolated comparison host. Never run both
   controllers against the live world. Add neutral common state, rig and
   profile registries before enabling authority.
2. **Replace.** Route local, dedicated and integrated hosts through one
   fixed-tick body stage. Replace frame movement, camera writes and server
   wish shortcuts. Move input dispatch, photo/exposure, codex, farming,
   debug and profiling consumers to explicit client adapters. Preserve
   `user.controls.*` keys, `ProfileDriveNoclip` behavior and anchor semantics.
   Permission-gate Noclip as a free camera with vertical motion and scroll
   multiplier. Return to Walking only at validated feet. Deny gameplay
   interaction while detached. Keep legacy decoders separate from drivers.
3. **Cut over in A.** Remove the old `PlayerController` class, singleton
   stepping and all live callers once biped, replay, save and prediction
   proofs pass. Migrate avatar callers to keyed body handles. Keep only
   required compatibility readers and test fixtures. Verify one owner,
   one integration, one stamina debit and one snapshot under every host.
   B adds profiles and modules to this path.
4. **Restore before movement.** Validate identity and bounds in scratch.
   Restore terrain, rigid references, bodies, controller state, then
   cross-body links and support. Validate parent graph, ownership, profile
   digests and clearance. Publish the complete roster atomically. On refusal
   preserve the prior world, allocator, journal and controls. Reset transient
   network epochs and interpolation on a fresh join. Exact offline continuation
   retains pending simulation commands and phase clocks.

| Compatibility surface | Scope of future change |
| --- | --- |
| Authority | Bump `SimulationIdentityValues::kAuthorityRulesRevision` in `common/core/SystemConfig.h` for each landing that changes compiled authoritative rules or membership, including enabling the shared solver and later physical creatures. Bind effective body configuration to `SimulationIdentityValues::ComputeIdentityForRevision` in `common/core/SystemConfig.cpp`, admission, replay and save checks. Update reviewed fixtures explicitly. |
| Ordinary spawn | Retain standing-eye legacy decoding using the original height even when the new rig differs. Preserve feet, derive the new eye after admission. Never persist bob, lean, camera boom or current crouch eye as spawn. An anchor-only world gets a validated idle default profile if its existing compatibility checks permit. |
| Exact player/avatar state | The legacy flags cannot carry action, gear, support and module continuations. Allocate the next controller scalar version in `common/systems/PhysicsSystem.cpp`, `ControllerSchema`, retaining precision tagging and old readers. Use stable body IDs and bounded canonical state in the player/avatar record. Keep the rigid `kOwnerVersion` unchanged unless its own payload changes. Advance `Persistence::OwnerContinuation::version` only for an altered outer layout, with `ValidOwnerContinuation`, `EncodeOwnerContinuation` and `DecodeOwnerContinuation` in `common/persistence/WorldPersistenceRoundtrip.cpp` updated together. |
| Creature participation | Preserve the v1 Controller boolean contract. For B add a separately versioned body component under a new `kCreatureSchema` when durable profile, tier, motion, injury, possession, seat or proxy data is needed. True means participating even while coarse, requires LocomotionState and the matching continuation. False and missing legacy metadata never infer participation. Preserve exact f32 bit fields and check agreement with the canonical projection. No saved transient avatar index. Budget the new component independently of v1 stamp allowances. |
| Transaction and identity | Use `common/world/GameSession.cpp`, `PrepareCreatureSave`, `SaveWorldStateToImpl`, `CaptureOwnerContinuation` and `AdoptPreparedWorld` with the indexed snapshot and undo journal. Include the new projection in region and ecology validation. Keep player records and shared creature IDs distinct, refer to parents by typed ID and never serialize a live connection as ownership. Preserve disabled-path bytes apart from explicitly revised identity. |
| Unrelated formats | Leave `common/persistence/WorldSaveService.h`, `WorldSaveService::kContainerVersion`, `kIndexedMetadataVersion` and `kTerrainGenerationRevision` alone for controller-local changes. No blanket world upgrade, obsolete save support, terrain, chunk or clip revision follows from body work. |

Declare the save policy at session creation. In a spawn-only session,
record the standing anchor while walking or the camera anchor in Noclip.
Refuse a save that would strand a durable seat, carried object or shared
action. A session promising controller continuity must enable exact owner
capture and use the stable player entry in the body registry. A missing
entry or failed capture refuses the transaction. Never silently fall back
to an anchor.
On exact reload the controller record takes precedence over the anchor.

Exact state includes momentum and residuals, posture, support history, gait,
stamina/fatigue, injuries, equipment and custody IDs, feature slices, queued
edges, current actions, spent costs, hit ledger and pending impulses. B adds
tier transition, medium and flight state, possession/seat graph and simplified
ragdoll anchors, velocities, motor weights and get-up progress. Persist
contact caches only where they influence the next tick. Keep clips, full
visual poses and local preferences out. Never overwrite a legacy save on
read. Refuse unsupported future, corrupt, identity-incompatible or ambiguous
exact continuations separately. Conversion scope is an owner choice below.

## Count budgets {#body-counts}

These are proposed upper bounds for initial fixtures and profile admission.
The existing physics limits in [engine evidence](@ref body-engine-evidence)
remain hard ceilings. Report attempted, accepted, rejected and peak counts
with the responsible body, tick and profile. No duration enters a verdict.

| Scope | Bound and overflow behavior |
| --- | --- |
| Session | Share 64 covered character owners and 128 columns across all kinds. Retain 8,192 terrain slots. Reserve parent groups as units. Defer a promotion that cannot fit. Count each rigid proxy that uses a Jolt slot separately. |
| Profile and input | ≤32 active modules, 16 queued edges per body, eight new edges per command, ≤256 encoded bytes per command. Reject over-limit declarations before use. Emit explicit backpressure or refusal for excess input. |
| Movement per full body per tick | ≤8 structural shapes, four slide/step solver passes, 64 world casts including posture and traversal, 16 environment probes, 128 distinct collision candidates and 64 dynamic neighbor pairs. Stop safely on exhaustion. Reserve tests for dense corners. |
| Pose and interaction | ≤48 gameplay frames including sockets, 32 hurt shapes, four held solids, four sweep subintervals per release tick, ≤16 held-volume casts and 128 candidate shape pairs per active item. Reject excess pose complexity, never skip blockers. |
| Physical animation | ≤6 server proxy segments and five powered links per reacting body, four solver passes. ≤24 detailed client segments per nearby ragdoll and eight detailed ragdolls per view. Degrade distant visual motors first. |
| Rendering | Within a shared 32 detailed rigs per frame including the owner, ≤256 palette entries per near rig, ≤64 mid and ≤24 far retained joints, or a proxy. Four pose layers, up to eight IK chains with four passes each per detailed rig. Cap contact events once per foot per cycle. |
| Network | ≤128 owner history ticks, ≤32 remote snapshots, ≤4 KiB canonical owner state per body, ≤256 bytes per remote body record and ≤32 visible body records per snapshot page. Use deltas and bounded pages within negotiated transport limits. Reject incomplete groups. A 128-entry state ring alone costs at most 512 KiB per predicted body. Account input, proxy and event storage separately. |
| Continuation | Respect `common/world/PlayerAvatar.h`, `PhysicsOwnerState::kMaxBytes` (64 KiB), and `common/systems/PhysicsSystem.h`, `kOwnerContinuationPayloadBytes` (1 MiB), `kOwnerContinuationRecordBytes` (1,536 KiB). Preflight actual encoded totals and reject excess before publication. Propose ≤4 KiB per new creature binary state. Check encoded byte/node totals separately and retain `common/ai/CreaturePersistence.h`, `kMaxCreatures` (16,384). |

## Four proofs {#body-proofs}

Run deterministic gates twice with a pinned build, seed, effective profile,
rig, geometry and input digest. Permute storage and job completion, compare
debug/release where supported and report the first differing tick, body,
field and event. Review fixed expected values independently of production
evaluation. Reject missing, empty, non-finite, stale or incomparable results.
For each defect keep a failing old-path reproducer and rerun the exact case
on the correction. A deliberate mutation must trip the named detector.
Do not regenerate expected results in CI.

1. **Feel.** For Balanced, Agile and Milsim replay 60 ticks each of rest,
   full walk, brake, sprint, reversal, low ceiling and lean on both input
   adapters. Assert every knot and intermediate rounded speed, integrated
   distance, first response ≤1 eligible tick, yaw ramp/cap, posture endpoints,
   stamina and loaded variants. Cross all three melee schemes with every
   preset. Assert exact start/end ticks, last legal and first illegal
   buffer, cancel, guard, morph, combo and riposte edges. Mutate a knot,
   delay a legal press and move a release boundary by one tick.
2. **Cross-body conformance.** Run biped player and NPC in A and all plans
   in B on the same slope, stair, moving platform, waterline, ledge,
   low ceiling, wall, thin obstacle and opposing-body course. Probe the
   limit and just outside each declared capability. Unsupported modes must
   refuse without displacement through an obstacle. Include a 10 mm wall
   crossed by a full-speed proposal and an intermediate rotating socket.
   Require zero through-crossings, ≤2 mm residual penetration, ≤2 mm peak
   drift over 120 idle supported ticks and resumed progress within two
   eligible ticks after clearing a blocker. Test contact identity, repeated
   tier/LOD changes, absence of clips and save/reload in each committed
   state. A disabled sweep, doubled integration or perturbed foot must fail.
3. **Prediction soak.** Use a headless server and four simulated clients
   for 3,600 committed ticks per seed (17, 41, 97). Shard by seed and
   `NetworkConditions` tuple (one-way delay ticks, jitter ticks, loss one
   in N) of (0,0,0), (2,1,20) and (5,2,10). Include retries, reordered taps,
   moving supports, combat, late join, epoch changes and B seat/knockdown
   events. For the three tuples respectively, use command leads of 0, 3
   and 7 ticks. Predict immediately on input. Align by intended simulation
   tick when comparing with the server. Include a final 30-tick neutral
   period with delay, jitter and loss disabled. Log pre-correction 3D error
   at the same server tick for every complete owner baseline. Require static
   unobstructed zero-loss error ≤1 mm. Under impairment require p99 ≤0.50 m
   (nearest rank) and maximum ≤2 m on the pinned course, zero outstanding
   corrections after 30 clean drain ticks,
   exact final authoritative state, zero duplicated effects, lost receipts
   or unauthorized hits and history within budget. Count every intentional
   reset separately against the scripted list. No unscripted resync or
   missing samples may hide drift. Drop a baseline, omit vertical replay
   and duplicate an edge as negative controls. Replay the applied stream
   to identical server checkpoints for each run.
4. **Native visuals.** Extend `client/core/scenarios/SkinnedMeshVisualSmoke.cpp`,
   `SpawnSkinnedMeshVisualEntity` and `AnalyzeSkinnedMeshCaptures` with
   fixed-tick native `--hidden-window` captures and reviewed references.
   Pair eye and observer views of stance, peek, ADS, carry, wall stop,
   traversal, planted feet, LOD, swim, flight, mounting, partial reaction,
   knockdown and both get-up orientations. Require matching role overlays,
   visible body and shadow, unobstructed eye, correct hands and attachments,
   no extra limbs or one-frame pose resets. Check projected socket error
   ≤2 pixels at pinned resolution and stance drift/ground error ≤2 cm over
   two strides at four pose samples per tick. Deliberately offset a socket,
   hide the body and duplicate a contact. Record frame IDs, camera, driver,
   input digest and reviewer verdict. Native visual verdicts cover appearance
   only. No timing or comparative A/B evidence is required here.

## Risks and mitigations

| Failure | Containment and evidence |
| --- | --- |
| A render-frame or legacy avatar path moves a body twice | Enforce one writer per tick, instrument owner visits, run integrated, outer-host, no-creature and retry cases. |
| Jolt contacts diverge across builds or at large coordinates | Use local query frames, fixed candidate ordering and pinned proxy inputs. Compare isolated scenes and full checkpoints. Refuse unqualified precision pairs. |
| A skin, optional clip or native extension changes reach | Pin authority curves and roles independently, restrict native trust, replay against missing and swapped cosmetics. |
| A thin obstacle, missing column or query overflow permits tunnelling | Certify swept clearance, reject uncertain motion, count refusals and exercise maximum displacement with partial coverage. |
| Tier changes erase injuries or duplicate hits | Transfer one canonical record at a settled boundary, reserve coupled groups and compare before/after hashes and event IDs. |
| Prediction conceals delayed commands or duplicate rewards | Separate tick and edge receipts, preserve an idempotent ledger, verify affected events and pre-correction errors under loss. |
| An active ragdoll disagrees with the visible contact | Match proxy landmarks and drive masks, limit visual divergence and show authoritative overlays in review captures. |
| Producer clearance or a preferred clip is unavailable | Keep all four body plans usable with generated fixtures. Qualify optional content independently after licence approval. |

## Owner decisions {#body-owner-choices}

The owner selected every recommendation below on December 14, 2026. They set
the default fixtures. They do not authorize asset distribution.

| Decision | Options | Selected and consequence |
| --- | --- | --- |
| Default feel for an unconfigured composed game | Balanced, Agile or Milsim | **Balanced.** Preserve immediate response while leaving room for stricter and faster servers. Keep all three CI oracles. |
| Default scheme when Melee is enabled without a mode choice | Directional, five-way or light/heavy | **Directional.** Exercise the full steering and interrupt model on the main fixture. Expose the other two as equally supported server choices. |
| Network contact time policy | Present authoritative tick, or bounded historical validation of up to three ticks for all relevant proxies | **Present tick.** Keep moving cover, rider groups and guards coherent. Historical validation would require a versioned world, pose and policy history plus fairness fixtures. |
| Transition for already supported worlds with an exact legacy controller payload | Refuse incompatible exact continuation with a diagnostic, or provide a separately reviewed offline copy conversion with explicit reset of unrepresentable action state | **Refuse incompatible exact continuation.** Preserve original data and exactness. Anchor-only admission remains subject to existing identity checks. Neither option revives obsolete worlds. |
| Driver disconnect while mounted | Immediate safe AI takeover, or reserve the seat for 30 ticks under neutral control before AI takeover | **Immediate safe AI takeover.** Revoke the epoch, brake or seek a safe landing and let a reconnect request a fresh grant. |
