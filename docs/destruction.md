# Destructible props {#destructible-props}

A destructible prop is an ordinary object that also carries a pre-fractured twin: a
fragment GLB plus a small JSON sidecar. Breaking is optional per object and is never
required for a kit to be admitted. When an object does break, it falls apart along the
seams the maker drew, in readable stages, and settles into clean rubble.

This page is the contract for the fragment files, the deterministic runtime and the
persistence and replication codecs. The runtime lives in
`src/luminumbra_common/systems/DestructionSystem.h`; the saved state in
`src/luminumbra_common/components/DestructionComponents.h`.

## Fragment contract {#destruction-fragment-contract}

An object opts in with one optional part key, `"fracture": "<glb key>"`, pointing at a
fragment GLB. A sidecar next to it, `<name>.fracture.json`, uses schema
`luminumbra.fracture.v1` (`docs/schemas/fracture-sidecar.v1.schema.json`).

The GLB holds one root node and one child node per fragment. Node names are the stable
fragment ids (`^[a-z][a-z0-9_]{0,31}$`, sorted, unique). Each fragment node carries the
rest pose of the piece in the intact object and a mesh of at least two primitives: the
outer faces use the fragment material and the cut faces use an interior material, so
the seam looks like freshly broken stone, wood or metal rather than the weathered
surface.

The sidecar carries everything the simulation needs and nothing it can derive:

- `glb_sha256` pins the exact GLB bytes. A sidecar whose pin does not match refuses.
- `fragments[]`: `id`, `material_id`, optional `interior_material_id`, `stage`
  (`crack` or `break`), `grounded`, a box `collider` (center and half extents in
  metres) and an optional `mass_g`. Without `mass_g` the mass is the collider volume
  times `density_kg_m3` (50 to 20000), which defaults to 1800 when the sidecar omits it.
- `links[]`: support links between neighbouring fragments with an integer `strength`.
  Links are sorted and unique, and every non-grounded fragment must be connected to a
  grounded one at rest.
- `carve.spheres[]`: optional terrain-carve spheres in object space.

Fragments in the `crack` stage are the chips that fall at first damage; `break`
fragments fall when the object breaks or loses support.

Two validators enforce the same rules and share rule ids (`fracture.*`, `sidecar.*`,
`glb.*`):

- Offline, authoring gate: `tools/blender/validate_fracture.py` (also checks mesh,
  material and bounds through the shared GLB validator).
- Runtime gate: `Luminumbra::Destruction::load_fracture_set`. It checks structure and
  the GLB node table and never reads meshes.

Both refuse a set rather than repairing it, so a bad kit never reaches the simulation.

### Caps {#destruction-caps}

Every cap is a count budget, not a time budget.

| Cap | Value | Why |
| --- | --- | --- |
| fragments per object | 64 | Link and state bitsets fit fixed arrays; a snapshot stays under 3.2 KB. |
| links per object | 256 | Four 64-bit words record which links are cut. |
| carve spheres per object | 4 | One byte of applied mask; four spheres already shape a doorway. |
| awake debris bodies per region | 256 | Bounds the physics work of one collapse; overflow collapses in place. |
| frozen rubble records per region | 1024 | Bounds saved and replicated state; oldest-settled culled first. |
| debris lifetime | 600 ticks | 20 s at 30 Hz, then a lingering piece freezes where it lies. |
| release wave | 3 ticks | Gap between support-loss waves, so a collapse reads as a cascade. |
| carve retry limit | 8 | A terrain edit that keeps refusing is given up. |
| staged events and impacts | 4096 each | Separate buffers until `clear_events()`. Overflow increments `dropped_events` and leaves structural damage delivery intact. |

## Runtime {#destruction-runtime}

`DestructibleComponent` is the opt-in marker and the whole simulation truth: integer
health (`damage`) against plain-number thresholds (`crack_threshold`,
`break_threshold`), a stage, millimetre positions, quantised int16 quaternions and
integer velocities. It does not depend on any material registry. A registry with zero
instances does no work, never creates the physics world and contributes nothing to any
hash, so the canonical headless roster stays byte-identical.

### Stages and events {#destruction-stages}

Stages move forward only: intact, cracked, broken, settled.

1. Damage accumulates. At the crack threshold the crack-stage chips near the hit
   release and weak links near the hit are cut.
2. At the break threshold every link and fragment within `cut_radius_mm` of the hit
   is cut. Support is re-propagated from the grounded fragments; whatever is no longer
   connected falls in waves, one wave per hop of distance from the cut.
3. Released fragments become dynamic bodies with a deterministic impulse (radial blend
   of the hit direction, falling off with distance, plus seeded jitter).
4. Debris that sleeps, or outlives the lifetime, freezes to a quantised rubble pose.
   When nothing is left in flight the object is settled and stops requesting ground.

The stream of `DestructionEvent` records is the staged hook for layered audio and VFX:
`Cracked`, `Broken`, `SupportLost`, `FragmentReleased`, `FragmentSettled`,
`ObjectSettled`, `CarveApplied`, `CarveRefused`, `RubbleCulled`, `FragmentLost`. Events
are not hashed. Playback of the crack, break, settle and collapse layers is a later
slice; the runtime only guarantees the order and that each event carries its tick.

### Debris physics {#destruction-physics}

The private Jolt world in `src/luminumbra_common/destruction/DebrisWorld.h` advances at
30 Hz with two collision substeps, continuous box collision and single-threaded jobs.
It shares the Jolt runtime lease with `PhysicsSystem`. Each world owns its own bodies,
handles and solver state. Nearby intact props supply static fragment boxes while debris
is in flight. An entirely intact registry still creates no debris world.

Identical inputs on the same machine and build give the same quantised rubble poses
and ordered impacts. Inputs include the avatar snapshots, terrain samples, carve
results and damage arrival order. Jolt floating-point results have no cross-machine
guarantee. Clients snap to authoritative millimetre positions and int16 rotations.

#### Avatar exchange

Before each authority tick, pass a complete snapshot to
`DestructionSystem::set_avatar_proxies`. Each `Destruction::AvatarProxy` describes a
vertical capsule by stable avatar ID, world centre, radius and half the cylinder
height excluding caps, all distances in millimetres. Use unique IDs. The first valid
entry per ID wins and both dimensions must be positive. The system copies the snapshot
and retains it until replaced. Pass an empty snapshot to remove all avatars.

The private world visits proxies in stable ID order. New or resized capsules start at
the supplied centre. Existing capsules move kinematically to the new centre over one
tick. Omitted IDs disappear before collision detection. Capsules deflect debris with
restitution 0.4. No main-world body is read or written during the debris step.

After the tick, consume `impacts()` once in stream order, then call `clear_events()`
after reading both streams. For `ContactKind::Avatar`, resolve `target.stable_id` in
the main world. Queue the push and suggested integer `damage` for the next main-world
tick. For a push in millinewton seconds, multiply each `normal_milli` component by
`impulse_milli_ns` in 64 bits and divide by 1000, truncating toward zero. The game
owns the avatar response. Never feed a response back into the current step.

#### Terrain sampling

`set_terrain_height_sampler` accepts a deterministic function of world x and z in
millimetres returning surface y in millimetres. The authority supplies a stable view
after all carve attempts for the tick. Active pieces share 32 m square Jolt
heightfields on a world-aligned 500 mm grid. Each tile samples both edges, x varying
fastest. Tiles follow the pieces and expire when no longer needed. A successful
carve, including a partial or retried carve, invalidates cached tiles before the step.
Set the sampler again after other terrain edits. The lost-piece check uses the local
surface under the centre of mass, so deep craters can hold rubble. An empty sampler
restores the flat 24 m half-extent slab at each active object's `ground_y_mm`.

#### Contact impacts and damage

`Destruction::DebrisImpact` carries the tick, source object and fragment, target
kind, ID and fragment, impulse-weighted world contact point in millimetres, and the
normal pointing from source to target scaled by 1000. Terrain has ID zero. Avatars
and terrain use fragment `0xFF`. For two moving fragments the lower object ID and
fragment index sort first and identify the source.

Jolt reports added and persisted manifolds before the solver runs. The listener
sums the normal impulses from `EstimateCollisionResponse` and rounds to millinewton
seconds. This pairwise estimate can differ from the final solver impulse during
simultaneous contacts. A closing speed of at least 1 m/s and impulse of at least
1 N s are required for an event. A speculative gap must close within the substep.
Per tick, events sort by source and target identities. Only the strongest contact
per pair survives, breaking ties by position then normal. Events are transient and
excluded from the component hash.

Avatar hits suggest damage from 20 N s. Structural hits qualify from 50 N s.
Each qualifying hit gives one damage point per whole N s. For structural damage
the target must be an attached piece of a different object at an earlier stage.
Broken debris can damage intact or cracked props, and cracked chips can damage
intact props. This ordering and monotonic stages prevent reciprocal break loops.
Only the strongest eligible hit per target object queues damage, with the first
in stream order winning a tie. Its `damage` field records the queued amount.
The queue drains on the next destruction tick, outside Jolt callbacks. Clearing
events leaves queued requests alone. Like external damage requests, pending hits
are transient across a save and restore.

### Terrain carve {#destruction-carve}

When an object breaks, each carve sphere is handed once to an injected `CarveHook`.
The server can wire it to the existing terrain edit path as follows.

```cpp
system.set_carve_hook([&](const Systems::CarveRequest& request) {
    const glm::dvec3 centre = ToWorld(request.center_mm);
    const double radius = request.radius_mm * 0.001;
    if (!world.PrepareTerrainVoxelEdit(centre, radius)) {
        return false;
    }
    world.EditTerrainVoxel(centre, radius, /*fill=*/false, &physics);
    session.NotifyGroundObjectEdit(centre);
    return true;
});
```

A false return retries on later ticks up to the retry limit, then the carve is
refused and an event says so. The carve itself persists through the terrain edit path;
the component saves only the applied mask, so a carve is never applied twice.

## Persistence and replication {#destruction-persistence}

Save record: one versioned JSON object per destructible (`encode_destructible`,
strict `decode_destructible`). Settled and rubble state round-trips exactly. In-flight
fragments restore as awake bodies at their saved pose and velocity, which is a sensible
continuation rather than a bit-exact one. Decode refuses unknown versions, a digest
that does not match the registered fracture set, out-of-range numbers and records whose
stage disagrees with their fragments, without touching the output.

Replication uses two small binary records under a byte budget
(`encode_replication`):

- `StageDelta` (about 85 bytes): stage, damage, ticks, hit, cut-link bits and carve
  state. A client can rebuild the collapse cosmetically and start staged audio from it.
- `RubbleSnapshot` (49 bytes per live fragment): authoritative states and quantised
  poses. Clients snap to it.

Deltas go first, snapshots fill what is left, and anything that does not fit is
deferred to the next call and never dropped. At least one record is always sent so a
tiny budget cannot starve a peer.

### Revision bump {#destruction-revision}

This slice changes no saved authority and wires nothing into a save, so it needs no
`kAuthorityRulesRevision` bump. The bump belongs to the change that stores
`DestructibleComponent` records in a world save or the replication stream.

## Known gaps {#destruction-gaps}

- `GameSession` still needs to supply avatar snapshots and terrain heights, consume
  avatar pushes and damage, and connect the carve hook, world save and replication
  stream. The runtime and codecs work independently of that integration.
- The exchange covers supplied kinematic capsules. Other main-world bodies need
  explicit proxies. A heightfield represents one surface per column and cannot
  describe overhangs or stacked cave floors.
- The sidecar hash is checked against the GLB bytes but is not yet pinned in the kit
  manifest; the manifest owner decides whether it sits beside the `glbs` map or in a
  new key.
- Clients rebuild the collapse cosmetically from the delta and snap to the snapshot; the
  client renderer for fragments is not part of this slice.

## Tests {#destruction-tests}

- `test/destruction/destruction_test.cpp` (`destruction_test`): loader accept and
  refusal, thresholds, stages and event order, support propagation, replay hash
  equality, carve hook once-only and retry, caps, persistence round-trip and refusal,
  replication budgets, and zero-instance hash stability. The drop tests compare
  flat support with a ramp and a delayed crater, exercise moving and removed avatar
  capsules, check deferred wall damage and quiet resting contacts, and compare
  replayed impacts and rubble hashes.
- `tools/blender/test_validate_fracture.py` (`FractureContractPython`): the offline
  validator against the same synthetic wall, with one test per refusal rule.
- The wall itself is generated by `test/fixtures/fracture/make_fracture_fixture.py`.
