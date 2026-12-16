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
   When nothing is left in flight the object is settled and its ground slab is removed.

The stream of `DestructionEvent` records is the staged hook for layered audio and VFX:
`Cracked`, `Broken`, `SupportLost`, `FragmentReleased`, `FragmentSettled`,
`ObjectSettled`, `CarveApplied`, `CarveRefused`, `RubbleCulled`, `FragmentLost`. Events
are not hashed. Playback of the crack, break, settle and collapse layers is a later
slice; the runtime only guarantees the order and that each event carries its tick.

### Debris physics {#destruction-physics}

Debris runs in a private deterministic Jolt world (`destruction/DebrisWorld.h`) stepped
once per tick with fixed step and single-threaded jobs. The existing `PhysicsSystem`
only hosts sphere and capsule owners with a fixed body budget, so box debris does not
fit it; the private world shares the same refcounted Jolt runtime lease. Cross-machine
float determinism of Jolt is not claimed here: the persisted rubble pose is quantised,
and replication snapshots let clients snap to the authority.

### Terrain carve {#destruction-carve}

When an object breaks, each carve sphere is handed once to an injected `CarveHook`.
The server wires it to the existing terrain edit path:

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

- Debris does not collide with avatars or the main physics world, and rests on a flat
  per-object ground slab at `ground_y_mm`, not on the terrain collider.
- No contact-impact events; damage arrives only through `queue_damage`.
- Wiring into `GameSession`, the world save and the replication stream is left to the
  integration slice. The codecs are ready and tested on their own.
- The sidecar hash is checked against the GLB bytes but is not yet pinned in the kit
  manifest; the manifest owner decides whether it sits beside the `glbs` map or in a
  new key.
- Clients rebuild the collapse cosmetically from the delta and snap to the snapshot; the
  client renderer for fragments is not part of this slice.

## Tests {#destruction-tests}

- `test/destruction/destruction_test.cpp` (`destruction_test`): loader accept and
  refusal, thresholds, stages and event order, support propagation, replay hash
  equality, carve hook once-only and retry, caps, persistence round-trip and refusal,
  replication budgets, and zero-instance hash stability.
- `tools/blender/test_validate_fracture.py` (`FractureContractPython`): the offline
  validator against the same synthetic wall, with one test per refusal rule.
- The wall itself is generated by `test/fixtures/fracture/make_fracture_fixture.py`.
