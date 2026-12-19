# Prop kit v2 implementation lanes

Milestone 18 delivers the [prop kit design](prop-kit-v2.md). All 36 issues
below are **planned**. The IDs are local planning references. This document
changes no executable behaviour and records no passing implementation tests.

## Lanes and dependency waves

Nine lanes own distinct contracts. **K** handles kits and compilers, **M**
mechanisms and physics, **R** materials and rendering, **A** audio, **P**
placement and interaction, **S** coupled systems, **D** durability and
replication, **X** mods and scripting and **Q** qualification. Follow the
named dependencies within each wave. A wave closes only when its evidence
is assembled. Producer release candidates can start at the end of the first wave.

| Wave | Issues in dependency order | Exit |
| --- | --- | --- |
| 1. Producer handoff | K1, K2, K3, then K4 | A clean machine admits and rejects the same placeables, joints, materials and release sets as the engine. |
| 2. Independent foundations | K5, M1, R1, A1, P1, D1, X1, Q1 | Compile pieces, bind surfaces and establish state, placement, trust and reference fixtures. |
| 3. Working components | K6, M2, R2, A2, P2, S1, S2, D2, X2 | Exercise individual systems in isolated sessions, including persistence and script failures. |
| 4. Coupled systems | M3, M4, R3, A3, P3, P4, S3, S4, D3 | Connect moving, built, breakable and weathered objects to clients and devices. |
| 5. Activation and recovery | R4, D4, Q2 | Integrated hosts, durable transitions, all feel and overload checks. |
| 6. Village integration milestone | Q3 | One game-owned culture kit passes the entire journey. Block catalogue expansion until green. |
| 7. Scale and publication | Q4, X3 | Qualify the full catalogue and freeze the public v1.0.0 compatibility suite. |

### Acceptance and revision rules

Each issue owns its named deterministic detector. Capture the exact failing
rule and nonempty fixture on the old path or a controlled mutation, then
repeat on the fix. Keep the negative control. A missing executable, unrelated
failure, empty trace or changed baseline is no proof. Record independent
pins, commands, seed, build, scheduled inputs, actual/limit counts, worst
sample and repeat-run digest. Use [count budgets](@ref prop-budgets) and
[feel checks](@ref prop-feel) throughout. Native timing belongs to v0.8.0.
Model detail work (budgets, LOD error, the LOD4 tail, merged proxies and
variety) follows the [detail budgets](@ref prop-kit-detail-budgets) and is
tracked outside these 36 issues.

Areas use the path abbreviations in [engineering evidence](@ref prop-evidence).
New areas are proposals. Production models, lore, mappings and evidence stay
in the game repository. Only generic fixtures belong here. Coordinate with
the [body lanes](body-controller-tasks.md) using versioned fixtures until
their services land. Coordinate planned field adapters with the
[world content issues](world-content-issues.md). Require the real services
for integration.

The **Revision** line on each issue identifies its compatibility boundary.
**None** means no save or authority bump. **Rules** means increment the
applicable `SimulationIdentityValues` authority constants and bind the
effective configuration. **Save** requires a new or bumped owning codec.
**Wire** and **Replay** change their owning protocol versions. Follow the
[revision boundaries](@ref prop-state). Develop behind inactive profiles.
An isolated fixture changes no shipping revision. Combine the listed
changes once at D4 if they activate together. Any earlier independent
activation must take its own scoped bump and compatibility proof at that
landing. Never reserve a future revision number in advance.

## 1. Producer handoff

### K1 • Admit placeables and split releases

- **Depends on** the v1 fixture and reviewed parts bundle conventions, no earlier prop issue.
- **Scope** Define closed v2 manifest, geometry views, identity retirement, bench and contact geometry, typed dependencies, shard index, licence receipt and explicit v1 projection. Preserve all v1 readers.
- **Areas** `docs/schemas/`, `client/app/WorldContentKit.*`, proposed common kit admission, `tools/assets/` and synthetic bundle tests.
- **Detector** `PlaceableAdmission` compares canonical IDs, coverage, centroid, support, inventory and independent hashes.
- **Red** Offer a placeable to v1, use a vertex mean on a trapezoid, alias an ID or omit a pinned shard. Require distinct refusals and an unchanged live generation.
- **Green** V1 keeps 54 joins. Admit every object in a two-shard fixture without a biome map. Repack without changing the authority digest. Check both archive ceilings at the limit and one byte over.
- **Revision** None. New interchange and release schemas only.

### K2 • Specify rigid carriers, physical roles and markers

- **Depends on** K1 field definitions.
- **Scope** Bind sidecar pivots, body sockets, surface references, per-LOD roles, proxy and mass caps, all joint and reeving records, clip rates, contact samples, optional fracture and static morph profiles. Add a dedicated morph validator route.
- **Areas** `tools/blender/validate_glb.py`, export receipts, rig and placement companions, common kit compiler and generated GLB fixtures.
- **Detector** `RigContractRoundTrip` checks selected nodes, basis, limits, travel, mask sources and resolved marker indices.
- **Red** Inject a mixed skin, extension, 129th joint, ninth solid, lost pivot, misplaced socket, repeated endpoint marker or orphan morph. Reject each at its own boundary.
- **Green** Admit an unskinned crank, separate deformation piece, static morph, four-run line and dressing with no break set. Verify four levels, exact mass shares and no joint semantics from extras.
- **Revision** None. New input profiles only.

### K3 • Publish one physical material and acoustic registry

- **Depends on** K1 references.
- **Scope** Define pinned physical rows, surface-to-proxy mapping, acoustic bands, field and break responses, GLB and mask channels, stamp order, variant and per-placement overrides, v1 sound adapter and mandatory fallback recipes.
- **Areas** Proposed kit registry, `common/world/MaterialRegistry.*` adapter, sound and surface companion specifications and fixture bank.
- **Detector** `MaterialJoinAudit` resolves every consumer from one revision and compares authority and presentation projections independently.
- **Detector** `MaterialAlbedoBand` checks each binding's mean linear base-colour luminance against its row's measured band, which extends the terrain albedo reference.
- **Red** Swap one proxy material, supply mismatched revisions, duplicate an override, omit a fallback, exceed unit energy in a band or bind a base colour brighter than its row's albedo band.
- **Green** Resolve all contact, footstep, wet, decal, burn and break uses from a single row. A palette edit changes only visual identity. A friction edit changes authority identity.
- **Revision** None. No simulation activation.

### K4 • Ship the relocatable validator at engine parity

- **Depends on** K1, K2, K3.
- **Scope** Package shared admission, candidate and release modes, pinned exporter checks, independent manifest review, structural readback, reference probes and diagnostics. Require parity on all later profiles before enabling them. Version and advertise exactly the checks available.
- **Areas** Installed SDK tooling, `tools/assets/`, `tools/blender/`, engine admission entry points and external-consumer tests.
- **Detector** `OfflineKitParity` compares exit status, rule, location, normalized records and digests on both paths.
- **Red** Run without a checkout, remove a companion, change the exporter build, tamper with a shard or make the SDK accept a case the engine rejects.
- **Green** Run from two clean directories without network, generator, Blender or game. All first-wave mutations agree. Check a valid signed-off release and an unpinned candidate distinctly. Block production visual claims until K5 and R3 extend both tools.
- **Revision** None. SDK and report versions only.

## 2. Independent foundations

### K5 • Compile node-local meshes, skin and static morphs

- **Depends on** K4.
- **Scope** Preserve named hierarchy, immutable draws and role maps through prefab-style publication. Compile every view and variant, LMOR streams and LTEX maps. Extend offline readback and topology, density and silhouette checks.
- **Areas** `tools/asset_processor.cpp`, `tools/morph_asset_processor.cpp`, `common/authoring/`, `common/animation/` and SDK fixtures.
- **Detector** `PieceReadback` compares compiled pivots, parent transforms, target endpoints, seams, bounds and summed draw costs.
- **Red** Flatten a carrier, weld split morph vertices, reverse target order at LOD2 or exceed a held triangle cap by one.
- **Green** Round-trip all four levels, reference sockets and portion endpoints. A damaged candidate preserves the prior generation. Both validators return identical evidence.
- **Revision** None. Version derived asset formats separately.

### M1 • Reserve physical groups and prove Jolt continuation

- **Depends on** K2, K4.
- **Scope** Create movable compounds and constrained owners with measured mass and inertia, collision horizon, sleep, suspension, waking, continuous sweeps, stable callback order and a bounded island snapshot.
- **Areas** `common/systems/PhysicsSystem.*`, physics owner codecs, `common/world/GameSession.cpp`, server fixed-step harness and Jolt tests.
- **Detector** `PropIslandContinuation` compares ordered contacts and exact next-step state after worker reordering, pause and restore.
- **Red** Drop a sleep offset or warm-start contact, restore a compound as a sphere or admit a 129th body through the legacy restore bound.
- **Green** Push, topple, stack and throw with one step per tick. Restore 129 and then 1,024 registered bodies through the new codec. Uncovered groups retain motion and failed preparation consumes no tick.
- **Revision** Save for solver continuation and Rules for physics participation at activation.

### R1 • Render physical surfaces and layered marks

- **Depends on** K3, K4.
- **Scope** Compile PBR, UV0 and mask streams, decals, palette, rim, ramps, thin transmission and subsurface diffusion. Keep colour and data filtering distinct.
- **Areas** Material importer, `client/rendering/` static and skinned draws, `res/shaders/` and renderer readback fixtures.
- **Detector** `SurfaceChannels` samples a labelled swatch per channel, state, face and mip.
- **Red** Gamma-convert a mask, tint with vertex wind, swap ARM channels, change stamp order or leak diffusion across a depth edge.
- **Green** Texture and vertex masks agree within one quantization step. Verify backlight, thickness, overlap order, LOD seams and invariant physical identity.
- **Revision** None.

### A1 • Resolve markers and audible fallback recipes

- **Depends on** K2, K3, K4 and the versioned v1 branch fixture.
- **Scope** Add v2 sound bindings, sample-addressed event mapping, event IDs, dry reference mixer and authored synthetic layers. Preserve v1 contact/rustle and existing null policy.
- **Areas** `client/app/WorldContentKit.*`, `client/audio/`, `common/components/AudioComponents.h` adapter and audio fixture bank.
- **Detector** `ContactSync` measures actual onset against geometric crossing and enumerates fallback coverage.
- **Red** Shift onset by two samples, duplicate a loop marker, remove an approximation or bind an unavailable recording alone.
- **Green** Every applicable layer produces nonzero dry output without recordings. Hold ±1 sample through reversal and wrap. Null playback leaves authority unchanged.
- **Revision** None.

### P1 • Place and identify deterministic sites

- **Depends on** K1, K4.
- **Scope** Join procedural selectors, authored scenes, player and mod placements to stable site keys, exclusions, shared ID allocation and owner transfer. Include promotion from scatter and protected route checks.
- **Areas** Common placement service, `common/world/ActiveRegionLedger.*`, scene import, game-owned rule bindings and synthetic fixtures.
- **Detector** `PlacementOrder` compares accepted sites, suppressed origins, IDs and signed cell ownership.
- **Red** Reverse a boundary pair's worker completions, truncate negative coordinates, resample an edited consumed site or reuse an ID.
- **Green** Equivalent scheduling gives identical decisions and one instance per origin. All four placement sources agree on the bench pose and leave terrain generation pins unchanged.
- **Revision** Rules and Save for membership, site decisions and allocator integration at activation.

### D1 • Define canonical state, deltas and compatibility

- **Depends on** K1–K4.
- **Scope** Specify component tags, creation, updates, explicit resets, removal, page index, solver attachment, hash contribution, command ledger, digest negotiation and migration refusal.
- **Areas** `common/persistence/AuthorityContributor.*`, `common/core/SystemConfig.*`, proposed prop codecs, `common/replay/` and projection fixtures.
- **Detector** `PropProjection` compares independently resolved state against compacted pages, per-region projections and authority identity.
- **Red** Suppress a default reset, truncate a field, duplicate an owner, alter a gameplay coefficient or insert an unrecognized version.
- **Green** Reordered equivalent input yields identical resolved bytes. Every semantic mutation changes the expected projection. Cosmetic and empty-session controls preserve authority.
- **Revision** Save for new prop codecs, Rules when bound to simulation. Reserve no shipping number in the isolated harness.

### X1 • Resolve mod packages and behaviour permissions

- **Depends on** K4.
- **Scope** Solve the verified dependency set, validate tier, slot capabilities, source digest and script manifest, classify authority changes and prohibit executable code in data releases.
- **Areas** `common/mods/`, SDK manifest, package resolver and mod admission tests.
- **Detector** `PropModClosure` checks dependency order, content identity and required capabilities.
- **Red** Introduce a dependency cycle, claim a changed mass as cosmetic or request a native module from a data kit.
- **Green** Reordered valid packages resolve identically. Engine-only empty, data-only and authorized scripted fixtures admit with distinct declared capabilities.
- **Revision** None for offline resolution. Rules at D4 when the set becomes authoritative.

### Q1 • Establish independent feel and count fixtures

- **Depends on** K4.
- **Scope** Pin contact landmarks, reference mass pairs, loop samples, gameplay views, dry mixes, transaction traces and dense/sparse workload recipes. Define a complete evidence manifest.
- **Areas** Generic test fixtures, `test/common/DeterministicWorkBudget_test.cpp`, renderer and audio capture tools, SDK reports.
- **Detector** `PropEvidenceCompleteness` checks source identity, required counters, nonempty traces and worst coordinates.
- **Red** Remove a camera, marker, work counter or source tick. Supply a blank trace with every ceiling apparently satisfied.
- **Green** Independent fixture runs match. Missing, extra and misattributed evidence fails by name. Keep timing out of qualification.
- **Revision** None.

## 3. Working components

### K6 • Evaluate ACL 2.2 on presentation curves

- **Depends on** K5, Q1.
- **Scope** Compare pinned ACL and RTM against the source tracks and ordinary clip sampler. Measure encoded bytes, pose error, root and socket trajectories, loop closure and marker preservation. Retain the original path on failure.
- **Areas** Experimental compiler codec, `common/animation/AnimationRuntime.*` comparison harness, dependency notices and qualification receipts.
- **Detector** `ClipCodecTrial` evaluates keys, midpoints, seeks and 100 wraps with identical contact witnesses.
- **Red** Move an endpoint by 1 mm, change marker order or count only compressed payload without its tables.
- **Green** Select compression only at ≤75% total bytes, ≤0.5 mm and ≤0.1° errors with exact marker indices. A failed comparison deterministically selects the original. Repeat on the production set at Q3.
- **Revision** None. No codec data in authority or interchange.

### M2 • Solve drives, couplings, detents and reeving

- **Depends on** K5, M1, Q1.
- **Scope** Implement joint coordinates, bounded motors and damping, signed gear ratios, crank displacement, stops, capture hysteresis, pawl, cable slack, tension and reflected load. Publish contact ordinals.
- **Areas** Common mechanism graph, Jolt constraints, sampled curve evaluator and motion fixtures.
- **Detector** `StopTrace` and `PhaseClosure` measure limits, backlash, teeth, energy, residual displacement and repeated endpoints.
- **Red** Reverse one ratio, drive through a stop, let a slack line push, skip a tooth or duplicate a click during rest.
- **Green** Four runs lift 0.1 m per 0.4 m taken up. Hold through a jam and reverse release. Complete 100 cycles without phase drift beyond tolerance and remain still for 30 ticks.
- **Revision** Rules and Save for joint, latch, path and drive state at activation.

### R2 • Qualify close glass and extension-free emission

- **Depends on** R1, K5, Q1.
- **Scope** Accept transparent mesh draws, ordered close layers and blended overflow. Carry emission from sidecar into HDR and forward passes. Keep weather, depth and shadow ordering explicit.
- **Areas** `client/rendering/passes/GlassOitPass.*`, `client/rendering/RenderGraph.h`, lighting passes, shaders and visual probes.
- **Detector** `GlassAndLightReadback` compares transmitted linear background, ordered overlap and emissive luminance.
- **Red** Replace BLEND with cutout, remove resolve, double-attenuate a shell, zero authored emission or accept intensity 9.
- **Green** Reverse submissions over a moving checkerboard. Two neutral half-alpha sheets transmit 0.25 within 2/255. Verify 0/1/3/8, both faces, night contrast and continuous mesh transitions.
- **Revision** None.

### A2 • Drive contact, roll, scrape and machine audio

- **Depends on** A1, M1, K5, Q1. Use recorded joint inputs until M2 closes.
- **Scope** Resolve material pairs, effective mass, velocity, footsteps, modal damping and contact hysteresis. Drive machine starts, load, jams, coast and stop by actual phase and speed.
- **Areas** Physics contact adapter, `client/audio/EnvironmentalAudioSystem.*`, `MiniaudioManager.*` and mixer fixtures.
- **Detector** `MaterialContactMix` compares pair symmetry, envelope energy, state-specific layers and sample boundaries.
- **Red** Key by draw order, tie wetness to roughness, slip the loop under load or replay a contact on LOD change.
- **Green** Distinguish mass, velocity and wetness at fixed settings. Rest is quiet, a blocked crank strains and a resumed loop has the correct phase and no extra transient.
- **Revision** None. Read-only consumption.

### P2 • Unify direct manipulation and context verbs

- **Depends on** M1, P1, D1, Q1 and body A1.1/A6.1 interfaces or their qualified fixtures.
- **Scope** Share focus, paging, hand projection, lever arm, validation, command receipts, cancellation and provisional feedback across controller, pointer and AI. Integrate M2 motors before wave exit.
- **Areas** Common body/action commands, AI intent adapter, client input and interaction view, server validator.
- **Detector** `HandLoad` compares torque, hand error, accepted and denied requests and actor-equivalent traces.
- **Red** Permit remote loot, retarget a reordered list, accept two grabs or move a blocked handle by setting its transform.
- **Green** Turning, dragging and edge pushing obey the loaded joint. Player and AI issue the same verbs. A duplicate, release or lost reach produces one terminal outcome.
- **Revision** Rules and Save for reservations and action progress. Wire and Replay at D3/D4.

### S1 • Transfer catalogue items and container contents

- **Depends on** P1, D1, M1.
- **Scope** Bind item types to parts, transfer ground identities into hands, slots and sockets, check lock and lid, stack compatibility, volume, weight and nesting, and update mass on consumption and spill. Let AI scavengers claim long-untouched loose salvage, through the same custody transactions, into their inventories or settlement stock, so it resurfaces later as trade, loot or crafted goods. Never scavenge owned, occupied or supporting items.
- **Areas** `common/game/ItemCatalogue.*` adapter, `common/world/GroundObjectStore.*`, component inventory, transaction and server command tests.
- **Detector** `SingleCustodian` reconciles per-item ownership, conservation, parent cycles and expected revisions.
- **Red** Race two looters, race a scavenger against a player, replay a successful transfer, create a nested cycle, lose a partial portion or overflow a spill target.
- **Green** Exactly one actor obtains the item. Reject stale commands, preserve portion and total mass, and restore every retained item after reopening a broken container.
- **Revision** Save for inventories and custody, Rules for transfers. Preserve legacy drop bytes unless separately versioned.

### S2 • Freeze wind, water, weather and field observations

- **Depends on** M1, P1, D1, K3.
- **Scope** Join committed wind, weather, liquid body, field and zone inputs. Implement buoyancy, current and wind torque, drainage, snow, wet dose, dirt, moss, corrosion, rot, wear and repair state.
- **Areas** Common field and water adapters, exposure components, solver input staging and regional fixtures.
- **Detector** `ExposureBalance` measures displacement, signed torque, runoff conservation and ordered wear.
- **Red** Use camera water, reverse a flow vector, wet a sheltered control or advance frozen weather debt.
- **Green** Sink, float, tip and reverse under controlled loads. Rain follows drainage, melt enters once, dry controls stay distinct and a repair restores only the selected zone.
- **Revision** Rules and Save for authoritative forces, observation cursors and exposure.

### D2 • Publish and restore dirty region pages

- **Depends on** D1, P1, M1.
- **Scope** Add bounded member family, index, transaction allowlist, recovery, allocator and solver restoration, region transfer and frozen projection. Support component round trips independently of gameplay activation.
- **Areas** `common/persistence/SaveTransaction.*`, `WorldSaveService.*`, `WorldPersistenceRoundtrip.*`, region ledger and save catalogue.
- **Detector** `PropCheckpointAtomicity` compares destination bytes, deferred acknowledgements and next-tick state under staged failures.
- **Red** Delete an indexed page, add an orphan, interrupt replacement after migration or load a future version over a populated session.
- **Green** Old or complete new state survives every fault, never a mixture. Only dirty pages change. Empty and legacy sessions keep their own formats. Unload/reload never recreates a consumed site.
- **Revision** Save for prop pages, snapshot profile and regional projection. Journal only on changed recovery semantics. Rules for new ownership.

### X2 • Meter and isolate server-side scripts

- **Depends on** X1, D1, Q1.
- **Scope** Build the checked language subset, closed API, fuelled dispatch, bounded allocator, sorted hooks, typed storage, staged commands, replayable RNG and persistent refusal state.
- **Areas** `common/scripting/`, `SimScriptHost.h`, `SimCommandBuffer.h`, server event scheduler and script fixtures.
- **Detector** `PropScriptBudget` counts each dispatch, query, command, draw and allocation against the sandbox profile.
- **Red** Try an undeclared import, exceed fuel by one, exhaust scratch, fail after a staged write or request a client-side mutation.
- **Green** At-limit programs replay identically. Each overrun discards all writes and RNG advances, records the reason and disables the offending binding. A saturated tick defers whole calls in stable order.
- **Revision** Rules and Save for execution order, slots, timers, event queues and disabled state.

## 4. Coupled systems

### M3 • Release seams, fracture sets and supported debris

- **Depends on** M2, S1, S2, D2, K5.
- **Scope** Implement optional seam failure, pre-fractured children, mass and momentum accounting, spill reservations, salvage, support invalidation and expiry. Expose crack, break, impact, settle and collapse events.
- **Areas** Common fracture service, solver group allocator, custody, component codecs and effect dispatch.
- **Detector** `BreakOrder` checks event causality, child identities, mass, momentum and lifetime.
- **Red** Require fractures for an intact prop, delete interior UVs, break a seam twice, expire supporting debris or create collapse on a standing group.
- **Green** Intact-only kit admits. Both break paths conserve grams, meet momentum tolerance, preserve contents and retire only eligible debris on the recorded tick.
- **Revision** Rules and Save for topology, children and lifetimes.

### M4 • Commit anchored terrain carve with the break

- **Depends on** M3, D2 and the terrain edit service.
- **Scope** Stage authorized bounded sphere cuts, full-lattice checks, water bed updates, collateral support wake, collision refresh and halo invalidation. Join them to the same break transaction and replication group.
- **Areas** Terrain edit adapter around `common/systems/SHIELD_WorldSystem.*`, `common/world/FarEditedBake.*`, persistence and authority tests. No generator or preset edits.
- **Detector** `AnchorCutAtomicity` compares edited samples, owner generations, water, collision, affected tiles and cut receipts.
- **Red** Remove a seam neighbour, exceed the sample bound, revoke permission, replay a cut or complete an obsolete far bake.
- **Green** Unavailable preparation publishes nothing. A two-chunk cut occurs once, refreshes both sides, survives a failed save and converges after reload. An uncut break remains valid.
- **Revision** Rules and Save for cut IDs and transaction state. No terrain generation, mesher or FSV1 bump for unchanged representations.

### R3 • Bake every kit at import

- **Depends on** K5, R2, Q1.
- **Scope** Generalize octahedral baking to an installed offscreen service consuming LOD3 and materials. Include mods, pose variants, tile-local mips, cache invalidation and checker parity.
- **Areas** `client/rendering/OctaImpostor.h`, `ImpostorBake.*`, common import tools, cache and SDK reference renderer.
- **Detector** `PropAtlasCoverage` compares every tile against reference projection, alpha, depth, orientation and cache identity.
- **Red** Use LOD0, submit a producer atlas, blank an occupied tile, mirror a view or reuse a closed-state atlas after breaking the part.
- **Green** Two clean offline imports match. Every placeable has a qualified bake, silhouette overlap ≥0.90, correct glass background and a mesh fallback for unmatched poses.
- **Revision** None.

### A3 • Integrate propagation, HRTF and bounded layered destruction

- **Depends on** A2, M3, S2 and the v0.5.0 audio interfaces.
- **Scope** Bind acoustic bands to direct, reflected and diffuse paths, invalidate by state, mix head-relative cues, destruction layers, fire and ambient beds. Preserve interaction priority and virtual source phase.
- **Areas** `client/audio/AudioPropagationSystem.*`, `AudioSpatialCluster.*`, `EnvironmentalAudioSystem.*`, `MiniaudioManager.*` and device-free tests.
- **Detector** `PropVoiceSelection` compares impulse bands, chosen IDs, virtual phases, allocations and layer stems.
- **Red** Double-apply attenuation, keep a closed-door path after opening, suppress fallback debris or let source 65 evict a local click.
- **Green** Check opposite ears, 65 and 1,025 sources, reverse ordering and the 48 kHz mix. Stay within 64 of 1,024 and retain every destruction layer in an isolated no-recording run. Device and null runs agree on state.
- **Revision** None.

### P3 • Build by socket, grid and physical placement

- **Depends on** P1, P2, M2, S1, S2.
- **Scope** Implement ranked mating, resting on any viable surface, grid, free release, preview, approach sweep, support graph, load bands, sag, repair and falling.
- **Areas** Common placement and support solver, body grip adapter, build preview, command validator and region graph.
- **Detector** `SeatTrace` and `SupportClosure` measure final fit, single contact cue, ground path and release tick.
- **Red** Mirror a mating frame, allow self-support in a ring, move the grid at negative zero or play success on a blocked insertion.
- **Green** Seat both socket families, rest dressing on a movable surface, reproduce a negative grid cell and drop freely. Remove support, repair before release and repeat without repair to prove collapse.
- **Revision** Rules and Save for structural edges, costs and sag.

### P4 • Bind seats, mounts and rider controls

- **Depends on** P2, S1, D2, body B6.1 and B6.2 contracts and A6.1 custody.
- **Scope** Reserve typed occupancy, resolve mount and rider poses, channel grants, clearance, blocked exits and forced release. Keep rider, seat and grips in one correction group.
- **Areas** Common body sockets, mount control, group ownership and creature continuation adapters.
- **Detector** `SeatGroupContinuity` compares frames, inherited velocity, control ownership and link identity.
- **Red** Give a passenger control, occupy a seat twice, sever a parent during transfer or dismount through a blocked exit.
- **Green** Resolve two contestants once. Blend over six ticks, retain blocked occupancy, force a valid release and restore a moving occupied mount with no duplicate driver.
- **Revision** Rules and Save for occupancy. Bump creature schema only for changed creature bytes.

### S3 • Connect power, signals, valves and pumps

- **Depends on** M2, P2, S2, X2.
- **Scope** Resolve typed ports, bounded effort and supply, delayed feedback, relay and valve transitions, conserved pump and sluice transfers and overload behaviour. Allocate competing sinks by configured priority then ID.
- **Areas** Common mechanism graph, water owner interface, script capabilities and state codecs.
- **Detector** `PortConservation` reconciles work, liquid, ordered pulse history and load priority.
- **Red** Introduce a zero-delay loop, connect unlike units, credit a jammed motor or drain into a full sink.
- **Green** A delayed loop resumes from save. The same load stalls under shortage. Flow reverses correctly and total transferred volume balances across region boundaries.
- **Revision** Rules and Save for port graph, storage, water transfers and cursors.

### S4 • Couple burning, visible repairs and luminescence

- **Depends on** S2, R2, A2, D2.
- **Scope** Join fuel and moisture to spread, ignition, extinguishing and char. Resolve weather layers, gameplay dimmer, dead and runaway modes, point lights and feedback. Feed lost strength back to P3.
- **Areas** `common/components/CombustionComponents.h`, `common/systems/FireSpreadSystem.h`, field adapters, light and surface passes, event responses.
- **Detector** `WearReadback` and `BurnFieldTrace` compare patch contrast, moisture, ordered spread, threshold streaks and light/sound state.
- **Red** Burn a wet control, jump two ignition edges, lose exposure on unload or let light culling change fuel.
- **Green** Read worn and repaired patches through LOD2. Reproduce ignition, extinction, both field thresholds and recovery with rendering off and a second generic channel.
- **Revision** Rules and Save for burn, field and wear state. None for shading alone.

### D3 • Replicate lossless state changes by interest

- **Depends on** D2, P2, S1, X2. Include M4 and P4 group cases before wave exit.
- **Scope** Negotiate content and protocol identity, admit server verbs, page the interest baseline, prioritize and acknowledge deltas, handle corrections, privacy, reliable removals, transfers and grouped terrain dependencies.
- **Areas** `server/modes/Replicate.cpp`, `common/net/Replication*.{h,cpp}`, `LockstepSession.*`, `NetworkSim.h` and `common/network/NetworkStateHash.*`.
- **Detector** `PropInterestConvergence` reconstructs authorized projections under seeded loss, reordering, gaps, interest churn and reconnect.
- **Red** Send stale generation, wrong mod identity, unacknowledged delta, partial cut, hidden contents or lost removal.
- **Green** Two peers and a late joiner converge to permitted state without phantom props, double feedback or stale pages. Missing base forces refresh within queue limits.
- **Revision** Wire for prop stream and changed Hello layout. Rules for authoritative command admission. No additional save change for peer queues.

## 5. Activation and recovery

### R4 • Stream and instance dense and sparse scenes

- **Depends on** R3, P3, M4, S4, D3.
- **Scope** Build instance bins, state-aware LOD and impostor selection, hysteresis, immutable near/far adoption, dirty uploads and shared memory accounting. Maintain swept interaction coverage and continuous history.
- **Areas** `client/rendering/` instance passes, `TreeLod.h` companion, `FarWorldSessionController.*`, regional view source and count fixtures.
- **Detector** `PropHandoffCounts` follows each ID through activation, occlusion, eviction and return, counting draws, triangles, bytes and stale completions.
- **Red** Duplicate a handoff draw, show an intact distant ruin, exceed an upload limit or change authority with the camera.
- **Green** A bounded synthetic traversal stays within each count, idle uploads reach zero and switch error stays within 2 px for world props and 1 px for held and hero items. Camera and device permutations preserve the same authority trace.
- **Revision** None.

### D4 • Activate the common tick, save, replay and authority profile

- **Depends on** M4, R4, A3, P3, P4, S3, S4, D3, X2 and the integrated body group continuation interfaces.
- **Scope** Integrate all component writers at one host barrier. Ship scoped rules, member, projection, replay and transport revisions. Track dirty generations, recover failed publications and validate the same baseline on server and local hosts.
- **Areas** `common/world/GameSession.*`, `server/ServerWorldRunner.*`, `common/core/SystemConfig.*`, persistence, replay, network admission and compatibility fixtures.
- **Detector** `PropHostParity` compares each tick, content identity, work counts, event sequence, checkpoint and next-step physics across both regional modes.
- **Red** Step an owner twice, retain an old identity after enabling props, interrupt a cross-owner transaction, remove a pending command or restore a mismatched kit.
- **Green** Both modes reproduce uninterrupted motion after sleep, save, region transfer, restore and replay. Incompatible inputs refuse before mutation. Prior supported prop-free worlds retain exact bytes and engine-only hosts require no game content.
- **Revision** Rules, Save, Replay and Wire for the activating changes, accounting for any already landed bumps. Publish a before/after compatibility matrix for each owning constant.

### Q2 • Enforce feedback and overload end to end

- **Depends on** D4, Q1, K6.
- **Scope** Join old/new semantic state, physics contact, marker onset, dry stem, visual pose and fallback disposition. Sweep mechanisms and compiled meshes, check all shared budgets and prove script and device isolation.
- **Areas** Common trace tooling, collision and topology fixtures, renderer readback, dry mixer, replay and SDK evidence checks.
- **Detector** `FitSweep` and `FeedbackCoverage` aggregate all [per-system feel rules](@ref prop-feel) with a transition denominator.
- **Red** Remove one detent sound, introduce a 2 mm overlap, silently change an inventory, omit one counter or duplicate contact during correction.
- **Green** Every semantic transition maps to a visible and authored audible response with a disposition. Fit, weight, settle, loop, glass and wear tests pass at normal and reduced detail. No unplanned overflows or state drift.
- **Revision** None. Evidence only.

## 6. Village integration milestone

### Q3 • Qualify one working village before expanding production

- **Depends on** Q2 and an independently reviewed MIT release of one culture kit from the game repository.
- **Scope** Run the [whole village route](@ref prop-village) as one connected session. Include buildings and dressing, winch, containers, live fire, wall and cut, weathering, full audio, seats, scripted and data mods, two peers, AI and a late join.
- **Areas** Engine scenario harness, external game-owned composition, replay and failure injection, offline checker, native capture and listening evidence.
- **Detector** `VillageContinuity` joins one release pin, ordered action ledger, state and event digests, captures, count profile and review results.
- **Red** Remove one layer, supply an unrelated audio take, silently roll back a cut or substitute a synthetic-only receipt.
- **Green** Complete every route step twice including the interrupted save, jam, rollback and reconnect. Review close-ups, gameplay views and real device mix separately from silent render captures. Correlate every layer to the same source ticks. Require the blind review and detector verdicts together.
- **Revision** None. Any corrective change returns to its owning lane for a scoped review and new red/green control.

## 7. Scale and publication

### Q4 • Qualify settlements, wilderness and the complete catalogue

- **Depends on** Q3.
- **Scope** Admit the roughly 280-object catalogue, four levels plus variants, shared and split dependencies, mod kits and fauna previews. Run the dense and sparse route with full interest, storage, solver and mixer load.
- **Areas** Asset release and SDK qualification, synthetic scale fixtures, deterministic work telemetry, game-owned catalogue inventory and evidence store.
- **Detector** `PropCatalogueScale` reconciles all objects and bakes with the workload and shared capacity ledger.
- **Red** Miss one object, omit a variant bake decision, allow one excess contact, lose a dirty sleeper or fail to drain the sparse boundary backlog.
- **Green** Every object places and bakes. At least 4,096 props per dense square kilometre and 320 nearby interactive objects meet all ceilings in both directions. Reordered runs retain hashes, no stale removals and no idle transfer work.
- **Revision** None for qualification. New gameplay packages require reviewed content digests and the declared compatibility policy.

### X3 • Freeze the public mod and producer contract at v1.0.0

- **Depends on** Q3, Q4, X2, K4.
- **Scope** Publish SemVer guarantees for all exposed schemas, IDs, slots, defaults, commands, units, limits, diagnostics and tools. Ship offline conformance fixtures and document supported package migration and refusal.
- **Areas** Public SDK, mod manifest and script API catalogue, compatibility tests, producer documentation and release evidence.
- **Detector** `PropPublicCompatibility` compares old and candidate consumer results against the versioned contract inventory.
- **Red** Remove a verb, recycle an ID, lower a supported limit or change a diagnostic under a compatible version.
- **Green** A previous independent producer and script fixture admit unchanged. Negotiated additions preserve prior behaviour. A breaking version has an explicit migration or pre-mutation refusal.
- **Revision** None for the compatibility gate. Breaking behaviour requires a major API version and the applicable owning revisions.
