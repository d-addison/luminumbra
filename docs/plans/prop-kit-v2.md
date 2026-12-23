# Prop kit v2 for Astra

**Milestone 18 • R&D and proposed engine contracts.** Start with the
[producer answers](@ref prop-answers), then use the
[implementation plan](prop-kit-v2-tasks.md). This document authorizes no
runtime, schema, save, protocol or content change. All detector names,
new records, tolerances and capacity allocations below are design targets.
Native timing and measurement evidence belong to v0.8.0.

| Reader | Start here |
| --- | --- |
| Producer | [Admission](@ref prop-admission), [frames and clips](@ref prop-frames), [material rows](@ref prop-materials) and [feel fixtures](@ref prop-feel) |
| Simulation and game integration | [Mechanisms](@ref prop-machines), [interaction](@ref prop-actions), [destruction](@ref prop-break), [save and replication](@ref prop-state) and [mods](@ref prop-mods) |
| Presentation and qualification | [Rendering](@ref prop-render), [audio](@ref prop-audio), [bake and scale](@ref prop-bake) and [village proof](@ref prop-village) |

## Decisions in force

* Every exported object can stand on a bench and enter the world. Dressing,
  doors, hatches, levers, containers, ambient machinery and optionally
  destructible assemblies share one part model. Support biome and culture
  rules, hand-authored scenes, player builds and mods. A surface binding
  alone is a material reference. Any actual object used for scatter, gear,
  food, fauna or a surface sample also gets a public placeable part.
* Banso owns its private generator. All production Blender models, shared
  parts, mappings, names and lore belong to `luminumbra-game`. Publish MIT
  kits as its immutable parts releases. Keep engine tooling, generic contracts,
  validators, synthetic fixtures and independently reviewed SHA-256 pins here.
  Follow the [ownership boundary](../engine-game-boundary.md) and
  [asset acquisition policy](../game-assets.md). Empty engine hosts must
  work without the game. A composed world that requires missing content
  must refuse before replacing the live session.
* Compile one manifest into an immutable **authority package** for server,
  replay and prediction and a **presentation package** for drawing and sound.
  A server needs no meshes, textures, audio device or Blender. Mesh LOD, skin,
  compression, camera and voice selection never decide existence, contact,
  wear or inventory. Every committed change has one durable identity, a
  reproducible transition and a feedback binding.
* The village is the first combined proof. Scale only after it passes. Plan
  for roughly 13 kits including ten culture sets of about 22 objects each,
  food, medical and shared sets, plus fauna, about 280 objects in total.
  Counts below are starting engineering limits except where identified as
  owner requirements. The [owner decisions](@ref prop-open) on game
  policy and rollout do not change the producer contract.

## Engineering evidence {#prop-evidence}

These are observations at `693f7e611f` unless a branch is identified.
`common/`, `client/` and `server/` abbreviate `src/luminumbra_common/`,
`src/luminumbra_client/` and `src/luminumbra_server/`. Paths and symbols
in this section are the integration points for the proposals that follow.

### Admission, authoring and import

| Source and symbol | Constraint on the design |
| --- | --- |
| `docs/schemas/asset-kit.v1.schema.json`, `properties.parts.items` and `$defs.id`. `client/app/WorldContentKit.cpp`, `Fields`, `LoadParts`, `ResolveBiomes` and `LoadWorldContentKit` | Closed v1 accepts surface and scatter, versions 1, unique sounds, one to four contiguous levels and exact GLB bytes. It joins the ordered biome mapping to a reviewed digest. `client/app/WorldContentKit.h`, `WorldContentKit` returns metadata. A prop must not need a fictitious biome join. |
| `tools/assets/acquire.py`, `MAX_PACK_BYTES`, `validate_pack`, `extract_verified` and `install`. On `feat/parts-library-2370` at `38fcfbb96c`, `tools/assets/parts_library.py`, `release_url`, `catalog`, `extract` and `admit` | Acquisition bounds packed and expanded bytes. The branch checks game release identities, manifest and GLB inventories and offline readback. Give v2 its own bundle reader and keep the v1 inventory closed. |
| `tools/blender/export_receipt.py`, `load_receipt` and `tools/blender/check_export_parity.py`, `check_outputs`, `check_run` and `compare_runs` | Use [export qualification](@ref atlas-producer-qualification) for two runs per role and profile, independently pinned exporter identities, transforms, bindings and decoded bytes. Qualify new profiles separately. An exporter receipt cannot establish runtime appearance. |
| `tools/blender/validate_glb.py`, `parse_glb_bytes`, `Validator.validate`, `_validate_extensions`, `_validate_primitive`, `_validate_skin_profile`, `_validate_animations` and `MAX_JOINTS_PER_SKELETON` | One embedded buffer, indexed triangle lists, static or wholly skinned, one skin for the latter, four influence lanes, 128 joints. The validator walks extension declarations and nested extension dictionaries, rejects morph targets and checks animation paths. It supplies no joint semantics for extras. |
| `common/authoring/PrefabRuntime.h`, `PrefabNode`, `PrefabDraw` and `PrefabNodeComponent`. `PrefabAsset.cpp`, `PrefabAsset::Load`, `PrefabScene.cpp`, `PrefabScene::Replace`, `PrefabDigest.cpp`, `Detail::Sha256` and `PrefabValidation.h`, `Detail::Identifier` in that directory | [Compiled prefabs](../compiled-prefab-runtime.md) provide pinned generations, node identities, multiple draws, affine placement and candidate replacement. Their identifier grammar is broader. Reuse the ownership and validation pattern, with a stricter part grammar and rigid moving frames. `tools/blender/authoring/extension/recipes.py`, `RecipeSession.plan` and `apply` model [reviewed ID repairs](../authoring-recipes.md), independent of published ID retirement. |
| `tools/asset_processor.cpp`, `CollectStaticInstances`, `AppendStaticPrimitive`, `process_gltf_checked`, `ImportSkeleton` and `PrepareAnimationClips` | [Static import](../static-mesh-import.md) bakes scene transforms into combined geometry and refuses unskinned animation. A flat LMSH cannot preserve pivots. `common/animation/SkinnedMeshFormat.h`, `kMaxJointsPerSkeleton` allows 256 internally. Keep the stricter input limit including helper ancestors. |
| `tools/morph_asset_processor.cpp`, `process_morph_gltf_checked` and `common/animation/MorphMesh.h`, `MorphMeshAsset` and `EvaluateMorphMesh` | The separate [LMOR path](../static-morph-assets.md) handles one static instance and primitive, 1–64 ordered position/normal targets and CPU evaluation. No colour attribute or animated weights. `tools/asset_processor.cpp`, `process_material_texture_with_cutoff` and `WriteLtex` provide the [texture policies](../texture-import.md) for colour, normals, linear maps and cutout mips. |

### Simulation, storage and transport

| Source and symbol | Constraint on the design |
| --- | --- |
| `common/core/SimulationClock.h`, `kCanonicalTickRateHz`. `common/world/GameSession.cpp`, `GameSession::TickSimulation` and `StepHostPhysics`. `server/ServerWorldRunner.cpp`, `RunFixedTicks` | Coordinate host physics and session ticks at 30 Hz. Introduce a single preparation barrier across host modes. The [body design](@ref body-rig) and [seat plan](@ref body-creatures) are proposed interoperability contracts, including metre frames, semantic roles and [shared limits](@ref body-counts). |
| `common/systems/PhysicsSystem.cpp`, `kPhysicsCapacity`, `PhysicsSystem::startup`, `update`, `create_dynamic_sphere` and `capture_body_owner`. `PhysicsSystem.h`, `kTerrainBodyHeadroom`, `prepare_simulation_collisions`, `kSimulationOwnerBudget`, `kSimulationColliderBudget` and `kMaxRestoredBodies` | Jolt has 10,240 slots, 8,192 terrain headroom, a 64-character/128-column preparation horizon and a 128-body restore bound. Dynamic sphere continuation and contact capture do not qualify arbitrary constrained compounds. [Startup ownership](../jolt-startup.md) covers initialization. Test solver and restore determinism separately. |
| `common/game/ItemCatalogue.h`, `ItemTypeId`, `ItemDefinition` and `ItemRender`. `ItemCatalogue.cpp`, `ItemCatalogue::ValidateGameAdmission` | Exact name bytes hash to a 32-bit type. A render `model_id` names a pinned kit part as `<kit key>:<part id>`, and admission refuses a malformed ID, an unpinned kit or an unknown part. Keep types distinct from instance IDs and make the new game-to-part join explicit. |
| `common/systems/FarmingSystem.h`, `FarmingController::seeds` and `harvests`. `common/components/ForagingComponents.h`, `FoodSourceComponent`. `common/world/GroundObjectStore.h`, `GroundObject` and `GroundObjectStore::kSchema`. `common/world/GameSession.cpp`, `SpawnGroundObject` and `AdvanceGroundObjects` | Counters, food sources and regional drops with type, payload, millimetre position, age and settled flag supply no general slot or container transfer model. Add a custody ledger. Do not overload payload or spawn a second item for presentation. |
| `common/world/ActiveRegionLedger.h`, `allocate_persistent_id`, `kPersistentIdLimit`, `RegionSchedule::due` and `OwnershipProbe`. `common/components/SimulationIdentityComponent.h`, `SimulationIdentityComponent` | Use the persistent namespace below 2^63 and scheduler ownership in [active regions](../active-regions.md). `common/ai/CreaturePersistence.h`, `kCreatureSchema`, `ValidateCreatureSnapshot`, `ApplyCreatureSnapshot` and `CreatureRegionProjection` separate [durable identities and reference restoration](../creature-entities.md) from live handles. |
| `common/persistence/SaveTransaction.h`, `SaveTransaction`, `kSnapshotIndexSchema` and `kMaxSnapshotIndexBytes`. `SaveTransaction.cpp`, `member_path_allowed`. `AuthorityContributor.h`, `AuthorityContributorRegistry` and `ComposeWorldHash` in the same directory | The snapshot member allowlist and bounded index need explicit integration. Use a separate versioned prop member and canonical hash contribution. `common/persistence/WorldSaveService.h`, `WorldSaveService::kContainerVersion`, `kIndexedMetadataVersion` and `kTerrainGenerationRevision` distinguish unrelated format changes. |
| `common/core/SystemConfig.h`, `SimulationIdentityValues::kAuthorityRulesRevision` (18) and `kNonRegionalAuthorityRulesRevision` (17). `SystemConfig.cpp`, `EffectiveAuthorityRulesRevision` and `ComputeIdentityForRevision` | Check both simulation modes at landing. `common/replay/ReplayStream.h`, `PlaybackVersion` and `kLrec1WeatherElidedVersion` illustrate explicit replay variants. Do not assign future numbers from milestone numbers. |
| `server/modes/Replicate.cpp`, `RunReplicate`. `common/net/ReplicationEndpoint.h`, `ReplicationServer::SetAoiChunkRadius` and `BroadcastSnapshot`. `common/net/ReplicationDelta.h`, `MakeSnapshotDelta` and `TryApplySnapshotDelta` | The loopback smoke uses chunk interest and acknowledged snapshots. `common/net/ReplicationProtocol.h`, `kReplProtocolVersion`, `ReplEntityState` and `SnapshotMsg` carry a 32-bit ID, position, yaw, flags, type, animation bytes and removals. They cannot encode full prop continuation. |
| `common/net/LockstepSession.h`, `HelloMsg`, `HelloMatches` and `kLockstepProtocolVersion`. `common/net/ReplicationAdmission.h`, `ReplicationAdmissionState`. `common/network/NetworkStateHash.h`, `BuildNetworkStateHashFixture` | Handshake compares simulation and preset identities. Add prop compatibility before baseline installation and extend hash fixtures independently of wire quantization. |
| `common/mods/ModManifest.h`, `ModTier` and `ModVersionMatches`, `ModDependencySolver.h`, `ModPackage` and `ModDependencySolver::Solve` | Reuse SemVer ranges, verified content hashes and deterministic dependency order for data and script tiers. `common/scripting/LuaState.cpp`, `LuaState::Impl` and `LuaState::Evaluate` expose a [persistent Luau evaluation environment](../scripting.md) with just two field sampler entry points. `SimScriptHost.h`, `SimScriptCall::consume` and `SimScriptHost::Run` stage fuelled calls. `SimCommandBuffer.h`, `append_atomic` and `kMaxCommands` bound publication to 256. These helpers do not meter an interpreter. |

### Fields, rendering and audio

| Source and symbol | Constraint on the design |
| --- | --- |
| `common/world/MaterialRegistry.h`, `MaterialRegistry::Register` and `Resolve` | Terrain palette IDs are bytes with 0–7 reserved. Join through an adapter. Never assign one terrain byte per prop finish. |
| `common/systems/` headers `WindFieldSystem.h`, `SampleWind`, `WeatherSystem.h`, `SampleAt`, `AetherFieldSystem.h`, `SampleAether` and `WaterSystem.h`, `UpdateRegionalFromSimulation` | Freeze field inputs at one tick boundary. `common/components/CombustionComponents.h`, `BurnState` and `CombustibleComponent` supply unburnt/burning/burnt and integer fuel, moisture and burn ticks. `common/systems/FireSpreadSystem.h`, `RunFireSpreadOnTick` and `common/components/LightingComponents.h`, `PointLightComponent` separate spread and light presentation. |
| `common/systems/SHIELD_WorldSystem.h`, `PrepareTerrainVoxelEdit`, `EditTerrainVoxel` and `SetVoxelEditObserver` | Prepared spherical edits require full signed-distance data and couple the water bed. `common/world/FarEditedBake.h`, `ComputeFarEditedAffectedSet` and `BakeFarEditedTiles`, and `common/world/FarAuthorityOverlay.h`, `EncodeFarOverlay` and `FarBakeDue` provide a [derived overlay](../far-authority-overlay.md). Keep cuts in terrain authority. |
| `client/rendering/passes/FoliagePass.h`, `kMaxInstances` and `kMaxCandidatesPerChunk`. `client/rendering/TreeLod.h`, `SelectTreeLod`, `OctaImpostor.h`, `OctaTileDirection` and `ImpostorBake.h`, `BakeTreeImpostorAtlas` | Bounded instancing and distance selection are useful patterns. The tree bake uses a GL context and tree inputs. Generalize the view grid into an import service. `client/rendering/FarWorldSessionController.cpp`, `Attach`, `Request` and `PlanAdmission` inform the [immutable near/far handoff](../far-world-horizon-v2.md). |
| `client/rendering/passes/GlassOitPass.h`, `GlassOitPassInput`, `execute_accum` and `execute_resolve`. `res/shaders/lighting_pass.frag`, `main`, `authored` and `emissiveIntensity` | Weighted blended glass takes pane items. The authored lighting branch zeros the emissive LUT term. Neither proves imported glass meshes or authored emission. Require readback and close-up image evidence. |
| `common/components/AudioComponents.h`, `AudioSourceComponent`. `client/audio/MiniaudioManager.cpp`, `PlayEvent` and `PlayOneShot`, `AudioPropagationSystem.cpp`, `CalculatePropagation` and `CalculateReflectionPaths`, `AudioSpatialCluster.cpp`, `CalculateBatchedOcclusion` and `EnvironmentalAudioSystem.cpp`, `PlayFootstepSound` and `ApplyBiomeReverb` | Event handles, propagation, cluster occlusion and environmental playback are distinct seams. `common/systems/PhysicsSystem.cpp`, `get_material_audio_absorption` is a scalar lookup. Route prop hits to bands. Respect `client/core/RuntimeScenarioConfig.h`, `RuntimeScenarioConfig::audio_playback_enabled` and [device and null policy](../audio-release-policy.md). |
| Related work on `feat/part-acoustics-2247` at `4812bd1430`, `docs/schemas/part-sound.v1.schema.json`, `properties.bindings`, `client/app/WorldContentKit.cpp`, `LoadPartSounds` and `client/audio/MiniaudioManager.h` and `.cpp`, `kLogicalLimit`, `kRenderLimit`, `PlayPart` and `SelectSpatialVoices` | The branch joins surface/contact and scatter/rustle to spatial bank events with 1,024 logical and 64 rendered sources. Keep this adapter separate from the richer prop binding. Do not assume either branch has landed. |
| `common/simulation/SimBudgetTelemetry.h`, `WorkItems` and `test/common/DeterministicWorkBudget_test.cpp`, `DeterministicWorkBudget` | Extend [count qualification](../deterministic-work-budgets.md) with exact counter sets, populated controls, drain and idle checks. Use the route and attribution discipline of the [performance guide](../performance.md). |

## Producer answers {#prop-answers}

These eleven interface choices are the proposed handoff. Sizes are binary.
The producer baseline in the brief is an input to this design.

### 1. Placeable kind and bench

Publish `luminumbra.asset_kit.v2` with `kind=placeable`. Require
`item_origin`, `bench`, `footprint_xz_m`, `contact_hull_xz_m`,
`contact_centroid_m` and `support_normal` even for held-only views,
dressing and reusable standalone parts. Keep the item pivot for storage.
The bench is the public resting frame. The [frame tests](@ref prop-frames)
also run on unarticulated objects. No fracture or special verb is required.

### 2. Articulation without skinning

Use a separately hashed `luminumbra.prop_rig.v1` JSON sidecar. Supply
uniquely named carrier/pivot empties and child meshes in an unanimated static
GLB, with rest transforms intact. Ordinary glTF `extras` are not extensions.
The recursive `Validator._validate_extensions` check in
`tools/blender/validate_glb.py` can still find an extension dictionary inside
them. Ignore benign extras as metadata and never interpret them as joints,
events or emission. A closed, pinned sidecar survives re-export and supports
headless validation. Split genuinely deforming pieces into separate skinned
GLBs attached by roles. Never mix profiles within a file.

### 3. Static morphs

Yes, through explicit `static_morph` admission. Dispatch before ordinary
primitive validation to a dedicated LMOR-compatible validator sharing common
buffer, extension and index checks. Keep the ordinary validator strict.
One indexed primitive per morph piece per LOD, dense float base position,
normal and UV0, 1–64 position and/or normal deltas matching vertex count,
no animation, skin, vertex colour or sparse accessors. Supply stable target
IDs in identical order across levels, default weights and bounded recipes
for bites, portions, growth, freshness or fit. Never simplify or weld across
target streams. Use the mask texture for this profile. The server stores
portion, growth or fit state, never evaluated vertices. A changed physical
envelope requires an explicit proxy/mass variant and clearance check.

### 4. One physical material

Every primitive and contacting proxy subshape binds exactly one
`physical_material_id` from the same pinned registry. A surface is a uniform
material region. Split a heterogeneous contact shape or provide a disjoint
face-to-surface map with total coverage. Render variants refer back to that
row. [Material resolution](@ref prop-materials) controls all responses.

### 5. Proxies and mass

Per object in any simultaneous configuration allow **8 structural solids**,
**32 query-only shapes** including interaction sensors and damage regions,
**8 independently moving rigid bodies** and **7 physical links** in a rooted
tree. Use local boxes, spheres and capsules first, then up to 4 convex hulls
within the 8, ≤32 vertices and ≤60 triangular faces each. No dynamic triangle
soup or required organic decomposition. Supply `mass_g` as a positive integer,
centre of mass, role shares and bounds. Reject a ninth solid. A large
structure is an assembly of independently identified placeables charged to
one support and simulation budget.

### 6. Glass and emission

Commit to **real alpha blending** for glass at every distance. Export core
`alphaMode=BLEND` and base RGBA, with sidecar optical properties. Emission
uses a hashed mask and `luminumbra.emission.v1` companion. No glTF extensions.
Pixel tests in [surface rendering](@ref prop-render) and native close-up review
must confirm both before approval. This is a specification, with no claim
that either imported path has passed yet.

### 7. Impostors

Ship four mesh LODs and **zero impostors**. Engine import bakes octahedral
atlases from LOD3 and resolved materials for every placeable, including mod
content. The engine adds the LOD4 tail itself; producers need not ship it.
Geometry remains available for states an atlas cannot represent.
See the [bake contract](@ref prop-bake).

### 8. Masks and stamps

Reserve linear RGBA in that order for **wind compliance, wetting affinity,
detail weight and translucency**. Export a UV0 mask texture now or
`COLOR_0` when available, one source per draw. Keep base alpha free for
opacity, ARM for occlusion/roughness/metalness and emission separate.
Provide ordered decal and mask stamps, including trade marks and repairs,
without duplicating the culture trim atlas.

### 9. Offline parity

Ship a versioned standalone engine SDK checker with the actual admission
library, GLB profiles, schema bundle, compilers, readback, reference baker,
diagnostic catalogue and synthetic fixtures. Run on an exported directory
or release set from any clean location, offline, with no engine checkout,
Blender or client. [Parity evidence](@ref prop-admission) includes negative
cases and byte comparisons. A schema-only pass is insufficient.

### 10. Stable IDs

Freeze `^[a-z][a-z0-9_]{0,63}$` for kit IDs and local contract IDs.
Qualify references as separate `kit_id` and `id` fields. Keep opaque,
wordless identities independent of display names, language, version, shard
and array order. The producer owns a reversible hyphen-to-underscore map
with an explicit reverse ledger. Reject collisions before export, including
an existing underscore that aliases a converted hyphen. Never recycle a
retired ID. Display names and aliases belong to the game registry.

### 11. Splitting kits

**Yes.** Split one logical kit into up to eight immutable ZIPs, each ≤512 MiB
packed **and** ≤512 MiB expanded, checked separately. Bound one set to 4 GiB
expanded. Publish a small pinned set index alongside the archives on the
same game parts release. Put shared maps once in a common shard and keep
each object's four levels and companions together where possible. No
cross-shard overwrite or partial activation. A separately versioned shared
kit is an exact dependency. Split further into distinct kit IDs only at a
stable ownership boundary. Preserve the original IDs when repacking.

## Admission and compilation {#prop-admission}

### Closed records and migration

Dispatch on exact schema before parsing fields. Leave v1 bytes, joins, pins,
negative tests and consumer behaviour unchanged. A v1 asset remains usable
under v1. Upgrading requires an offline re-export with explicit missing
frames, proxies, surfaces, LODs and feedback. Produce a reviewed old-to-new
ID and digest report. Do not manufacture physical defaults from a legacy
scatter bound. New v2 surface and scatter bindings can project to the old
join by explicit mapping, with an independent pin. Never send placeables
through the v1 orphan check.

| Proposed record | Required data, keyed by stable ID unless ordered |
| --- | --- |
| `luminumbra.parts_set.v1` | Kit ID, SemVer release, ordered archive keys, sizes, expanded totals, SHA-256 per archive and manifest path and digest. External to archives. Pins come from a separate review. |
| `luminumbra.asset_kit.v2` | `kit_id`, `version`, `material_version=2`, `acoustic_version=2`, exact dependencies (ID, version, content digest), `files`, `parts`, `materials`, `sounds` and `retired_ids`. Files enumerate all payloads except the manifest and outer index, with path, role, shard, bytes and SHA-256. Include MIT and third-party attribution in release records. |
| Part | `id`, `kind`, `sound_id`, `surfaces`, `views`, `rig`, `placement`, `physics`, `components` and `variants` for placeables. Lists may be empty only for optional capabilities. Surface and scatter rows use the v1 ID/sound/LOD fields plus material and an explicit placeable reference for any represented object. No phantom mesh for a terrain slot. |
| View and piece | View class (placed required, held/worn/character as declared), local piece ID, parent role, profile, four ordered `level, glb, error_m, bounds` entries per piece. Bind each selected node/primitive to a surface at every level. Files may be shared across objects. Count repeated draws. A view never replaces authority geometry. |
| Companion | Schema tag, owning kit and part or registry, revision, referenced payload digests, typed rows. Rig contains roles, sockets, joints, couplings, paths, clips and feedback landmarks. Components select inventory, ports, lighting, combustion, seats, fracture, exposure and behaviour slots. Empty capability lists are valid. |
| Variant | ID, legal state predicate, ordered geometry/finish/stamp/target overrides and optional pinned physical profile. Pre-expand legal combinations to ≤32 per object. Reject conflicting writers, missing combinations or a cosmetic override of physics. Resolve quality and culture palette choices from the game registry. |

Require UTF-8, no duplicate keys, unknown fields, unsafe paths, symlinks,
aliases, nonfinite values, trailing data, unclaimed files, dangling bindings
or dependency cycles. Allow only relative, lower-case member paths, ≤255
bytes, ≤8 components and declared GLB, JSON or lossless texture roles.
Use integer tokens for counts and revisions. For signed measured values
decode decimal SI to integer micro-units, nearest ties to even, with checked
64-bit range. Use explicit grams, samples, ticks, millimetres and normalized
milli-units where named. Normalize quaternion sign (first nonzero in WXYZ
positive). Canonical semantic bytes are compact sorted-key UTF-8 JSON of
the normalized records with integer numerics, ID-sorted sets and preserved
ordered lists. Reject rounding that invalidates a range or collapses two keys.

In each ordinary GLB require dense, finite position, normal, UV0 and
index streams. For skinned pieces check every joint index, including
zero-weight lanes, and require finite nonnegative weights summing to
1 ±0.0001 per vertex. Cap the expanded joint list at 128 including required
ancestors. Preserve the checks in `tools/blender/validate_glb.py`,
`Validator._validate_influences` and `WEIGHT_SUM_TOLERANCE`. Reject
unresolved material slots, external image URIs and any extension declaration.

Verify raw bytes first. Hash separately with schema-tagged, length-prefixed
inputs for the following purposes.

1. **Delivery** covers exact member and archive hashes, versions and the
   resolved dependency graph. Compare to the independently approved set,
   including actual installed bytes. Stage, then publish the complete set
   atomically. A mod uses a server-approved package digest. Never learn an
   expected value from a candidate or failing test.
2. **Authority** covers the normalized physical registry projection, roles,
   support and fracture geometry, mechanism curves, world rule bindings,
   placement inputs, scripts, state defaults and simulation profile. Include
   only gameplay-affecting material fields. Store external IDs in records,
   resolve dense runtime indices in sorted order. Cosmetic repacking must
   leave this digest unchanged.
3. **Presentation** covers geometry, marker tables, sounds, surface layers,
   compiled formats, baker revision and dependencies. Invalidate derived
   caches by digest. Keep it out of world hashes. A package swap changing a
   claimed cosmetic bound fails admission until the authority review.

### Producer run and engine repeat

The proposed `lum-kit-check` accepts `--input`, `--profile`, `--offline`,
`--pins` and `--report`. Supply an installed, relocatable distribution with
no source-tree dependency. Verify at most 4,096 members per set, 1 MiB per
JSON record file, 256 MiB per GLB and 4,096 nodes per GLB. Bound decoded
textures to 8,192 per axis, with ≤512 MiB live decode scratch by streaming
layers. Check size arithmetic before allocation. Limit dependency closure
to 32 logical kits and 16 GiB expanded for one composed session. No URL
resolution in the checker.

* **Candidate mode** validates the exported bytes, joins, envelopes,
  acoustic coverage, role paths, compiled readback, LOD deviations,
  synthetic manipulation and reference bake. Report unreviewed identity
  explicitly. **Release mode** additionally requires the independent pins,
  licence review and matching exporter receipt. Neither executes producer
  code or mod scripts. Validate behaviour slot signatures statically.
* Ship exactly the same versioned validator and compiler entry points used
  at engine admission. Run twice on clean paths. Exit 0 for the requested
  passed mode, 1 for contract rejection and 2 for incomplete tooling or I/O.
  Record mode, checker and dependency hashes, ordered rule IDs, part, piece,
  path, node, LOD, face or sample, actual/limit, positive counts and output
  digests. Exclude machine paths from canonical evidence. Compare engine
  and SDK diagnostics and bytes on every valid and mutated fixture.
* Keep [export receipts](@ref atlas-export-receipt) unchanged. Add a
  versioned prop receipt for piece profiles, per-LOD remaps, materials,
  weight bounds, markers and measured errors. Run the 5.2.5 LTS matrix
  under the qualification plan; 5.2.4 is not qualified. Require
  independent pins before promoting a profile. Production native review
  remains separate from offline admission.

### Relationship to the world layers

Track the eight sections of [world content](world-content-layers.md) and
their [issues](world-content-issues.md) as adjacent contracts. The named
companions below are planned joins. Use explicit synthetic observations
until the corresponding service ships. Never infer gameplay from a render
sample or pretend an absent required service returned zero.

| Layer | Prop integration |
| --- | --- |
| 1. Interchange and sound | Preserve the ordered 36 slot and 18 scatter uses in the v1 fixture. Import `part_sound.v1` only through its own adapter. |
| 2. Biomass and vegetation | Reuse wind bounds, silhouette tests and biomass bands for visuals. A scatter instance becomes a persistent object only through an explicit placement rule with a consumed-site record. |
| 3. Terrain | Join `terrain_layer.v1` material bytes and dry/wet support to the physical row. No reclassification of generated terrain. |
| 4. Night | Share `emission.v1` mask, RGB, scalar range and night-route tests. The gameplay field and lamp switch are separate authority inputs. |
| 5. Water | Bind `liquid_body.v1` signed cell, bed, level, depth and XZ flow. Use one site key for flow, splash and sound, including a dam or reopened outlet. |
| 6. Caves | Take candidate frames and protected return clearances from `cave_route.v1`. Recheck `cave_dressing.v1` anchors against live edited geometry. |
| 7. Fauna | Bind `creature_visual.v1` to body roles for mounts. A bench preview cannot admit a living creature or change habitat membership. |
| 8. Effects | Emit `effect_set.v1` requests by event ID. Aggregate chips and embers within shared particle quotas. A missing particle cannot suppress the parent cue. |

## Frames, topology and clip handoff {#prop-frames}

Use right-handed metres, +Y up and +Z working. A frame maps local to
parent with a translation and unit XYZW quaternion. Require unit-length
basis and pairwise dot error ≤0.00001, determinant positive and within
0.00001 of one. Bake scale into geometry. Refuse shear, negative scale or
non-unit scale on moving roles and socket ancestry. Require unique named
nodes across the selected scene, acyclic parents and one motion root.
Compile local meshes by node before any flattening. Keep shared immutable
draws and stable semantic role IDs, independent of node order, labels,
EnTT handles or LOD.

* **Bench.** Store both frames relative to the part root. In bench space,
  the rest support plane is Y=0. Supply 3–16 distinct vertices per convex
  polygon in positive signed XZ order with lexicographically least vertex
  first. Footprint encloses the projected rest solid. The smaller contact
  hull encloses the projected bearing patches within 1 mm of the plane.
  Derive patches from the declared contact samples on the structural proxy
  and verify against visible feet. Allow a finite pad for curved bases.
  Reject zero area, a floating pad, a point outside the footprint or a
  vertex below the plane by more than 1 mm.
* For each consecutive pair `a,b` let `c = ax*bz − bx*az`. Recompute
  `sum((a+b)*c)/(3*sum(c))` over the **contact hull**, close the polygon
  exactly once, lift to Y=0 and compare the supplied bench-space centroid
  within 0.5 mm. Bench origin coincides with this centroid. Require
  `support_normal` in root space to equal bench +Y within 0.1°. Test an
  asymmetric trapezoid, a tripod, a wall item on its resting face and a
  shifted item origin. A vertex average fails the trapezoid.
* **Attach.** Set root world transform to target world frame times inverse
  local matching frame. Grip, support hand, carry, seat, stirrup and item
  origin align directly with [body sockets](@ref body-rig). Construction
  sockets with outward normals declare a mating rotation (usually a half
  turn about local Y) before inversion. Include family, side, capacity,
  allowed twists, engagement depth, approach corridor and release clearance.
  Keep critical ancestors or explicit virtual role remaps at all four LODs.
* **Production parts.** Start the shared parts list from functional roles,
  contact landmarks, fasteners, pipe runs, joints, reusable modules and
  organic attachments. Moving parts get separate jointed meshes, including
  carried equipment. Match cut faces and interior UVs. Reject degenerate
  triangles, unintended open solid edges, duplicate coplanar faces, flipped
  normals, collapsed UV triangles and self-intersections. Thin sheets, trim
  reuse and intended UV overlaps need explicit flags. Check winding,
  tangents and consistent trim direction after compilation and at morph
  extrema. Judge silhouettes, grip clearance, folds and seams at gameplay
  resolution as well as close up.

| Owner view | Density at LOD0 | Triangles at LOD0 / LOD1 / LOD2 / LOD3 |
| --- | --- | --- |
| Held | 2,048 px/m | 30,000 / 18,000 / 10,500 / 6,000. Hero, opt-in: 60,000 / 36,000 / 21,000 / 12,000 |
| Placed | 512 px/m | 12,000 / 7,200 / 4,200 / 2,400. Hero, opt-in: 24,000 / 14,400 / 8,400 / 4,800 |
| Worn gear and characters | 1,024 px/m | Declare the approved role cap (50,000 for players, NPCs and large creatures, 35,000 for mobs), then 100 / 60 / 35 / 20 percent, rounded down. The placed representation still meets the placed cap. |

Every static chain also gets an engine-generated LOD4 of at most 600
triangles. The [detail budgets](@ref prop-kit-detail-budgets) in the contract
hold the full rules: hero tiers, GTX 1060 substitutions, the 150,000-triangle
per-view held budget, character skin reduction, texture sets, the `_WIND`
attribute and species variants.

Sum compiled indexed triangles over all visible pieces of each legal state,
including repeated modules. Use strictly ordered levels 0–3, non-increasing
counts and non-decreasing measured maximum deviation. Measure density as
the square root of UV texel area divided by surface area on each labelled
patch, within 5% at reference scale. Require an explicit trim repeat scale.
Keep each on-screen transition within 2 px for world props and 1 px for
held items and hero props, at 1080p and 60° vertical field of view. Derive
switch distances from each level's geometric deviation and the live
projection, including aiming down sights and zoom, as in
[LOD error](@ref prop-kit-lod-error). Measure both directions including the
held-to-placed handoff.

### Drives and clips

Bind `role_id, parent_role, node_by_lod, frame, swept_bounds, contact_sites`
to a carrier, optional bone and sockets. Export rigid reference samples in
the companion, skinned TRS animation against skin 0. Keep clips uniformly
sampled with sample rate as a positive rational, frame count including
both endpoints, loop flag, pose error ceilings, marker IDs and clip SHA-256.
Bake visual curves. Quantize mechanical tracks separately for authority.
Physics leads contact under load. Evaluate skin and secondary motion from
the resulting phase. A missing clip must never move a contact or change a
drive ratio.

**ACL 2.2 evaluation.** The [tagged library](https://github.com/nfrechette/acl/blob/v2.2.0/README.md)
is MIT and header-only. The [2.2.0 release](https://github.com/nfrechette/acl/releases/tag/v2.2.0)
requires RTM 2.4.0 or later, adds runtime transform metrics and supports
no-scale tracks. These suit uniform, rigid-scale presentation samples.
They add a dependency, another decoder and possible endpoint drift.
Recommend an optional **engine-side** derived codec trial. Keep producer
samples and `common/animation/AnimationRuntime.h`, `BuildClip` and
`SamplePose` as the comparison path. Pin both library revisions and notices.
Compare original and decoded socket trajectories at every key and midpoint
plus 100 loop wraps and random seeks. Require identical marker indices,
≤0.5 mm and ≤0.1° maximum socket error, no new penetration and ≤75% of
uncompressed track bytes across the village set including tables. If any
gate fails keep the existing track path. No ACL bytes in interchange, saves
or simulation. A codec change invalidates only presentation caches.

## Mechanisms and physical simulation {#prop-machines}

### One tick, one owner

Run local play through the same authority as a dedicated server. At each
30 Hz tick, collect accepted actor inputs, due regions and pending events
in scratch. Freeze previous committed field, medium, terrain and inventory
observations. Reserve the complete swept collision horizon and group work
before moving anything. Treat a blocked preflight as an unconsumed tick.
New requests that cannot fit receive a bounded busy result. Do not let
worker completion order determine the winning request.

1. Sort by tick, group ID, actor ID and request sequence. Resolve custody,
   socket reservations and action preconditions. Stage script proposals
   from the frozen view. Apply validated targets, external forces and the
   previous tick's latched edges.
2. Construct constraints in stable role order. Run one fixed Jolt step via
   the shared host path. Take contact callbacks into bounded worker buffers,
   canonicalize pair direction and sort by body, subshape and quantized
   contact point. Never mutate a body inside a contact callback.
3. Resolve threshold crossings, broken links, support changes, transfers
   and field effects in stable ID order. A topology change from contact
   takes effect at the post-step barrier. Rebuild affected collision before
   the next step. Publish state, event ordinals, regional ownership, hash
   and dirty delta together. Feed back new signal and field inputs next tick.
4. Render and mix from immutable committed snapshots. Predict only the hand,
   ghost and reversible motion for the local actor. Confirm once by event
   ID, cancel on correction. Never predict loot, fire spread, cuts or breaks.

### Mechanical data

A joint row holds `id, parent_role, carrier_role, pivot_parent,
pivot_child, axis, kind, min, max, rest, drive, detents, pawl, filters`.
Axis is unit length in the parent pivot frame. Zero matches the two pivot
frames. Rest GLB pose must equal the transform at `rest`. Evaluate parent
world × parent pivot × joint displacement × inverse child pivot. Record
`q`, velocity, turn count, target, last engaged stop, cooldown, stored spring
energy and any input remainder. One writer per degree of freedom.

| Element | Operation and rejection boundary |
| --- | --- |
| Revolute or prismatic | Positive right-hand radians about the axis or metres along it. Angular speed in rad/s, linear in m/s. Require ordered limits containing rest. Only continuous revolutes use unwrapped turns and a declared period. Stop against a physical limit even when the clip continues. |
| Spring and damper | A drive on either coordinate or a link between two anchors with rest length. Use `k*(target−q) − c*velocity` with nonnegative stiffness and damping in N/m and N·s/m or angular equivalents, capped effort, speed and travel. Specify free, hold, return or powered mode. Store preload. A blocked input stalls or slips at the declared cap. |
| Coupling | Ordered driver and follower, signed integer numerator, positive denominator, offset, phase, backlash, efficiency and stall/slip policy. Gears use a signed ratio. A crank can drive a ram via a closed sampled displacement table in metres versus turn fraction. Bound tables to 256 points with linear interpolation and a monotone phase axis. Include the return stroke. Transfer reaction load by the local derivative, bound effort at dead centre and account for losses. Reject algebraic cycles and multiple drivers. |
| Detent and ratchet | Ordered entry coordinate, capture radius, larger release radius, breakaway effort, seated role pose, click and stop IDs. Enter once on crossing, release only past the outer threshold with sufficient effort. A pawl records tooth pitch, direction, held tooth and release port. Hold reverse torque until disengaged. Enumerate all crossed teeth in order even across wraps. Reject overlapping capture bands or a drive exceeding eight tooth crossings per tick. |
| Rope and cable | Declare a plane frame, two terminations, ordered guide or sheave roles, radii, wind side, drum radius, usable length, slack and working load. Derive tangent spans and wrap arcs in that plane. Store paid-out length, turn remainder and tension state. A taut line pulls only. Slack cannot push. Validate coplanarity within 1 mm, positive radii, valid tangents and full travel without crossing solid geometry. |

For reeving, sum straight spans and arcs at rest and travel extremes.
Change available length by drum radius times angle. In a parallel block
with `n` supporting runs, taking up 0.4 m with four runs raises the block
0.1 m before compliance. Reflect load back through the same path. For
changing angles solve the path-length constraint in four bounded passes
with a prevalidated monotone travel interval. Refuse an unreachable target
or stall at the stop. Compare residual to 1 mm. Cap at 16 spans, 8 sheaves
and 2 lines per assembly. A visual slack curve interpolates endpoints only.
Prove a reverse unwind, a jam, a slack pickup and a held load after reload.

### Power, signals and flow

A port declares `id, role, type, direction, range, capacity, unit,
default, priority, delay_ticks`. Separate Boolean edges, normalized milli-unit
controls, shaft effort/speed, energy in millijoules per tick and liquid in
millilitres per tick. Connect compatible types only. Levers write contact
edges, relays gate commands, valves change aperture, pumps request a
conserved transfer and sluices change a flow constraint. Evaluate a
topologically sorted zero-delay graph. Feedback needs a latch with at
least one tick of storage. Persist latch, queued pulses, edge sequence,
resource balance and residuals. Reserve by source ID, then descending
sink priority, then sink ID.
Limit delivered work by supply, losses, load and accepted output. No liquid
creation on a full destination, no credit for a stalled shaft. The water
owner accepts both ends in one transaction. A disconnected or frozen
neighbour retains pending work without advancing one end.

### Worked producer fixture

For a synthetic test winch, use part `p017`, surface `m004` and sound
`s017`. The base role carries an offset grip on a revolute crank. Its
external gear has 12 teeth against a 24-tooth drum gear. Set the signed
ratio to −1/2 and wrap the cable so negative drum rotation takes up line.
Use rigid nodes throughout. The same rig rows and material IDs must bind
at all four levels.

| Witness | Expected result with a taut line and no slip |
| --- | --- |
| Crank advances 16 rad | Drum advances −8 rad. With a 0.05 m drum radius, the line shortens by 0.4 m. |
| Four supporting runs | Block rises 0.1 m. Doubling the load doubles ideal holding torque. |
| Reference pawl contact at frame 8 counting from frame 0 at 60 Hz | Marker sample 6,400. A loaded replay reaching the same contact one tick later must move the cue to sample 8,000. |
| Save with pawl engaged, unload, then reverse | No backward step until release, no repeated click on restore. After release retrace the travel and compare the original endpoint. |

### Rigid bodies, support and sleep

Mass is 1–1,000,000,000 g per part. Sum positive integer body shares exactly.
Use the material density in kg/m³ times closed solid volume or an authored
effective volume for hollow/sheet parts. Require agreement within 5% or a
reviewed mass override explaining fill or fittings. Do not use a bounding
box as the volume of a hollow object. Validate positive finite principal
inertias, triangle inequalities, supported centres and proxy fit. Convert
once to kg and kg·m². Move the centre of mass and recompute inertia when
contents move. A held item keeps its mass even if body handling uses a
smaller [held-solid allowance](@ref body-counts) of four.

All props, including dressing, retain mass and movable collision. Only
declared attachments constrain them to the world. Use dynamic compounds,
sleep islands, wake on impulse, grab, support edit, buoyancy or drive change.
Sweep fast throws and rotating extremities. Register sleeping blockers even
when drawing an instance. For the reference stack allow sleep after 30
consecutive supported ticks below 0.01 m/s and 0.01 rad/s with no pending
drive or external change. Hold for 60 further ticks with zero pose drift.
Wake the connected island on the first admitted support or impulse event.
Suspending a group preserves collision coverage,
velocity, angular velocity and wake cause. Never freeze one end of a live
constraint. Share the preparation horizon with characters. Reserve terrain
and non-prop headroom before allocation.

Pin Jolt version, precision, deterministic build settings, solver iterations,
fixed step, contact ordering and body creation order in the simulation
profile. Use local region coordinates. Use checked integer or fixed-point
control arithmetic, baked lookup tables for nonlinear drives and exact
float bits where Jolt state feeds back. Compare replay and next-tick states
with one and multiple workers on each supported build. Fail qualification
on divergent stacks or contacts. Refuse mismatched profiles. Quantized wire
poses cannot reconstruct solver caches.

## Interaction, building and custody {#prop-actions}

### Shared verbs and hands

Use `actor, target, generation, role, verb, sequence, tick, parameters,
expected_revision`. Both players and AI query a frozen list of enabled
and disabled verbs with reason IDs. Filter by capability, line of sight,
reach from the body profile, custody, lock, occupancy and clearance. Sort
by focus distance to the interaction site, descending authored priority,
role and verb ID. Show up to eight entries per page including open, close,
loot, repair, light and extinguish. Explicit selection and confirmation
survive reordering by ID. Revalidate on commit. Duplicate sequences return
the same result. An invalidated target gives a visible reason and a
distinct soft refusal cue.

For grab, bind the hit point in carrier space and reserve one handle.
Project drag onto the prismatic axis or project previous and desired hand
radii into the hinge plane and unwrap the signed angle. Apply bounded
force at the contact point. Equal push at twice the hinge radius gives
twice the torque. At a near-zero lever arm request a new grip. Resist load
through the real motor, hand offset and strain loop. Use reach and collision
sweeps every tick. Release preserves momentum, engages the pawl or lets a
spring return. End on explicit cancel, lost reach, disconnect or break.
Show deflection, seat marks, contact flash and synchronized transient.
A discrete action drives the same target under the same limits. AI has no
direct set-state shortcut.

A seat row includes role, occupant profiles, capacity, hip and stirrup
frames, support grips, control channels and ordered exits. Follow
[body milestones A6 and B6](body-controller-tasks.md). Reserve the group
once, sweep combined clearance, blend visible hips over six ticks, derive
mount then seat then rider then hands. Assign each control to one driver.
A passenger cannot steer. Block a normal exit without clearance. Forced
release uses the last verified safe pose and inherited seat velocity.
Keep occupancy and parent references atomic across migration, save and
correction. Reject attachment cycles.

### Building order

1. **Snap or supported surface.** Find matching unoccupied beam/post or
   pipe/valve sockets within 0.15 m and 15°. Rank by squared distance,
   angle, target ID and socket ID. Preview the exact mating transform, load
   margin and blocked corridor. Sweep the insertion. A successful snap
   seats over four visual ticks and emits a contact cue at exact closure.
   Off-socket dressing can sit on any stable surface, including another
   moving prop, using bench support tests without welding it.
2. **Grid.** Quantize the same bench target in a named local frame at
   0.25 m and 15° increments, ties to even including negative coordinates.
   Recheck the same collisions, permission, support and cost.
3. **Freeform.** A physical grab can translate and rotate without
   quantization. Release with inherited linear and angular momentum.
   Dropping unsupported objects is legal. A permanent structural link
   still requires a valid load path.

Test actual bearing patches and centre of mass projected along gravity.
Require the support polygon to contain that projection with a 1 mm margin,
and tangential demand within static friction, or a rated attachment.
Cache edges with normal load, shear and moment capacity. Rank paths by
minimum hops to ground, then stable ID. Split load over lower-rank supports
in proportion to remaining capacity with integer remainder to the lowest
ID. Propagate aggregate load back to ground. Ignore equal-rank edges for
load credit. A ring without a grounded path cannot hold itself up.
Recompute dirty connected groups after removal, overload, wet weakening,
fire or terrain edits. Expose safe, strained and failing bands at demand
ratios below 0.8, 0.8–1 and above 1. Reject an invalid new permanent
attachment. Existing overloaded links deflect visibly up to 20 mm over
six ticks then release if still overloaded. Loss of all support wakes and
drops immediately. Persist sag progress. Test loss and repair on tick five.

### Containers and item identity

Add typed container state with lock, lid joint, access role, owner,
revision, ≤32 ordered slots, per-slot filters, mass and volume limits.
Store an ordered list of persistent item IDs per stack, ≤64 items total,
only combining identical type, portion, wear and variant. Keep special
state per identity. Permit nesting to depth four and reject cycles.
Each participant has exactly one custodian (world prop, legacy ground
adapter, hand, worn socket, container slot or mounted attachment).
A ground-to-prop promotion transfers the original ID and retires the
old representation in the same commit. A demotion that would lose state
is forbidden. Preserve exact catalogue type lookup through a pinned game
mapping. Food consumption updates portion, mass, morph recipe and stack
eligibility together.

Transfer by compare-and-swap against both inventories and the expected
item, after checking lid angle, ownership, range, clearance and capacity.
Reserve destination space and recompute both support loads. Publish all
changes or none, including actor inventory and count changes. Sort competing
requests by the shared verb order. Replicate contents to authorized viewers
only. A broken container spills each ID once into pre-reserved locations.
If space is unavailable retain the remaining IDs in a durable accessible
remnant. Reconnect and repeated commands cannot clone a stack.

## Physical materials and exposure {#prop-materials}

Publish `luminumbra.physical_material.v2` as one immutable row per qualified
ID. A revision digest covers the complete normalized registry. Every compiled
draw, support contact, footstep, decal, fragment, occluder and emitter traces
back to the same surface row and digest. Derived GPU, mixer and Jolt views
are generated together. No separately editable friction, footfall, break
or acoustic tables. Reject a stale projection even when the ID matches.

| Group | Mandatory fields and constraints |
| --- | --- |
| Mechanical | Positive density, dry and saturated static and sliding friction (0–4, static ≥ sliding), restitution 0–1, yield load, fracture energy and seam response. An unbreakable binding declares no participating fracture component. |
| Sound | Contact/rustle base class, impact family, footstep, scrape, roll, crack and debris recipes, dry/wet band sets, response gains and optional size-scaled modal modes. All required events have an authored approximation. |
| Exposure | Wetting, drainage, pore retention, drying, snow adhesion, dirt retention, corrosion, rot, moss growth and repair factors in milli-units per due interval. Fuel capacity, ignition resistance, burn rate and char result. Explicit zeros for inert responses. |
| Surface | Baked PBR inputs, coverage mode, decal accept mask, stamp slots, wear and repair ramps, translucency and thickness profile, emission reference, palette/rim/ramp controls. |
| Binding | Part and surface ID, material revision, mount class, reference size, permitted scale profile, initial wear and wetness, optional recording suppression and variant set. Resolve per placement. Overrides cannot change material identity or bypass a compulsory feedback layer. |

**Albedo.** Every row declares a measured linear albedo and a linear-luminance
band, which extends `data/common/albedo_calibration_reference.json` from the
terrain materials to every prop material. Admission refuses a binding whose
baked base colour has a mean linear luminance outside its row's band. The
village capture checks the on-screen noon band per material under the
calibrated sun exposure, so a shiny or washed-out prop fails deterministically
rather than only on review.

The first engine slice ships `luminumbra.physical_materials.v1` in
`data/common/physical_materials.json`. This v2 row is its superset. Readers
accept v1 rows with v2 fields defaulted explicitly, and they never infer
those fields.

For two contacts interpolate each row's coefficients from dry to wet with
its own wet fraction. Combine friction by geometric mean and restitution
by the lower value, with fixed integer rounding. Terrain contacts resolve
the same row via the terrain adapter. Keep acoustic wetness independent
of optical roughness. Changing a stamp never changes friction. Test wet
and dry contact at equal roughness and two surfaces of one object.

### Environment and light

Freeze a bounded observation per exposed role each due tick. Record probe
frame, cell ID, source revision, material and last applied tick. Map contact
samples to ≤8 exposure zones per object. Resolve ties by zone ID.

* **Wind.** Apply the signed projected load from relative wind, area,
  drag coefficient and lever arm at the pressure centre. Drive rotors by
  tangential force and bearing loss. Calm wind gives zero input torque.
  Vertex flutter is a bounded visual residual with fixed roots and never
  moves a socket.
* **Water.** Integrate submerged sample volumes from bed and free surface,
  apply displaced mass × gravity at the buoyancy centre and drag from
  relative flow. Sample wheel paddles at their actual submerged phase.
  Reverse the stream to reverse torque. A drained channel removes torque
  and lets inertia decay. Couple pump and sluice transfers to the water
  owner and invalidate probes after edits. Prove sink, float, tip, load
  and reversal with equal-volume samples of different mass.
* **Weather and wear.** Clamp each state to 0–1,000. Add direct rain by
  exposure plus immersion and previous-tick runoff from higher zones.
  Subtract drainage and drying. Route drainage by a signed downhill edge
  list with normalized shares and retained remainders. Account for excess
  as outflow. Snow collects on cold upward faces and melts into the next
  water budget. Dirt splashes at contact and washes along flow. Accumulate
  wet dose in exposed pockets for moss, rust or rot according to the row.
  Keep a dry control. Persistent damage can lower support strength. Repair
  consumes an item, restores declared strength, resets specified damage
  counters and adds a visible patch. Retain unaffected history.
* **Fire.** Light only a permitted fuelled source. Join material fuel,
  moisture and heat to the combustion tick. Advance unburnt → burning →
  burnt, allow extinguishing to unburnt with remaining fuel, keep char
  separate. Resolve sorted neighbouring receivers from the prior snapshot,
  attenuate through wetness, spread at most one edge per tick. Persist
  ignition source, heat, fuel, burn ticks and ember state. A burnt support
  reruns the same structural check. Decouple flame, point light, smoke
  and crackle quality from the authoritative heat.
* **Field and luminescence.** Expose a generic sampled channel with pinned
  low/high thresholds, hysteresis, dimmer, charge, source/sink limit and
  dead/normal/runaway modes. A game may name it aether. Low for three due
  samples suppresses usable output. High for three raises draw and heat
  to their caps. Require three samples back inside the recovery band to
  clear either state. Save streaks, mode and resource effects. Give each
  transition a distinct mask and sound. Repeat using a heat-only fixture.

## Surface rendering {#prop-render}

Use one UV0 layout and one reusable trim atlas per culture as a producer
starting point. Decode the following channels identically in game and bake.

| Source | Encoding and use |
| --- | --- |
| Base RGBA | sRGB RGB, linear opacity A. OPAQUE ignores A, MASK uses a declared threshold and coverage mips, BLEND preserves continuous opacity. |
| Normal and ARM | Linear tangent-space normal (+Y convention), renormalized mips. Linear ARM R ambient occlusion, G roughness, B metallic, A reserved one. |
| Response mask | Linear UNORM8 RGBA texture or normalized four-lane vertex attribute, never both. R wind 0 fixed to 1 free, G water retention 0 repellent to 1 absorbent, B detail modulation, A transmitted-light weight. Compile a dedicated stream, bypass vertex tint multiplication. Default explicitly to (0,1,1,0) for plain rigid opaque pieces. Require authored data for moving foliage or thin lighting. |
| Emission and finish | Independent linear R emission mask. Sidecar linear RGB 0–1, intensity 0–8 engine units, field multiplier, light radius, pulse, hum and state keys. Optional linear thickness map and palette index map, nearest filtering for indices. No packed use of opacity. |

Composite in fixed order. Start with baked metallic-roughness, resolve
palette indices, colour ramps and a bounded rim on top of the lit surface.
Then apply up to eight UV or role-local projected stamps ordered by
`layer, stamp_id` with transform, bounds, opacity, mask, tint, normal and
roughness delta. Allocate strata for maker marks, trade marks, damage and
repair. Use premultiplied colour and renormalize normals. Clip at seams and
retain projection across LODs. Overlay accumulated dirt, moss, rust/rot
and char, then wet sheen, streaks and snow. Erode exposed marks by the
same zone state. Preserve repair contrast. Batch shared layers by atlas
and vary palette, exposure and stamp indices per instance.

For thin leaves, cloth and paper, use two-sided normals, back illumination
weighted by the transmission mask and thickness attenuation. For wax and
grown shells, add bounded thickness-dependent subsurface diffusion with
a three-tap colour profile and a depth/normal edge stop. Conserve reflected
plus transmitted diffuse energy. Compare front/back lighting and thin/thick
steps. A silhouette leak, opaque backlight or light through an unrelated
wall fails. Keep this path separate from transparent glass.

**Glass.** Generalize weighted blended order-independent transparency to
transformed mesh draws. Depth test against opaque reversed-Z, no opaque
depth writes, linear HDR accumulation and revealage, then resolve once
before weather. For close overlapping panes use depth-ordered front layers
(up to four per pixel, deterministic draw/face ties) with weighted blended
overflow behind them. Define single-sheet versus closed-shell thickness
to avoid applying authored attenuation twice. Shade tint, absorption,
normal and Fresnel reflection while retaining the actual moving background.
No painted background, cutout, stipple or opaque proxy at any LOD. In an
unlit neutral fixture check a checkerboard through alpha 0, 0.25, 0.5
and 1 and two overlapping 0.5 sheets (background weight 0.25). Compare
against ordered linear composition within 2/255, reverse submission, orbit
both faces and include an opaque post through the pane. Refuse a missing
resolve or a falsely opaque LOD.

**Light.** Carry the resolved emission term through authored G-buffer and
forward paths, including glass, to HDR before tone mapping. Drive light
and hum from the same state. Keep unlit controls black in the emission
buffer. At fixed exposure test monotone output at 0, 1, 3 and 8, reject
9, require ≤10% integrated jump at a level change, and preserve the
world-layer night-route contrast. Use up to eight nearby unshadowed source
lights of radius ≤6 m shared with the world layer. Overflow keeps visible
emission. Test dim, quenched, dead and runaway states with lights culled.

## Destruction and terrain {#prop-break}

Destructibility is opt-in per object. Absence is valid even in a kit of
entirely intact pieces. Author a connection graph with stable seam IDs,
incident roles, load and energy thresholds, material, failure order, local
separation normal and crack/break bindings. The cheap path releases existing
parts along maker seams. Optionally supply pre-fractured child sets with
matched cut faces, interior material and UVs, four LODs, local poses, mass
shares and simple proxies. No runtime mesh fracture or compulsory organic
convex decomposition. Validate intact union against the rest envelope and
mass, centre and momentum residuals before enabling the set.

1. Accumulate work and heat on sorted seams. Emit a crack when the warning
   threshold is crossed. A single impulse can cross both thresholds in one
   tick. Preserve crack-before-release sample order without delaying the
   physical break. Stage one break ID per seam and generation.
2. Reserve all children, inventories, terrain cells, support groups and
   save bytes. Detach links and spawn ≤8 physical child objects per break
   with inherited linear plus angular point velocity and bounded separating
   impulses summing to zero. Require exact integer grams and ≤1% linear
   momentum error after accounting for external impulse. Record severed
   seams and tombstone replaced parents. Re-evaluate support and container
   spill. Trigger collapse only if a load path actually fails.
3. An optional `anchor_cut` specifies local centres, radii, anchor role,
   material allowlist and maximum removed samples. Transform using the
   **pre-break** frame. Server checks ownership, protected sites, valid
   coordinates and current terrain generation. Stage up to four subtractive
   spheres of radius ≤2 m, ≤8 affected chunks including seam copies and
   ≤4,096 signed-distance sample writes per transaction. Require prepared
   full lattices. Distinguish already-air from unavailable. Commit break
   and authorized cut atomically through a new staged edit adapter. Reject
   invalid cuts at placement, defer unavailable preparation and publish
   nothing on failure. Never replay a cut on load or duplicate request.
4. Mark edited chunks and water beds dirty, refresh colliders, wake supported
   stacks and invalidate dependent near/far tiles and halo generations.
   Replicate authoritative terrain deltas with the break group. Discard stale
   far completions. Do not serialize an impostor or send an FSV1 overlay as
   authoritative geometry.
5. Emit impact, debris settling and aggregate collapse cues from measured
   contacts and the support graph. Persistent salvage and blocking rubble
   survive sleep, region movement and reload until explicitly removed.
   For explicitly disposable physical debris store age and a removal event
   after 900 due ticks and 30 consecutive resting ticks, only if unowned,
   empty and supporting nothing. Debris in use stays. Cosmetic chips use
   ≤32 particles per event and retire within 90 visual ticks. They cannot
   cut terrain, carry loot or participate in the solver.

## Audio from the same event {#prop-audio}

Publish `luminumbra.part_sound.v2` linked by kit, part, surface, physical
revision and `sound_id`. Bind each applicable action, contact site,
mechanism phase, environment state and fracture layer to a recipe. A
recipe holds an optional bank event plus a **mandatory authored fallback**
with envelope in samples, gain, spectral colour, transient, resonances
and tail. Approximate with enveloped noise, impulses and damped modes
tuned per material and function. A missing optional recording or a
producer `silent` override suppresses that recording only. Never ship a
silent fallback. Explicit user mute, unavailable device and null playback
suppress output while a device-free audit can still check the planned mix.
Keep private recordings out of public kits.

### Contact and propagation

* Canonicalize each material pair by qualified ID, retain striker, receiver,
  contact normal and point. Resolve both material recipes and combine
  their attacks, resonances and support response. Any specific pair
  override lives once on the lower ID row referencing the other ID.
  Use effective contact mass (inverse summed inverse masses for a centred
  hit, with rotational inertia at the actual hit for offset contacts).
  A fixed support contributes zero inverse mass. Scale energy by
  `0.5 * effective_kg * closing_speed_mps²`. Map energy monotonically
  to authored gain and hardness bands with a limiter. Size scales modal
  frequencies and mount controls damping. Test doubled mass and doubled
  speed separately with the limiter inactive.
* Route a footstep through the actual support row. Key a scrape or roll by
  the contact pair and role. Above 0.05 m/s tangential slip use scrape,
  otherwise use roll for rim speed above 0.05 m/s with contact. Release
  below 0.03 m/s for two ticks or immediately at separation. Modulate by
  normal load, relative speed, wetness and seam pitch. Merge repeated
  manifold hits per site and tick. Never trigger on an LOD swap.
* Store dry and wet octave bands at 125, 250, 500, 1,000, 2,000 and
  4,000 Hz. Absorption `a`, transmission `t` and scattering `s` lie
  in [0,1], `a+t≤1`. Reflected energy is `1−a−t` and its diffuse
  fraction is `s`. Record reference thickness in metres, estimate or
  measured provenance, optional modes in Hz with gain and decay samples.
  Interpolate by physical wetness. Estimated bands are sufficient.
  Missing values must resolve to a versioned authored class preset
  expanded into the same row at import.
* For the v0.5.0 propagation and full-HRTF path pass material, thickness,
  openness and hit direction to direct transmission, early reflections
  and diffuse room response. Invalidate path caches on moving closures,
  wet-band changes, cuts and breaks. Apply attenuation exactly once
  between cluster, propagation and mixer. Spatialize surviving paths from
  their arrival directions with head-related transfer functions before
  final mix. Check left/right reversal, closed/open bands, dry/wet energy
  and room tail in a deterministic impulse fixture. Keep a bounded direct
  approximation for every source outside the reflection budget.

### Markers, loops and priority

A clip marker is `clip_id, marker_id, role, event_id, sample, contact_id,
direction, layer`. Address samples as nonnegative integers at the owner
rate **48,000 Hz**, 1,600 per simulation tick. For baked frame `f` at
rate `p/q` the reference is `round_even(f * 48000 * q / p)`. Store
markers in increasing sample order then stable ID. Loops are half-open
with the final pose equal to the first. Never duplicate an endpoint
marker. Map actual joint crossings to the tick's subsample by interpolating
the signed distance through zero. For a blocked drive delay the cue to
the actual crossing. Crossing intervals exclude the old phase and include
the new one, including reversal and multiple teeth. Deduplicate by
instance, generation, event ordinal, marker and loop count. Compare onset
before intentional propagation delay and after compensating path delay
in the output fixture.

A machine has start, loaded, coasting, jam and stop layers. Phase lock
the loop to shaft travel or cycle count. Feed pitch from measured speed
and gain from effort. A jam stops motion sound and retains strain, a
freewheel decays with inertia. Derive wind, drip, fire and field beds
from the corresponding state. Resume virtual loops at the current sample
phase. At destruction bind distinct crack, release, fragment impact,
settling and conditional collapse layers, ordered by causal event. A
falling support may collapse before the last fragment stops. Test each
layer in isolation and in a combined capture without recorded files.

Use 480-frame mix blocks with preallocated commands. Share **1,024 logical
sources and 64 rendered voices** across the desktop scene, counting layers,
reflections that require extra voices and transitions. Reserve the first
16 for interaction on contention, lend idle capacity. Rank by interaction
and safety cues first, then contacts, active machines, then beds, then
quantized audibility and stable site/event/layer ID. Reduce reflections,
merge distant debris by parent and virtualize lower ranks before losing a
local contact. If interactions alone saturate the cap, group coincident
layers per contact into one authored composite, then report every
virtualization. Never erase the logical transition. Above 1,024 aggregate
by stable site and class before admission and record overflow. Verify
65 and 1,025 contenders in reversed order. A null device changes no
authority digest. Require separate listening approval on a real device.

## Satisfying feel {#prop-feel}

### Research and principles

[Corridor Crew's original competition](https://www.youtube.com/watch?v=xCY8vw04f3o)
frames satisfaction as a judgement by viewers. The
[more recent challenge](https://www.youtube.com/watch?v=Gvr0gzrcGYk)
and its [episode breakdown](https://trari.com/en/story/corridorcrew-40620/)
highlight repeatable motion, fit, physical reference and deliberate sound.
[Maxon's challenge retrospective](https://www.maxon.net/en/article/celebrating-the-winners-of-the-oddly-satisfying-render-challenge-using-cinema-4d-and-redshift)
also emphasizes flows, collisions, materials and lighting. In
[viewer responses](https://www.reddit.com/r/Corridor/comments/wenqpq/)
people praise clicks but call out disorienting changes and weak force.
[Community makers](https://www.reddit.com/r/Corridor/comments/1xx1qzo/i_love_satisfying_renders_so_i_made_my_own/)
explicitly value synchronized sound and seamless repetition.
[Disagreement about a reveal](https://www.reddit.com/r/Corridor/comments/1sxguc0/clints_satisfying_lego_render_wasnt_satisfying/)
shows why the mechanical checks need a listening and visual review.

Our rule is that a player can predict the next contact, feel resistance,
see what seated, hear which material took the load and see what changed
afterward. Preserve a visible reference through motion. Let cause precede
effect. Use an exact endpoint, a restrained release of stored energy and
a quiet rest. Save surprise for the consequence of an understandable
mechanism. Loop only processes that should repeat. These are original
engineering targets. They make no claims about measured values in the
videos or games.

### Enforceable feel contract

Test fixed cameras at gameplay distance and close up, normal and reversed
travel, dry and wet, loaded and unloaded. Sample authored paths at ≥120
poses per second, including every key, stop, crossing and midpoint. Also
sweep moving convex proxies continuously between samples. Refuse a path
whose clearance cannot be bounded. Test actual compiled meshes at the
closest approach. Each row is a positive trace and a negative mutation.

| System | Authoring obligation | Deterministic detector and target |
| --- | --- | --- |
| Fit and topology | Supply mating planes, bearing edges, named contact patches, thread pitch and clearance envelopes. Keep pivots and mating silhouettes in each LOD. | **FitSweep** requires flush gap ≤1 mm and normal error ≤0.25° at closure. For threaded travel, one turn advances one pitch within 0.5 mm. Zero unintended intersections outside tagged patches, ≤0.5 mm overlap inside. Offset a carrier by 2 mm to fail. |
| Manipulation | Author handle and finger landmarks, pre-load deflection, resistance loop and stop recoil. | **HandLoad** requires visible response on the first accepted tick, ≤10 mm hand/handle separation while latched and no pre-contact click. Apply equal impulse to 1 kg and 4 kg frictionless fixtures. Linear speeds must be 4:1 within 2%. Block the handle and require strain with zero driven travel. |
| Joints and detents | Mark anticipation, contact, secondary rebound and rest. Supply capture and release radii, pawl and notch landmarks. | **StopTrace** allows ≤0.001 rad or 0.5 mm numerical limit error. For the reference latch use 1–3 ticks of preload, ≤5% secondary recoil inside clearance and settle within 8 ticks. Over the next 30 ticks drift ≤0.25 mm and ≤0.05°, no repeated click. Never ease the driven part through a hard stop. |
| Couplings and loops | Keep the cause and driven contact visible in a nominated review view. Author tooth phase, return stroke and loop tangents. | **PhaseClosure** compares signed ratio, travel and reeving residual ≤1 mm or 0.25° over 100 cycles. Match endpoints within 0.25 mm and 0.05°, one-sided speed within 1% of peak. No extra boundary marker, reversed response or skipped tooth. A constant-speed drive cannot gain a pause from easing. |
| Building and context | Author insertion corridor, seat pose, visual click, success and refusal responses. | **SeatTrace** requires four monotone insertion samples with zero final offset at the socket, one seat transient and visible lock on closure. Every detent and ratchet tooth has one visible engagement and one audible click on its contact frame. Blocked placement produces a reason and refusal cue without a seat event. |
| Sound | Export marker IDs, contact landmarks, envelope onset, loop boundaries, tail and fallback per layer. | **ContactSync** independently derives the contact sample from geometry. Require the same contact frame and onset within one sample in the dry reference mix, including variable speed, correction and wrap. For steady sample loops match value and first difference at the virtual endpoint within 2 signed 16-bit units. Remove a marker or shift by two samples to fail. |
| Break and collapse | Author stress indicators, interior response, seam fragments, dust, chips, embers and settle sites. | **BreakOrder** requires warning before release in event order, no detached piece before threshold, first debris impact at contact and one settle per resting group. Require collapse exactly on support loss, no frozen airborne debris or particles through closed floors. |
| Weather and repairs | Author runoff paths, dry controls, exposed chips, wet sheen, repair patch and heavily worn state. | **WearReadback** checks the downstream wet zone darkens or changes roughness by ≥0.15 before the sheltered control. Require ≥20% of the nominated worn and repaired patches each to differ by ≥0.10 linear luminance from their preceding state at fixed exposure through LOD2. Expose real highlights on glass and retain trade-mark readability. |
| All state changes | Map each semantic transition to a visible response and an authored sound, including opening, inventory, switch, burn, dim, script and repair. Continuous changes own a parameterized motion/material and sound response. | **FeedbackCoverage** joins old/new state diffs to effect IDs, clips and nonzero fallback output in an isolated unmuted trace. Require 100% coverage, zero phantom successes and no duplicate on resync. Track continuous changes as intervals, not one click per tick. Virtualization, distance, mute and cold restore have explicit dispositions. Internal cache writes are outside this audit. |

Record causality overlays, contact coordinates, peak errors and offending
samples. In blind, uncaptioned review show the loaded and unloaded trace
and ask three reviewers to identify the driver, contact, heavier load and
end state. Require two correct readings per question and resolve reported
pops, unclear action or wrong material before sign-off. Keep the votes
separate from the reproducible checks.

## Placement, persistence and replication {#prop-state}

### Stable creation and ownership

Compile game and mod scene entries with explicit scene and placement IDs,
part reference, transform, seed, binding and initial component values.
Procedural placement uses a pinned table of biome/culture selectors, allowed
support, slope, density, spacing, protected paths and site limits. Generate
from world seed, rule revision, signed 32 m cell and candidate ordinal.
Use mathematical floor for negative cells. Compare competing candidates in
a one-cell halo by priority and full site tuple. Reject rules whose exclusion
radius exceeds that halo. A site belongs to the cell containing its original
bench centroid. Hand-authored exclusions precede procedural choices.
Player and mod requests use the same placement and cost checks. No terrain
generation dependency changes.

Define the pristine baseline by a pinned placement recipe and immutable
base support identity. Materialize accepted sites in sorted cell/site order
from scheduled simulation demand, independent of camera or worker order.
Record first admission, rejected/consumed sites and the site-to-persistent-ID
map. Never infer an old site's existence by resampling edited terrain.
Use the shared persistent allocator in both regional modes, including
player builds, contents and fracture children. A moved item retains its
origin and ID. Its current owner cell follows its committed root. Tombstone
the original placement when consumed or destroyed. Never assign authority
IDs from hashes, mesh indices, addresses or Jolt allocation order.

Use 512 m horizontal regions. A connected group has one canonical owner
(the region of its lowest persistent ID) and sorted references in all
overlapped cells. Wake, transfer and retain together. Dense active groups
use full physics. Sleep keeps exact state and a solid blocker. Due distant
groups may advance integer exposure, latched ports and fire from committed
inputs. Queue a full wake before any physical motion or structural change.
Frozen regions advance no clocks, pending hooks or debris age. Preserve
boundary work and pending ownership through unload. A disabled regional
scheduler uses the same identity and state rules with a session schedule.
Neither mode can discard unsaved changes.

### Proposed save format and replay

Introduce `luminumbra.prop_state.v1` as a bounded indexed member family.
Require `chunks/region/props.index` for enabled sessions, even if empty.
It carries magic, codec version, authority digest, placement baseline,
simulation profile, committed tick, live component versions, ordered page
keys, byte lengths and SHA-256. Immutable per-region pages are named by
canonical signed region pair and unsigned page number under
`chunks/region/props/`. Reuse unchanged pages in the outer snapshot.
Check the exact naming grammar in journaling, recovery, validation, deletion
and any supported catalogue path. Do not enumerate the disk to infer a
missing page. Never place state in a visual cache.

Use little-endian fixed-width unsigned lengths and tags, signed i64 world
millimetres, u64 identities, generations, revision counters and ticks, u32
component masks and length-delimited versioned sections in ascending tag
order. Require canonical unique keys and bounded counts before allocation.
Store full-precision position residuals, orientations, velocities and solver
continuation as explicitly typed finite IEEE bit fields where needed for
the next step. Refuse a mismatched physics precision. No native struct
dumps. Cross-check the quantized projection. Record the following lifecycle.

| Record | Durable contents and delta semantics |
| --- | --- |
| Site and creation | Origin key, source, part and authority revision, birth tick, generation, owner, site decision, immutable baseline ID. For a player build or a mod spawn store full creation and costs. A pristine generated site can reference its immutable defaults. |
| Motion and logic | Root and piece transforms, velocities, sleep/suspension, activation order, solver island and contact continuation, mass, damage, supports, joint coordinates, targets, turns, cable slack, pawl, latch, loop phase where physical, actions and port balances. Persist the deterministic solver allocator state needed to resume. |
| Custody and occupants | Slots, identities, portions, quantities, locks, lid, parent/child roles, seats and control leases. Record pending reservations, action receipts and last verified safe exit. Resolve durable actors, never a connection handle. |
| Environment and damage | Wet, snow, dirt, growth, rust, rot, wear and repair stamps, exposure remainder, fuel, burn, light, dimmer, field modes, fracture graph, spawned child IDs, debris ages and applied cut IDs with terrain revision. |
| Behaviour and delivery | Typed script slots, RNG counters, disabled state, scheduled events, pending work, last consumed commands, transaction and event cursors. Persist committed state and necessary replay inputs, exclude mixer handles, draw buffers and acknowledged network queues. |
| Removal and migration | Original site suppression, tombstone, terminal revision, reason, transfer and target owner. Update both owners atomically. Keep enough terminal identity to reject stale writes after compaction. |

Keep a revisioned dirty map of changed fields since the immutable baseline,
including explicit resets to defaults. Log each committed transition for
delivery, replay and pending checkpoint work. Save the lossless resulting
state at the checkpoint tick. Coalesce superseded values only after
preserving causally visible transitions and their sequence. Rebuild dirty
pages by persistent ID range and compact against the same baseline.
Save cost depends on dirty pages plus bounded index work. Reserve worst
case future state at admission, including children and sleeping records.

Stage props, affected chunks and beds, inventories, actors, allocator and
region ledger in the same `SaveTransaction`. Acknowledge dirty revisions
only after durable publication and only through the captured revision.
On failure keep prior bytes, retry data and callbacks uncommitted. Verify
all headers, digest closure, page membership, lengths, versions and unique
IDs in scratch. Create identities first, then resolve sites, groups and
references, then rebuild solver and caches. Reject dangling or multiply
owned items, impossible graphs, future tags and trailing bytes. Publish
once before stepping. Restore must not retrigger a sound, spend fuel, grant
items or reapply a cut.

Hash canonical **resolved state**, ordered by region, group, ID and component,
including pending transitions, allocator and gameplay configuration. Exclude
page boundaries, compression, handle values, camera and device. Register a
tagged authority contributor, extend regional and frozen projections with
an explicit projection revision, and keep nonparticipating bytes unchanged.
Replay resolved verb inputs, script event order, field observations or
their verified source revisions and per-tick hashes. Compare uninterrupted,
restored and replayed state through the next contact and a second save.

### Revision boundaries

No revisions move in this documentation lane. At each implementation landing
re-read the constants in [engineering evidence](@ref prop-evidence).

* A new member family introduces a scoped prop codec and an explicit
  prop-enabled snapshot compatibility profile. Extend `member_path_allowed`
  and recovery alongside it. For the new profile version the snapshot
  schema through `kSnapshotIndexSchema` and retain its old reader. Change
  `kJournalSchema` only if journal layout or recovery semantics change.
  Version changed regional projections through the ledger codec. Keep
  `kCreatureContentVersion` semantics for historical records. A separate
  island continuation codec must version any changed owner data against
  `common/systems/PhysicsSystem.cpp`, `kOwnerVersion`.
* For membership, scheduling or simulation rule changes bump the applicable
  `SimulationIdentityValues` authority constants once per activating landing,
  handle both regional modes, and bind effective settings and authority
  digest in `ComputeIdentityForRevision`. Bump the owning component codec
  for changed durable fields. A rider change to creature bytes also needs
  `kCreatureSchema` review. No implicit change to terrain generation,
  meshing, LMR1, indexed metadata or FSV1 for prop-local records.
* Add explicit replay variants next to `ReplayStream.h`, `PlaybackVersion`.
  Version changed replication through `kReplProtocolVersion` and any
  changed Hello layout through `kLockstepProtocolVersion`. Refuse incompatible
  save, replay and peer identities before mutation. Preserve supported
  prop-free baselines. Require an explicit, reviewed migration for any
  changed gameplay digest. Never auto-populate a legacy save.

### Multiplayer

Negotiate the authority digest, simulation/solver profile, script set,
schema versions, command capabilities and page ceilings before admission.
The server validates actor identity from the connection. A client sends
intent only. An accepted command receives an authoritative sequence and a
terminal outcome. Keep an idempotence window and refuse older replays.

* Send an initial tick-stamped, hashed baseline of relevant groups, durable
  state, support owners and terrain dependencies. Use a separate versioned
  prop stream with 64-bit identities. A changed group carries baseline
  sequence, target sequence, tick, ID, generation, previous/new revision,
  field mask and values, ordered event ordinals, dependencies and removal
  reason. Use lossless state for correction and full rotations, velocities
  and discrete phases for peers. Protect inventories and script-private
  fields by access rights. Replicate their public results and revision to
  other interested peers.
* Determine interest from the authoritative actor cell. Enter within three
  32 m cells in Chebyshev distance and leave beyond four. Retain owners,
  manipulated pieces, occupants, linked loads, active transactions and
  affected terrain across the boundary. Use a coarse changed silhouette
  and light summary out to 12 cells. Send current complete state on re-entry
  or late join. A cell exit evicts a replica without deleting the world ID.
* Prioritize interactions, transfers, break/cut, burn and topology, then
  awake motion, then dirty sleeping and distant revisions. Break ties by
  oldest unsent tick then group ID. Delta only against a fully acknowledged
  baseline. Number fragments, validate their complete digest and publish
  grouped inventory, movement and terrain changes atomically. Keep reliable
  transitions and tombstones until acknowledged. Reorder, duplicate and
  drop fragments in tests. On gap request a fresh baseline. A slow peer
  resyncs or disconnects before queue bounds are exceeded.
* Store every authoritative mutation. Relevant peers receive ordered
  changes. An absent peer catches up by baseline plus newer changes.
  Interpolate continuous pose only between confirmed ticks and step
  discrete outcomes at their tick. Replay pending local intents after
  correction. Never double-play confirmed feedback or replay historical
  transients on a baseline. Track body and prop baselines together when
  seats, grabs or carried objects cross the boundary.

## Data mods and server behaviours {#prop-mods}

Resolve the mod dependency solution and canonical package hashes once,
before opening a world. A data-only kit supplies GLBs, JSON and referenced
maps. A `SimScript` package separately binds source by digest to declared
part slots. A client cosmetic package may change approved visuals only.
Require explicit server capability grants. No native plug-in loading from
kit payloads, no client script authority, no arbitrary command strings and
no live replacement midway through a tick.

Define a small checked subset of Luau source compiled offline to versioned,
bounded instructions. Use an isolated interpreter with instruction accounting
on every dispatch and charge native queries by visited records. Never pass
untrusted code to the development evaluator. Accept only fixed-size locals,
checked signed 32-bit integers, fixed-point helpers with explicit rounding,
booleans, opaque handles and closed IDs. Provide bounded indexed iteration
in sorted order. Reject recursion, dynamic code, floating semantics, shared
globals, arbitrary tables, metatables, coroutines, wall clocks, filesystem,
network, process, OS, debug and unseeded randomness. Reconstruct fresh
call-local storage on every invocation.

| Proposed capability | Allowed operations |
| --- | --- |
| Events | `on_place`, `on_use`, `on_contact`, `on_signal`, `on_timer`, `on_break` and `on_remove` with immutable self, event, actor capability, tick and sequence. No re-entry. |
| Queries | `self.read` on declared fields, `state.get`, `port.read`, `socket.occupied`, `inventory.count` for permitted slots, `field.sample` at a declared probe and `rng.next` on a named stream keyed by world, instance, event and draw index. |
| Proposals | `state.set` on own typed slots, `drive.request`, `verb.request`, `port.emit`, `timer.schedule` and `feedback.request` by registered ID. Use next-tick commands through ordinary authority validation. No direct transform, terrain, grant, physics or another mod's state writes. |

Per instance allow 32 typed state slots, ≤1 KiB encoded state, 8 timers,
16 pending events and 64 KiB scratch per call. Cap a module at 64 KiB
source and 16,384 compiled instructions. Per call allow 4,096 dispatched
instructions, 16 bounded queries, 8 RNG draws and 8 proposed commands.
Per tick schedule ≤32 calls, 131,072 instructions, 512 queries and 256
commands across all mods within the shared journal capacity. Sort due work
by tick, package order, persistent ID and event sequence. Reserve each
call's worst case and defer intact calls with their original tick. No
allocation-dependent iteration or wall-time interrupts.

Reject undeclared imports, invalid versions, missing required scripts and
oversize code before admission. On trap, arithmetic overflow, denied
capability or per-call excess discard the entire proposal, RNG advances
and slot writes. Emit a stable failure reason and visible refusal. Disable
the binding for that instance until an authorized reset, persist and
replicate this state. Keep core behaviour usable. Queue overflow refuses
the causing optional request before commit. Mandatory events reserve
capacity or fail preparation. A host failure outside the deterministic
budget aborts the tick without advancing state. Compare replay with no
client VM. At **v1.0.0** freeze every public kit, mod, behaviour, error,
event, ID, unit, default, ordering, limit and validator contract under
SemVer. Additive negotiated features require a minor version. Breaking
changes require a major version, documented migration or explicit refusal,
and previous-version fixture coverage.

## Import bake, streaming and scale {#prop-bake}

Run an engine-owned reference bake at kit import, before visual publication.
Use a deterministic offscreen reference renderer in the import tools so
an SDK or build host can produce and verify the artefact without starting
the game. A dedicated simulation server consumes just the independently
validated authority package. Use the same bake for mods. Reject producer
impostor payloads. A failed bake leaves the last good generation active.

For every object use resolved LOD3 meshes, rest pose, bounds and materials.
Bake a full-sphere 8 × 8 octahedral grid, 64 × 64 texels per tile including
two-texel gutters. Record linear premultiplied colour and coverage, octahedral
object normal, roughness, occlusion, depth, emission and transmission masks
in ≤16 bytes per texel. Use dilation and tile-local mips. Bake up to four
representative stable silhouettes (at least intact and any permanently
changed far silhouette selected for substitution). Store pivots and coverage.
Derive tint, stamps, weather and light from retained state. Never substitute
an intact atlas for a broken wall, a closed door for an open one or a frozen
wheel for visibly rotating blades. Keep LOD3 or instanced moving pieces
where a state has no valid tile. All objects still receive a bake.

Key by kit presentation hash, LOD3 and material digests, pose, bounds,
grid, format and baker revision. Verify tile direction, coverage and
depth against independently rendered views, including poles, seams and
mirrors. Require silhouette intersection over union ≥0.90 for occupied
views and ≤2 px edge error at the handoff. Empty reference views must
remain empty. Require correct orientation and transmitted background for
glass. Corrupt a tile and require a cache miss and controlled rebake.
Compare exact reference bytes only on the pinned reference backend.

Bin by mesh, material, LOD and pass. Store instance ID, current and prior
transform, state indices, phase and bounded per-instance parameters.
Retain motion history across mesh changes and invalidate it on teleport.
Select the coarsest qualified LOD by projected error: 2 px for world
props, 1 px for held items and hero props. Switch hard with a 10% distance
band (coarser beyond 1.1 × the switch distance, finer inside 0.9 ×). Hero
props and the tree-to-impostor handover cross-fade by dither when temporal
anti-aliasing is on, and a runtime toggle cross-fades every change for
comparison. Past LOD3 draw the generated LOD4 (≤600 triangles), and draw
distant building and rock clusters as merged proxies. Consider impostors
below 32 px height and return to mesh above 40 px or on error. Tree
impostor atlases are tiered by hardware: 12 × 12 views at 2,048 px on the
RTX 4070 tier and 8 × 8 views at 1,024 px with a shorter impostor range on
the GTX 1060 tier. Every tier bakes one impostor per tree variant by
default, with a player setting to share one per species. Because per-variant
atlases outgrow a fixed cap, the resident tree atlas cap follows the VRAM
texture pool and hardware tier. Prop atlases keep the grid above. Blend neighbouring
tiles and use a single ownership mask at transitions. No double shadows,
double alpha, missing blockers or duplicated voices. Retire stale work by
generation. Geometry for interaction comes from authority even if no draw
is resident.

### Proposed count ceilings {#prop-budgets}

Qualify a 1 km² settlement with **4,096 placed props**, at least **320
interactive within 96 m** of the route centre, a boundary stack, 65 audible
contenders and an adjacent 1 km² wilderness with ≤64 props. Distributed
sleepers and distant sites do not each require an awake solver body.
The ceilings are cumulative across users of shared pools. Count physical
work per session tick, drawing per view frame and delivery per peer tick.

| Work | Ceiling and exhaustion policy |
| --- | --- |
| Placement and streaming | 64 candidates per 32 m cell, 8 cells and 512 candidates per scheduling step, queue 128 cells. Coalesce by generation, service oldest then signed cell. Keep authoritative blockers until atomic replacement. |
| Active groups | 512 nearby interactive roots, ≤64 roots, 128 support edges and 128 ports per group. At most 4,096 edge visits and 4,096 port evaluations per tick. Reserve the entire changed group. Decline a link exceeding the group cap. |
| Physics | Reserve 8,192 terrain slots and budget ≤1,024 prop bodies including sleepers, ≤128 awake, ≤256 active links, ≤4,096 candidate pairs and ≤4,096 contacts inside the shared 10,240 limits. Retain the shared 64 character owners and 128 terrain columns. Batch dormant solids into spatial blockers with reversible ID maps. Preflight wake islands, never drop a collision. |
| Solver continuation | Provide a new bounded island codec before exceeding the existing 128-body restore path. ≤1,024 body records, 4,096 contact records and 8 MiB aggregate solver bytes. Prove a 129-body save before opening that capacity. Until then keep the shared restore ceiling. |
| Environment and fracture | ≤256 roles × 8 probes per tick, ≤512 fire neighbour tests, ≤8 breaks, 64 released bodies within the physics allowance and one carve transaction per tick. Prioritize active hazards. Persist sorted remaining due work. |
| Draw and upload | ≤16,384 resident instance rows, 8,192 visible, 256 prop draws across passes, 4 million submitted prop triangles, 128 visible glass draws within those totals. Average ≤800 submitted triangles per visible instance in reference scenes, reported with the LOD histogram. ≤512 changed instance rows and 4 MiB prop uploads per frame. Rebatch or demote eligible visuals. Reject a fixture that requires hiding a visible part to pass. |
| Visual detail | Share 32 detailed rigs with bodies, ≤16 CPU morph evaluations per frame, ≤8 active targets per evaluated piece, ≤8 source lights, ≤32 contact emitters within world quotas. Reuse identical poses. Protect held and manipulated views within ≤150,000 held-item triangles per view including shadow passes, with held shadows at LOD2. |
| Bake cache | 64 views per silhouette, ≤6 MiB including mips per atlas, ≤4 atlases per object. Stage ≤2 atlases concurrently, ≤128 MiB resident GPU atlas pages. Stream by visible demand, evict by last-used presentation step then ID. |
| Sound | 1,024 logical, 64 rendered, ≤128 direct rays and 32 first-reflection paths per mix update. Cache by revision, provide dry/direct fallback, count zero allocations in the callback. |
| Save and dirty work | ≤256 KiB per page, ≤128 root records per page, ≤16 KiB per root excluding separately bounded island and contents pages. Stage ≤16 dirty pages or 4 MiB per save work step. ≤8,192 prop pages and ≤2 MiB prop index within the outer snapshot limits. A checkpoint spans as many bounded steps as needed. Never acknowledge a partial one. |
| Replication | ≤512 detailed roots plus 4,096 coarse summaries per peer, 64 changed root records and 8 pages of ≤8 KiB per tick including headers, subject to negotiated transport limits. ≤128 retained baselines, 2 MiB reliable backlog and ≤1 MiB per staged group. Reserve group closure before entering interest. Resync if the acknowledged base has expired. |
| Script work | 32 calls and 256 staged commands per tick subject to [sandbox limits](@ref prop-mods). New work cannot starve earlier due events. |

Count system-wide remaining capacity before spending any sub-budget.
An intrinsically impossible group or scene fails admission. On transient
overload postpone optional work with a saved cursor. For already active
mandatory work reserve worst-case work before admission or refuse the
tick with a diagnostic and rollback. Never integrate an incomplete island,
erase a transition or defer an active hazard indefinitely. Report admitted,
visited, deferred, rejected, queue depth, high water, drain steps and bytes
for each family. Require populated positive workloads, no missing or
unknown counters, no unplanned refusal and zero dirty uploads at rest.
Sweep dense → sparse → dense, permute worker completion, repeat with
presentation disabled and require identical authority hashes.

## Reference games

These references identify mechanics to study. The numbers in the last
column are proposed engine fixtures. They are neither extracted game
constants nor claims about another engine's implementation.

| Reference | Mechanical observation | Translation and proof |
| --- | --- | --- |
| [DayZ SA, survivor manual](https://cdn.akamai.steamstatic.com/steam/apps/221100/manuals/DayZ_Public_Alpha_Manual.pdf) | Choose among context-sensitive actions at the pointed object. | Page 8 actions. Reorder two candidates before confirmation and keep the selected ID. |
| [Arma 3, addAction](https://community.bistudio.com/wiki/addAction) | Actions carry priority, condition, position and radius. | Two actors on opposite sides of one hatch receive different eligibility from the same query. |
| [Valheim, building](https://valheim.fandom.com/wiki/Building) | Visible support feedback makes structural reach legible. | Show 3 load bands and drop an ungrounded four-link ring. |
| [Teardown](https://store.steampowered.com/app/1167630/Teardown/) | Physical destruction opens a route through a voxel scene. | One severed anchor and one cut must open the same route after two reloads. |
| [Red Dead Redemption 2, horse care](https://media-rockstargames-com.akamaized.net/rockstargames-newsite/img/manuals/en_us/RDR2-PC-MANUAL-EN.pdf) | Context links carried items, physical proximity and mount care. | One occupied mount, two available hands, one consumed item and no duplicate transfer. |
| [Kingdom Come Deliverance II, alchemy](https://www.gamespot.com/gallery/kingdom-come-deliverance-2-alchemy-potions-guide/2900-6200/) | A workstation makes sequence and counted turns visible. | A two-turn process cannot complete after one turn and a reversed half-turn. |
| [Amnesia, Frictional Games](https://frictionalgames.com/2010-09-lets-not-forget-about-physics/) | Pulling and rotating bodies gives direct physical control. | Compare pushes at 0.2 m and 0.4 m from a hinge under equal force. |
| [Half-Life Alyx](https://store.steampowered.com/app/546560/HalfLife_Alyx/) | Rummaging through physical clutter makes items accessible. | Displace three blockers, retrieve one item and retain all four poses or custody changes. |
| [Satisfactory, power priority](https://store.steampowered.com/oldnews/?appgroupname=Satisfactory&appids=526870&enddate=1725174000&feed=steam_community_announcements) | Connected consumers visibly respond to a power shortfall. | Supply two of three loads. The same low-priority load stalls in every traversal order. |
| [Enshrouded, terrain and buildings](https://enshrouded.com/en-US/news/release-trailer-changelog-everything-you-need-to-wait-for-tomorrow) | Voxel terrain and construction meet at visible boundaries. | Cut across two chunks and require a single supported boundary at near and far levels. |

## Village integration milestone {#prop-village}

Use one production culture kit, chosen in the game repository, on one
pinned route. Keep a small synthetic analogue here for headless tests.
The following objects are **example game content**. Build two structures,
a yard, dressing, two stocked containers, an articulated four-run winch,
a lit hearth, one marked glass lantern, a seat and one destructible wall.
Use at least 32 placements and exercise every producer view and joint
family with fixtures where the village does not need a particular device.

1. Verify the release from empty and warm caches. Join hand placement to
   procedural dressing. Add a data-mod object and an isolated script.
   Build a socket span, grid piece and free drop. Stack, push, topple,
   throw, mount and dismount. Confirm all resting frames and support loads.
2. Turn the winch under load, jam, reverse, lift 0.1 m and hold on the
   pawl. Switch a relay and water valve. Have AI and two peers contend for
   one lid and transfer. Consume a portion. Save mid-lift and reconnect
   while one user changes cells.
3. Run wind, rain, drainage, freezing, melt and wear. Show the repaired
   patch against the wet control. Cross both field thresholds. Review
   firelight through the glass, spread and extinguish a second fuel source.
   Listen to footsteps, scrapes, rolls, cyclic drives, contact and fire.
4. Break a wall with seam-only and pre-fractured fixtures, with and without
   an authorized anchor cut. Remove support under a stack. Verify ordered
   cues, exposed interiors, wet bed, debris and a changed return route.
   Walk to impostor distance and back, unload, reload and reconnect.
5. Replay with loss, reorder, duplicate requests, a missing optional bank,
   null playback, no graphics and a new worker order. Compare per-tick
   state and event digests with uninterrupted authority. Inject a failed
   snapshot replacement and recover the old complete village. Change one
   dependency pin and require refusal before opening.

Require a single evidence bundle linking input recipe, package, checker,
build, view, seed, source ticks, counters, worst violations, correction and
recovery traces, compiled readback, close-up and gameplay captures and
listening review. Include [feel checks](@ref prop-feel) and a deliberate
missing layer that fails the bundle. Synthetic evidence alone cannot pass
the village. Only after this milestone run the dense settlement and full
catalogue proof. Track native performance separately at v0.8.0.

## Risks and mitigations

| Risk | Mitigation and stop condition |
| --- | --- |
| Pivots disappear in flattening or diverge across LODs | Compare node-local readback, ancestor matrices and swept landmarks before publishing a generation. |
| Servo feedback adds energy or jitters at sleep | Cap work, preserve solver history and fail powered, jammed and unpowered traces separately. |
| A huge connected settlement starves other regions | Bound physical groups, use delayed ports across assemblies, reserve wake capacity and report queue exhaustion. Reject unsupported layouts. |
| A cut, spill or seat transfer commits halfway | Reserve the whole group and test rollback after each staged owner and transaction publication boundary. |
| Atlas variants exhaust memory or show stale silhouettes | Key by pose and revision, page by demand and keep qualified mesh fallback. Reject a stale intact draw. |
| Estimated acoustics hide weak cues | Match dry/wet impulse and fallback fixtures, then require blind review. Refine only the failing material family. |
| A mod changes physics through a cosmetic field | Compare authority projections, require tier and capability matches and refuse any undeclared dependency. |
| Far instances keep costing their LOD3 and break the frame triangle ceiling | Generate LOD4 at ≤600 triangles, merge distant clusters and fail reference scenes above 800 average submitted triangles per visible instance. |
| Passing isolated budgets hides aggregate overflow | Charge shared limits once and rerun the continuous route with all consumers active before increasing variety. |

## Owner decisions {#prop-open}

The owner has decided these game policies, which are independent of the
fixed producer answers.

| Decision | Ruling |
| --- | --- |
| Who can authorize a terrain cut on a shared build? | Build-group permission. The explicit cut grant stays separate from ordinary break permission, so breaking things cannot silently alter a shared foundation. |
| How long does ordinary loose salvage remain claimable? | Until collected. Salvage that is left untouched for a long time becomes a target for AI scavengers, and the flow is conserved. Scavengers carry items into their inventories or settlement stock, and those items resurface later as trade, loot or crafted goods. Nothing is created from nothing, so every item stays traceable and deterministic. Owned, occupied or supporting items are never scavenged. Measure persistent counts before tuning the age threshold. |
| How much detail does a model carry? | Held items 30,000 triangles at LOD0, hero held items up to 60,000. Placed props 12,000, hero props up to 24,000. Players, NPCs and large creatures 50,000, mobs 35,000. 2 px LOD error for the world and 1 px for held and hero items, hard switches with a 10% band and an LOD4 tail of ≤600 triangles. See the [detail budgets](@ref prop-kit-detail-budgets). |
| How does an existing prop-free world opt in? | New worlds only for the first slice. Preserve the original reader. Qualify a copy-and-verify migration separately if it is requested later. |
