# Distant world and distant simulation contract

Status: accepted contract, September 8, 2026; release-scope clarification
October 14, 2026. This is the target contract. The [implementation and acceptance
gap map](distant-world-implementation-status.md) and
[release notes](release-notes-v0.3.0.md) distinguish implemented source from
planned work and pending evidence. Generation, meshing, queues, residency, upload
accounting and renderer integration are implemented; normal presets still lack
immutable authority and fall back from the default Ladder request to Legacy.
Saved-world far production authority remains fixture-only until its v0.3.2 consumer;
the renderer reports an explicit unavailable/refusal diagnostic.

Indexed authority durability and rehydration are implemented, with native qualification pending.
Durable completed work and ground-object continuation, durable regional fields/weather/scent/energy
and regional foliage/water continuation (issue #242) are implemented for v0.3.2
(in preparation), with native qualification pending. The per-system continuation and transaction requirements below
remain qualification obligations after implementation. In v0.3.3, active regions select idle eviction independent of streamed
chunks and fixed-tick regional water by default, with profiling deferred to
v0.8.0 under [issue #610](https://github.com/d-addison/luminumbra/issues/610).
No current-candidate native qualification is claimed and no acceptance threshold
is waived by source landing.

## Scope

- The view radius is **16 km from the camera** and the world has **no fixed
  edge**: terrain streams procedurally in every direction. The addressable
  extent is set by the packed chunk identity (`Chunk.h`, ±2^20 chunks of 16 m,
  about ±16,777 km on each horizontal axis; coordinates are masked, never range
  checked). World positions are 32-bit floats. By owner decision (September 8,
  2026) the contract requires qualification within 32 km of the world origin,
  where positions keep sub-centimetre precision; the camera-relative
  (floating-origin) precision work that would qualify the full addressable extent
  is deliberately residual scope, not an open contract gap. Chunk identity,
  region identity, persistence and hashing are integer-addressed and unaffected.
- Distant caves are real: long interior sightlines from inside caverns and
  tunnels, coarse real interiors visible through cave mouths from outside, and
  openings, overhangs and arches kept as silhouette features to the full radius.
- Every terrain edit is carried into every coarse tier at that tier's sample
  spacing. Whether an edit smaller than the spacing appears at a tier depends on
  the sampling phase; it is neither guaranteed to vanish nor to appear, and a
  sampling-phase test matrix documents the behaviour per tier.
- The far representation is volumetric coarse signed-distance tiers. Raising the
  camera far plane over the existing heightfield far tiles does not satisfy
  this contract.
- Simulation over distance runs only in **persistent active regions** and only
  while the world host runs. There is no wall-clock progression while a world is
  shut down.
- Ordinary client startup has audio on by default; qualification, preview and
  capture commands pass `--no-audio` explicitly; nothing in this contract depends on audio.

## Three explicit sets

Current behaviour: live chunk residency is the union of one adaptive disc per
anchor (at most 32 chunks, 512 m, reduced to 24 or 20 chunks under generation
pressure and further when several anchors share the budget,
`SHIELD_WorldSystem::streaming_radius_for_pressure`); far rendering is a
separate camera-relative set of pristine heightfield tiles to about 3 km with
authoritative volumetric overlays captured from resident chunks; simulation
systems tick every registry participant regardless of residency; wind, weather,
aether ambience, scent, soil and irrigation are fixed grids anchored on the
spawn point. A host-side active-region ledger and scheduler foundation exists
(`sim.active_regions`, enabled by default for v0.3.0; see [active regions](active-regions.md)),
but no distant-simulation consumer uses the schedule yet.

This contract separates three sets that may overlap but are never equated.

| Set | Meaning | Owner |
|---|---|---|
| Render visibility | What the client draws: the live chunk disc plus volumetric far tiers out to 16 km. Rendering never mutates or activates world state. | Client `FarLodSystem` and the render passes |
| Simulation activation | Which 512 m regions advance state: persistent active regions ranked and scheduled by the host. | Host `GameSession` through the active-region ledger |
| Storage residency | What is held in memory and on disk: chunk lattices in the live disc, regenerable far-tile caches, durable region records and the far authority overlay. | Persistence and streaming |

Camera position, noclip flight, disabled rendering and coarse rendering never
create or wake an active region. The host's simulation anchor for the local
player is the last walking feet position; noclip and debug-camera movement do
not move it, and it is persisted with the ledger and restored before the first
tick. A differential test proves that host activation, scheduling and
authoritative hashes are identical with the camera elsewhere, in noclip, or
with rendering disabled.

## Distant-world representation

### Tier ladder

Far terrain is a ladder of five nested, world-origin-aligned volumetric tiers.
Each tier stores sparse 5×5×5 signed-distance bricks and is polygonised per tile
with Marching Cubes; a brick record exists where the field crosses zero.

| Tier | Sample spacing | Brick edge | Tile edge | Drawn to (horizontal) |
|---|---|---|---|---|
| V1 | 4 m | 16 m | 512 m | 1,024 m |
| V2 | 8 m | 32 m | 1,024 m | 2,048 m |
| V3 | 16 m | 64 m | 2,048 m | 4,096 m |
| V4 | 32 m | 128 m | 4,096 m | 8,192 m |
| V5 | 64 m | 256 m | 8,192 m | 16,384 m |

Distances are horizontal (XZ) distances from the camera to the nearest point of
a tile. Spacing over outer radius is constant (1/256 rad), so screen-space
sample density is uniform across the ladder. Multi-tier residency and draw
ownership are new machinery with an explicit arrival-state rule: the coarser
tier is always resident and drawn beneath the finer one with a one-brick
overlap; a finer tile replaces the coarser surface inside its band only once it
is built and uploaded, and until then the coarser surface stays visible, so a
missing or late tile is never a hole; ownership at the live edge is decided
against the live chunks that are actually meshed and uploaded (including cave
ceilings and floors), replacing today's camera-region skip; the transition rule
(finer wins by depth bias; no stitching topology) must be proven on walls,
ceilings, arches and overhangs, not only on open ground. The live disc, its three live detail
levels and the bounded full-lattice cave neighbourhood are unchanged; long
interior sightlines come from V1 and V2 bricks, which sample the same cave
field.

One tier table replaces the separate far-range constants and the differing
1,536 m and 3,000 m horizon figures in code, comments and gates. The table is
declared first and adopted by runtime streaming and the gates in the slices
that build the tiers, so the replacement is staged rather than optional.

Current behaviour: two pristine heightfield tiers (4 m to 768 m, 8 m to about
3,000 m) with a 3,200 m far plane; edits reach far tiles only through
authoritative SDF brick overlays captured from chunks that are still resident,
because the far store is never attached to a save directory at runtime; full
lattices exist only for chunks generated or retained at the full live detail
level, while chunks first generated at a coarser level carry heightmaps only.

### Far-range declaration and compatibility

`src/luminumbra_common/world/FarTierTable.h` declares the
ladder above as a header-only `constexpr` table in `Luminumbra::World`. New
volumetric far code reads this table instead of introducing local range
constants. For tier number `t` in 1 through 5, sample spacing is
`4 * 2^(t-1)` metres, brick edge is `4 * spacing`, tile edge is
`128 * spacing`, and horizontal outer radius is `256 * spacing`.

The source API exposes `kFarTierCount`, `kFarTierTable`, the one-based
`FarTierAt(t)` accessor, and `kFarOuterRadiusMeters`. Each `FarTierDimensions`
entry has integer metre fields `sample_spacing_meters`, `brick_edge_meters`,
`tile_edge_meters`, and `outer_radius_meters`. `FarTierForHorizontalDistance`
returns the one-based nominal band owner for an XZ camera-to-nearest-tile
distance: V1 owns `[0, 1024]`, then each tier owns
`(previous outer radius, own outer radius]`. Exact radii belong to the finer
tier, including V5's outer edge. Actual live coverage, arrival fallback and
one-brick overlap remain obligations of later slices.

This is a source API addition, with no serialized file, record, field, artifact
key or feature switch added to the engine. An absent header fails compilation;
invalid table dimensions fail its compile-time invariants. `FarTierAt` refuses
zero and unsupported or future tier numbers with `std::nullopt`, without
clamping or indexing out of bounds. The distance accessor returns
`std::nullopt` for negative, non-finite or beyond-horizon values. There is no
runtime table loader or format version to accept, migrate or reinterpret.
`test/common/FarTierTable_test.cpp` adds five cases
to `common_tests` covering the published values, nesting, angular density,
exact boundaries and invalid inputs; a missing source fails configuration or
build, and a broken contract fails its tests.

The legacy two-tier heightfield path remains pinned to F1 = 768 m,
F2 = 3,000 m, fragment clips = 176 m and 3,050 m, and camera far plane =
3,200 m. Removing the unreferenced `NEAR_FIELD_DISTANCE` and
`FAR_FIELD_DISTANCE` declarations changes no consumer. The frontier gate
continues to assert the reported missing-region count for the runtime wanted
set, without independently computing a coverage radius. Its existing
`luminumbra.farlod_horizon.v1` artifact still writes the historical
`thresholds.f2_outer_range_m` value 1,536; the gate never reads that field.
That value is retained solely to preserve artifact bytes and is not the
runtime horizon. No frontier capture or wider-radius qualification is claimed
by this declaration. Runtime constants, gate assertions, payloads, world
hashes and configuration remain unchanged.

### Vertical coverage and the cave field

The cave field carves without a lower bound, so pristine coverage is bounded by
requests rather than by any preset or live-streaming property: a tile's
pristine span is initialised to its surface band plus a contract default of
256 m below its lowest surface height (a number chosen for this contract, not
a property of today's streaming), and extended, upward and downward, by every
anchor, camera and sightline depth request that reaches the tile and by any
durable chunk record above or below it. Requests are bounded per frame, the
encoded span bounds are stored in the tile record, and discovery walks only
the span, so a camera descending a deep cave extends the spans of the tiles
around it without any unbounded column scan, and deep interior sightlines
beyond the requested span appear as the request grows. Pristine bricks sample the same terrain and cave density
composition the live path uses. At spacings of 8 m or less (V1 and V2) the full
cave router is sampled unchanged. Both coarse modes keep analytic openings to
16 km and filter noise at V3, while `BoxFiltered` also filters noise at V4 and V5.

The [cave-dense review](@ref far-cave-measurement) selects `BandLimited`
for its steadier silhouette and lower geometry cost beyond the 4 km noise cutoff.
At V5, `BandLimited` retained 97.29% of the V2 surface profile with 0.26%
phase flips and 33,244 triangles, while `BoxFiltered` retained 11.74%
with 30.49% flips and 126,554 triangles.
`BandLimited` lost all 12 reference mouth centres at V5 while `BoxFiltered`
retained 10 but opened 88.34% of the columns blocked in V2.
Openings, overhangs and arches must still retain their silhouettes to the
full radius, and acceptance stations must cover deep interiors and distant
mouths beyond the noise cutoff.

Qualification must pin the cave-dense revision and identity. The packaged
`worlds/atlas/presets/cave_dense.json` uses schema 9 and sampling revision 3.
The revision-6 fixture is frozen in `worlds/atlas/presets-rev6/cave_dense.json`.
When comparing captures or syncing the game fixture and identity sidecar,
use shipping checksum `dd8b34e77fc8ee3d` and loader hash `a4041c5bf8d5aa0b`
including dependencies.

### Edits and the far authority overlay

Edits are baked into every tier on the world host inside the save path, after
dirty chunks are written and before far authority is notified. Bake
obligations are derived, never remembered: on every save and load, any column
whose committed chunk generation exceeds its overlay generation is due for a
bake, so an interrupted or failed bake is retried by the next save without
blocking the chunk write that preceded it, and a snapshot commits successfully
with bakes still due. A baked
authoritative brick record carries one of three states: present (sampled
signed-distance values), homogeneous air, or homogeneous solid; the two
homogeneous states are tombstones, so a brick that an edit emptied or filled is
never confused with an absent pristine brick. Absence of an overlay record means
"no authoritative override"; if an overlay record is absent for a column whose
lod-0 chunk records are marked edited, the tier is rebuilt from those durable
chunk records, never from the pristine field. Each bake writes the far authority
generation it was produced from; a client that finds an overlay older than the
durable chunk generation treats it as stale and rebuilds from the chunk records.
An interrupted bake leaves the previous complete generation in place. The far
authority overlay stores only edit-baked bricks; pristine bricks are a
regenerable in-memory cache.

### Depth, fog, shadows, horizon

- Depth uses reversed-Z with a 32-bit float attachment and a 17,408 m far plane.
  The flip lands first with the far plane held at 3,200 m so parity baselines
  attribute differences to the depth change alone. Frustum-culling planes and
  shadow coordinate extraction are audited for the changed clip convention as
  part of that slice.
- Aerial perspective extends to the ladder outer radius. The invariant is
  enforced on the composited result, including the altitude fog path: measured
  transmittance at the outer clip along any qualified sightline is at most 5%,
  with an explicit outer-distance fade if the analytic density alone cannot
  guarantee it.
- Shadow cascades still end at 250 m. Far tiles neither cast nor receive
  cascaded shadows; not receiving is implementation work (the lighting path
  needs a reliable far-surface discriminator), and the overlap between the
  cascade range and the V1 inner band is tested.
- There is no planetary curvature. The far water sheet is emitted per tile from
  column flags.

## Persistent active regions

Regions are the existing 512 m persistence regions. A region becomes
persistent-active when a replicated simulation anchor (a server avatar, or the
single-player host's player position) is inside its 512 m near disc, when any
voxel or ground-object edit touches it, or when the game pins it explicitly.

Each region carries flags (visited, edited, pinned, populated), tick stamps
(first active, last proximity, last edit, last ticked, frozen at, last save), a
state (active, reduced, frozen), a cadence shift, a water cursor, and the
content digest of its durable records at the time it froze. Regions inside any
anchor's near disc are always active at full cadence.

Scheduling is a deterministic function of host tick state only. Pressure is
measured in integer work units counted per tick (region ticks, entity updates,
water cells, page updates), never in wall-clock time; the limits are calibrated
from measured telemetry and recorded in the world's configuration identity.
Every transition-driving value (per-region pressure and hold counters, cadence
shift and phase, the last decision tick) is persisted in the ledger record and
hashed, so reduction and recovery reproduce after reload; observational
bookkeeping (last-save stamps, transaction generations, storage identities) is
persisted but excluded from the hash projection. Comparisons are strict
greater-than against the limit, work units are summed per tick before any
decision, at most one state step is applied per region per tick, transitions
are applied in the total region order, and counters reset when a region
changes state.
Regions are totally ordered by rank (pinned before edited before visited), then
by ticks since last proximity, then by region coordinates. When the counted work
exceeds the limit, the lowest-ordered regions first drop to a reduced cadence
(a power-of-two divisor with a per-region phase derived from the region key)
after a hold of N consecutive over-budget ticks, and recover only after N
consecutive under-budget ticks; when reduction is insufficient they freeze:
state is persisted with the freezing tick, nothing advances, and nothing
catches up on resume except a per-system opt-in bounded elapsed-time hook. A
frozen region thaws when it regains proximity, is edited, is pinned, or when
budget is available again in order. The per-tick schedule digest is part of the
replay trace, and a diagnostic panel shows the ledger, budgets and recent
transitions.

Budgets are measured on representative worlds before any cap is enforced.
The opt-in [simulation budget telemetry](sim-budget-telemetry.md) defines the
observational stage counts, replay comparison and additive headless artifact
used to collect that evidence; it implements no active-region scheduling.

Dirty state leaving the live disc is parked and written by the next save
instead of being discarded. Dirtiness is defined per record, not only by voxel
edits: modified water depths, fluxes, sleep and scheduling state, page bytes,
entity records and ledger entries each carry their own dirty flag. The host
autosaves on a tick interval short enough to cover a traversal capture, and
parked memory is bounded by a byte limit and a hard cap of 232210 parked
chunks (including when the byte limit is unlimited): when parking would exceed
either limit the host requests a save and keeps the chunk resident, and while
a save is failing eviction of dirty chunks stops (they stay resident) and the
failure is reported; dirty state is never dropped. Parked bytes, save latency
and failures are shown in the diagnostic panel and qualified on the historical
5,433-chunk edited save.

The ledger and deterministic scheduler foundation is implemented and enabled by default;
see [the active-region format and scheduling guide](active-regions.md) for its
canonical bytes, refusal behaviours and bounded slice boundaries. It has no
per-system consumers and no measured budget caps yet. Dirty parking,
snapshot transactions and the diagnostic panel are planned for v0.3.1.
Current default behaviour still evicts dirty chunks without a flush, the client
saves only on quit or shutdown, and the dedicated server autosave interval defaults
to 9000 ticks (five minutes at the canonical 30 Hz clock). Explicit zero disables
autosave; capture and determinism fixtures explicitly use 30 ticks.

## Per-system distant policy

| System | Near (live disc) | Distant active region | Frozen region |
|---|---|---|---|
| Terrain edits | Full lattice | Persisted chunk records plus far authority bricks | Unchanged on disk |
| Plants, soil, irrigation, living-world ladder | Every tick | Coarse cadence; each system's coarse rule is specified in its slice (rounding order, saturation, threshold crossings, environmental sampling, event multiplicity); integer-linear paths must equal k single ticks exactly, and every other path is qualified to at most one stage transition or one event of divergence per cadence period against the full-rate trajectory, with resume hooks capped at one calendar day | No advance; bounded resume hook |
| Wildlife | Full utility AI, physics avatars | Persisted; coarse needs, lifespan, reproduction and region-to-region travel at cadence; promoted to full AI on approach; travel into a frozen region parks the creature at the border until the region thaws | No advance |
| Water | Rotating cell window | Authoritative water steps on the host fixed tick (today the client host steps it per rendered frame), with eligibility from resident simulation arrays and the ledger, independent of render streaming. The cell budget is shared in indivisible units of one chunk window: shares are proportional to awake chunks, rounded down, with the remainder carried as persisted service debt; service is starvation-free in the bounded sense that every due region receives at least one chunk window within a number of its due ticks no greater than the total awake chunks divided by the per-tick window budget, a bound the diagnostic panel publishes; reduced cadences use power-of-two divisors with a common phase so neighbouring due ticks coincide, a border steps only on ticks when both regions are due (at the coarser cadence) with a paired reservation and paired accounting, and a border to a frozen region is sealed | Millimetre arrays kept, no flow |
| Wind, weather, aether ambience | Stateful world-anchored pages in C4; C1 uses a persisted fixed ambient anchor independent of respawn | A 24 m cell is owned by the region containing its centre; a page update is masked to owned cells whose region is due this tick, a partially active page seeds only its owned cells on first activation, and exchange across a cell boundary follows the same shared-boundary schedule as water (both owners due, at the coarser cadence, sealed toward frozen regions), so a frozen region's cells and digest never change; storms are owned by the region containing their centre, carry an absolute spawn tick and an active-age accumulator, advance and schedule strikes only while their region is due, and transfer ownership across a border only on a tick when the destination is due, otherwise waiting at the border; a page entering activation is seeded from seed, tick and position | Owned cells immutable; no catch-up (this deliberately replaces the energy field's catch-up rule) |
| Existing energy layer (`aether_state.efs`) | Unchanged | Under active regions its window policy is replaced by region activation with the same no-catch-up rule; its serializer never mutates state, the per-owner cadence and active-age metadata live in the ledger record (the EFS1 payload is unchanged), frozen pages hash as their stored bytes, and an all-zero layer writes no record while the snapshot index records the record as intentionally absent | Frozen pages kept |
| Scent and foraging | Spawn-anchored near facility; the scent grid is historical state and is persisted with the page records so near consumers resume continuously | Not simulated at distance; distant creatures do not use scent | — |
| Ground objects | Settle, persist, despawn | Despawn deadlines are active-age counters, advancing only while the owning region is due | Nothing advances |
| Scheduled game events | Not implemented | Deferred to a later milestone | — |

Authority is server-only on the deterministic fixed tick with per-region
seeded random streams; clients render coarse results only, and delivering
coarse state to remote clients is outside v0.3 (host-local evidence). Distant
water simulates only where its millimetre arrays are resident; a
simulation-only residency class is not part of this contract and would be a
separate decision.

Active regions persist admitted creatures and select Full or coarse simulation
from the scheduler state and anchor distance. Game data can enable [regional
wildlife activation](creature-entities.md). Scent, soil and irrigation are
spawn-anchored with `sim.active_regions` off and are stored in region-owned
world cells with it on. With `sim.active_regions` off, an empty energy layer's
non-aligned legacy cadence is preserved in an EFS1 header-only record; loading
that record with active regions on moves the cadence into the ledger's energy
ages; once C4 stores cadence in the ledger, the all-zero record omission in the
table applies without losing that phase.

Current behaviour: With `sim.active_regions` off, wind, weather and aether
remain spawn-anchored. C1's enabled path persists `ambientFieldAnchor` beside
the clock and uses it for both live ambient updates and reconstruction, so
saving a new player respawn point preserves surviving storms. These fixed grids
do not follow the player; C4 replaces them with the world-anchored pages above.

## Simulation clock and calendar

One persisted absolute tick base continues across save and load. New worlds
use a 162,000-tick day (90 minutes at 30 Hz): about 60 minutes of geometric
daylight and 30 minutes of night, set by the reduced fraction 2/3. Sunrise,
noon and sunset occur at ticks 27,000, 81,000 and 135,000. The eight-day year
and independent eight-day lunar month each last 1,296,000 ticks (12 hours).
Seasonal tilt changes peak elevation while horizon times remain fixed.

| Consumer | Legacy period with active regions disabled | Enabled calendar input |
|---|---|---|
| Plant daily light | 36,000-tick day | Midnight-origin solar phase |
| Plant annual temperature | 288,000-tick year | Linear calendar year |
| Circadian activity | 36,000-tick day | Midnight-origin solar phase |
| Migration | 108,000-tick year | Calendar spring phase |
| Stimulus time-of-day, daily temperature, fallback light | 7,200-tick day | Midnight-origin solar phase |
| Stimulus season | 432,000-tick year | Calendar spring phase |
| Rendered sun | Selected rendering calendar; legacy noon origin | Solar phase shifted by 1/2 to sky noon origin |
| Rendered season | 432,000-tick year | Calendar spring phase |
| Rendered moon | Selected rendering calendar month | Calendar day length × independent lunar days |
| Weather, storms, wind, aether | Absolute tick periods | Unchanged absolute tick periods |
| Resume cap | No enabled scheduler | One recorded calendar day |

Linear day/year phases and indices remain elapsed time. The solar phase warps
the elapsed day continuously through midnight 0, sunrise 1/4, noon 1/2 and
sunset 3/4, using integer comparisons and ratios before conversion to double.
The symmetric 1/2 path retains the original arithmetic. Seasons keep the
midwinter origin for annual plant temperature and spring offset for migration,
stimulus and sky. Simulation uses no wall-clock accumulation for these curves.

Calendar version 2 records five integer parameters: day ticks, year days,
daylight numerator/denominator and lunar days. Day ticks are in `[1, 2^31)`,
year and lunar days in `[1, 366]`, and the daylight fraction satisfies
`0 < n < d <= 65535` in reduced form. Products promote to `uint64_t` first.
The saved absolute tick is an unsigned integer below `2^62`. Missing/extra
members, unknown versions and noninteger values refuse before generation or
writing. The [engine guide](@ref simulation-clock-metadata) specifies
the complete schema, canonical bytes and refusal rules.

Unversioned two-field calendars retain their recorded day/year with symmetric
1/2 daylight and lunar month eight days. An absent calendar in an existing save
or snapshot resolves to pinned 216,000 / 8 / 1 / 2 / 8. Complete version 2
calendars retain all recorded values. Reads never rewrite anything. Successful
explicit saves preserve the two-field calendar for symmetric 1/2 daylight with
an eight-day lunar cycle; other calendars use version 2. Simulation ticks and
state are never rescaled. Snapshots are taken only on tick boundaries,
never inside a batched client catch-up. Enabled clock canonical bytes preserve `world_clock:v1:`
and its 16-byte payload for those legacy-representable calendars; other calendars
use `world_clock:v2:` and a 28-byte payload. Imported legacy calendars retain
the enabled clock's canonical hash contribution. The calendar change does not
alter replay layouts; the current configuration and preset identity contract
is described below.

With `sim.active_regions` disabled, a world that has ticked records the
completed tick in the optional `legacyAmbientTick` key of `world_info.json`, and
opening it resumes the tick counter there so wind, weather and Aether field state
and their hash components match the live world. A world that never ticked omits
the key, and an older save without the key opens at tick zero. An invalid key
value refuses the open. Biological consumers retain their legacy periods.
Explicit snapshot loads retain the running simulation tick. New disabled worlds carry
a presentation-only `renderCalendar` marker with the complete version 2 object;
it neither requires active regions nor contributes to the disabled simulation
hash. Existing unmarked disabled worlds retain symmetric 216,000-tick rendering
and omit the marker on saves. Markers survive normal saves and explicit
snapshots; explicit loads replace the rendering calendar even if metadata is
absent. Competing marker/clock authorities are refused.

The lunar period is independent of year length and solar phase.
The lunar month follows the selected calendar's recorded day length and lunar-day count. Tick zero is
full moon; default day four is the new-moon illumination floor 0.08 and day eight
is full again. Imported 36,000- and 216,000-tick days have lunar months of
288,000 and 1,728,000 ticks, so imported moon brightness can change. Environment
and direct illumination overrides retain precedence and clamping. The moon
stays opposite the sun; the disc's visible phase and shaders are unchanged.

Renderer fallbacks advance elapsed time and then warp solar angle. The default
wall-clock day derives to 5,400 seconds. Direct solar pins use the inverse
mapping for smooth release; later scenario pins retain precedence.
Debug day length changes only solar pacing. Simulation speed hotkeys retain
their existing batching and pause–16× range; ideal 16× gives a 337.5-second day.

## Persistence and format contract

Preset revision 7 retains revision 6 omission compatibility; current-format saves
without embedded packaged presets use frozen revision-6 copies. Lockstep
Hello is version 4; LREC1 uses version 3 for complete streams and version 4 for
diagnostic suffixes with an elided prefix. Both replay versions bind effective
configuration plus resolved preset/dependency content; older layouts are refused.
See the [identity contract](development/system-config-identity.md).

Unchanged: LMR1 container v2 for `chunks/region/*.lmr`
including its lod-level and flag validation, FSD2 far payload v3 (kept
decodable with its existing dimensions and validation; no longer written by the
runtime once the volumetric ladder lands), the `aether_state.efs` payload bytes
and placement, the currently shipped plant record payload, canonical in-memory serialization, the
replay checkpoint bytes and lockstep hash message. There is no obsolete-world migration.

New records, each declared before its slice lands with exact version identity,
byte order, lengths, checksums, allocation limits and section-evolution rules
in the engine guide:

| Record | Placement | Absent | Corrupt, truncated or inconsistent | Newer than supported |
|---|---|---|---|---|
| `simulationTick`, `calendar` keys in `world_info.json` | existing file | tick 0 and pinned defaults | corrupt-metadata refusal | not applicable |
| `active-regions.arl` | `<save>/chunks/region/` | empty ledger | refuse | refuse as future format |
| `field-pages.fpg` | `<save>/chunks/region/` | pages seeded on activation | refuse | refuse as future format |
| `creature-entities.json` | `<save>/chunks/region/` | no creatures | refuse | refuse as future format |
| `ground-objects.json` | `<save>/chunks/region/` | no objects | refuse | refuse as future format |
| `explored-areas.exa` (visited chunk columns and the generator revision that made each, not hashed) | `<save>/chunks/region/` | history unknown | refuse | refuse, including land from a newer generator |
| `discovered-places.dpl` (structures players have come near, oldest first, not hashed) | `<save>/chunks/region/` | nothing found yet | refuse | refuse |
| `components.cmp` (values of registered module components, by entity identity) | `<save>/chunks/region/` | no component has a value | refuse, as for an unknown or incompatible required component | refuse as future format |
| `far/v<tier>.<tx>.<tz>.lmr` (FSV1 payload, edit-baked bricks with tombstones and generation) | `<save>/far/` | regenerate or rebuild from edited chunk records | refuse | refuse as future format |
| `snapshot.json` commit index (members, content identities, generation, tick, anchors) | `<save>/chunks/region/` | legacy save without simulation records: load with defaults | refuse as inconsistent snapshot | refuse as future format |
| `aether_state.efs` (existing) | `<save>/` unchanged | none | refuse | refuse as future format |
| `plant-entities.json` (`luminumbra.plants.v2`; empty rosters retain the shared cursor) | `<save>/chunks/region/` unchanged | refuse an existing save without the v2 envelope; absent world bootstraps normally | refuse | refuse as future format |
| scent grid section of `field-pages.fpg` (the near scent field is historical state; it is persisted so near creatures that consume it resume continuously) | `<save>/chunks/region/` | re-seeded empty | refuse | refuse as future format |

Persisted creature records inventory every evolution-relevant component and
reference (creature, genome, needs, mortality and decay, thirst, circadian,
alarm, pack, territory and bias, migration, scavenging, sensing, reproduction
cooldown and courtship, coarse tier and promotion state) and the slice proves
completeness with a projection test: after every system has run, a save and
reload must reproduce the ecology hash. Records under `chunks/region/` (the
directory returned by `WorldSaveService::region_directory`) join the integrity
scan. Engine builds
that predate a record refuse a save containing it as an unknown region file;
that refusal is accepted for the pre-release format and a fixture proves it.
The far authority overlay at the save root is derived render state: older
builds ignore it and it never contributes to a world hash. Entity records
declare record and component versions, required fields, duplicate-identity and
dangling-reference rules, numeric bounds and unknown-component refusal; the
persistent identity allocator and the species/content identity used by coarse
simulation are stored with the ledger and refused on mismatch.

A save is one committed snapshot published through the commit index. The
index enumerates every authoritative member the snapshot requires (chunk
region files, the energy record, plant, creature, ground-object, ledger and
page records, the clock metadata), each with its content identity and the
generation in which it last changed, records intentionally empty or deleted
members explicitly, and lists derived members (far overlay files) separately:
a missing or stale derived member is rebuilt from the authoritative records,
while a corrupt one is refused; unchanged members are reused, not rewritten.
Catalog inspection is read-only and reports a save whose journal is pending
recovery as such; recovery and snapshot selection happen when the world is
opened, before any member (including clock metadata) is read. Existing
payload bytes carry no transaction metadata; the index does. Publication is
recoverable through a journal carrying the transaction identity and the
generation it replaces: before any member is replaced its previous file is
copied into the journal with an undo record (created members get a delete
record, deleted members a restore record), every changed member is written to
a temporary path and renamed, the previous index is retained under its
generation, the new index is renamed last, and the journal is deleted only
after the new index is durable. On load, a journal whose transaction is not
the committed index is rolled back in reverse order before the index is read;
a journal whose transaction matches the committed index is stale and deleted.
Members whose content identity disagrees with the index are refused as an
inconsistent snapshot and a required member that is missing is refused. A save
is legacy only when it has no index and no new-format record; any new-format
record without an index is refused as inconsistent. A save with zero dirty chunks
still publishes the clock, ledger, pages and entity records that changed.
Interruption is tested after every rename and during the bake.

Everything in this section is gated by `sim.active_regions`: with the key off,
clock restoration, the calendar unification, identity-dependent random
streams, the chunk projection, the water host-tick change and every new hash
section are inactive, so the existing determinism fixtures (canonical debug
and release hashes, populated goldens, replay and lockstep gates) stay
byte-identical; a save written with the key on and opened with it off refuses
as incompatible configuration rather than silently degrading. With the key on, world hash composition
keeps its append-only order and folds new state into existing slots as tagged
canonical sections, each present only when its state is non-empty: clock, calendar, scheduler configuration and ledger state, region
random-stream state, persistent-identity allocator, creature and ground-object
records fold into the `ecology` slot; page bytes fold into the `wind`, `weather`
and `aether` slots. The host-owned authoritative chunk domain is the set of chunks with an edited
or simulated record (live, parked or durable) plus the simulation arrays of
regions that are due this tick; it is decided by the host tick, never by
render or storage arrivals, and pristine chunks are hash-neutral; each member contributes exactly one canonical simulation-only
projection (voxel lattice, materials and water millimetre state; never meshes,
storage envelopes or compression) with the precedence live over parked over
durable, and pristine space contributes through the seed and generation
parameters, so the hash is independent of residency and of the camera; frozen
regions contribute the digest stamped at freeze, computed from the same
projection. Identity, ordering and random-stream rules apply to plants,
creatures, avatars and ground objects alike through their persistent
identities. The replay checkpoint record keeps its existing fields; the new
sub-hashes are diagnostics outside the checkpoint. Replay determinism gates in
v0.3 start from fresh worlds; replaying a resumed snapshot needs a replay boot
reference to a snapshot and absolute tick, which is tracked separately. In v0.3
lockstep evidence is produced with identical builds and content; pre-tick
admission by calendar, configuration and content identity belongs to the v0.4
admission work. The existing periodic hash exchange is state-divergence
detection, not admission: qualified sessions must run with checkpoint
exchange enabled, and a mismatch ends the session at the first exchange after
it arises.

## Stable simulation identity

Issue #629 replaces the plant sidecar with an indexed roster in both region modes. Plants use the same simulation IDs as persisted creatures.
The plant format, ordering and hash changes raise `kAuthorityRulesRevision` from 17 to 18.

PLANNED: every authoritative ECS participant has one immutable `SimulationIdentityComponent::id` before participation, shared across all its simulation roles; ground objects retain `GroundObject::id` from the same allocator without an ECS wrapper.
The sole cursor belongs to `ActiveRegionLedger` in both region modes: IDs are in `[1, 2^63)`, next cursor in `[1, 2^63]`, zero is invalid and `2^63` means exhausted; issued IDs are never recycled, including after extinction.
PLANNED: missing or duplicate identities refuse participant admission without runtime-handle fallback; render-only dressing consumes no IDs, births use ascending parent identity then child ordinal, and boot or asynchronous sources publish in deterministic source order at an authoritative tick boundary.
Species IDs, network client IDs, chunk coordinates, rendering handles and replication's `uint32_t` session aliases remain separate identifiers; simulation IDs are never narrowed into replication aliases.

One mandatory `luminumbra.plants.v2` envelope replaces the v1 plant payload, identity sidecar and legacy selection lane entirely, including an empty roster with the consumed shared cursor.
Existing saves with v1, a sidecar, an unknown version or no v2 envelope refuse before publication with an unsupported-format diagnostic; no converter exists, while a genuinely absent world remains a clean bootstrap.
The envelope declares schema/order identifiers, authority revision, next-ID cursor, counts and ascending-ID records with fixed versioned component tags and explicit absence; any saved ledger allocator TLV must equal the envelope cursor.
Admission retains the 256 MiB file, 1 MiB component and 128 MiB aggregate component limits and JSON depth admission, with at most `2^20` plant records and 17 component kinds per record; exact fields, unsigned representations, duplicates, finite/domain values, ownership, stamps and aggregate sizes are checked before proportional allocation or conversion.
In v2, mixed owned/unowned plants are valid, full opening validates detached saved state without comparing runtime handles to unrelated residents, and in-session adoption replaces even an empty roster while preserving unrelated residents, checking collisions and retaining the greater live/saved cursor.
Both region modes publish the index after validating the staged plant, ground, creature and ledger members. A refusal preserves live state, prior committed bytes and dirty acknowledgements.

Creature identity was session-only until issue #137 and regional saves now preserve the IDs of admitted creatures, including carcasses.
Saving preserves the cursor consumed by creatures and other sources even with no surviving plants; wildlife recreated after reopening is a new incarnation with new IDs, without inferred old identities.
The loader restores existing creature IDs before gameplay components and resolves references after record admission; references to plants use the same shared ID with or without a regional owner.

Revision 17 implements [creature continuation](creature-entities.md) for
admitted kinematic creatures in regional worlds. Session-only identity
still applies to runtime spawns outside that roster. The `PopulatedWorldReplay`
gate compares full projections, persistent references and travel and promotion
events across an uninterrupted run and a midpoint reload at 30 Hz for 30 minutes.

### Independent plant field inventory

This table is the independent completeness oracle for the v2 codec and `plant:v2` projection, with a separate mutation regression for every field and component presence. The projection includes ascending IDs and record count, and retains the cursor even after extinction.
Plant participation is implicit in a plant record (`PlantTag`), identity is a record field, and the following 17 component kinds define the admitted plant state; optional absence stays absent, including exact grazing biomass and `uint32_t last_grazed_tick`, with issue #760 offspring defaults preserved.

| Component | Fields required by codec and projection |
|---|---|
| `TransformComponent` | `position.x`, `position.y`, `position.z` |
| `PlantGenomeComponent` | `genes[0..7]` in `PlantGene` order |
| `PlantGrowthComponent` | `species_id`, `stage`, `quality`, `growth_points`, `stress_points`, `tended`, `planted_tick`, `last_tick` |
| `SoilFeederComponent` | `uptake`, `absorbed` |
| `PlantHealthComponent` | `infection`, `resistance`, `state`, `infected_ticks` |
| `PollinationComponent` | `pollinated`, `last_pollen_tick`, `crosses`, `next_genome.genes[0..7]` |
| `CropLifecycleComponent` | `perennial`, `ripe_ticks`, `lifespan_ticks`, `generations`, `species_id` |
| `PlantRegionComponent` | `owner_x`, `owner_z`, `region_stamp`; identity moves to the common record field |
| `PollinationTag` | presence only |
| `CombustibleComponent` | `fuel_milli`, `moisture_milli`, `burn_state`, `burn_ticks_remaining`, `ignition_radius` |
| `MortalComponent` | `age_ticks`, `lifespan_ticks`, `dead` |
| `GrazeableComponent` | `biomass`, `last_grazed_tick` |
| `WaterSourceComponent` | `output` |
| `IgnitionSourceComponent` | `radius`, `intensity` |
| `FlowingWaterSourceComponent` | `flow_rate` |
| `DecayComponent` | `decay_ticks`, `decay_duration`, `nutrient_released_milli`, `fully_decomposed` |
| `FieldEmitterComponent` | `channel`, `rate_raw_per_tick`, `radius_cells` |

### Planned ecology projection inventory

PLANNED `ecology:v3` covers ascending stable IDs, presence/version tags and the complete creature and other non-plant participant state below; this hash inventory does not implement creature persistence.

| State family | Required coverage |
|---|---|
| Creature and genome | position; predator/species, hunger, stamina, energy, move speed, last action, wish velocity, eaten; every genome trait, sensory gene, age, cooldown, generation, sex and courtship counter |
| Mortality, decay and needs | all mortal/decay fields above; each need's name, pressure and growth rate; thirst, wish velocity, drinking and water proximity; nocturnal flag and circadian activity |
| Social and movement state | alarm level/flag; pack coordinates/flag; territory home/radius/established and bias; migration drive/wish; scavenging wish/feeding; locomotion profile, intent, path waypoints and cursor |
| Perception and planning | sensable scent/noise/faction; perception FOV/range/facing, complete hearing profile/faction; awareness and parameters; senses references/distance; ordered actions, targets, duration/flee, current index/time; instinct actor/archetype, replan counters and complete current plan; stimulus subscriptions |
| Sources and participation | opportunities including names, actions, targets, needs, scores, costs and radius; forager cell/home/carry/deliveries and food-source cell/amount; water-hole radius; scent steering parameters; all applicable plant-inventory source/emitter fields; opt-in flags and resolved behavior inputs |
| References and exclusions | valid entity references encode stable target IDs with distinct null/invalid markers; raw handles, struct padding, render data and physics/avatar pool indices are excluded |

PLANNED canonical encodings use explicit widths, little-endian integers, finite binary32 float bits, counted UTF-8 strings and ordered collections, with signed-zero treatment specified consistently with simulation equality; no locale text or `std::hash` enters identity.
Ground-object durable IDs/fields retain their regional projection with cross-kind uniqueness checked on admission; `plant:v2` carries the shared cursor in the existing plants hash slot rather than the earlier allocator-in-ecology plan.
PLANNED: identity lookup and reservation are O(1), ordering uses fixed-pass 64-bit radix work where needed, and checkpoint projections read participants once with reused scratch, without identity repair or chunk/page scans.
Plant activation uses the then-current authority revision plus one (19) for stable seeds, ordering, projection and persistence. Existing Hello/checkpoint/LREC layouts remain unchanged and old configuration identities refuse before advancement across TCP on Windows/POSIX, loopback, Steam, GNS and replay.
Fresh-boot replay uses deterministic spawn requests; replay from a resumed snapshot remains unsupported without a boot contract supplying that snapshot's IDs and cursor.

## Performance measurement contract

Two named profiles are qualified on the primary machine (RTX 5070 Ti) at native
output on both 3840×1600 and 3440×1440. Both profiles must meet the release
floor on every workload; the Performance profile exists to report the 120 fps
target.

| Profile | Render scale | Floor | Reported target |
|---|---|---|---|
| Quality | 1.0 | p99 frame time at most 16.67 ms | p50 against 8.33 ms |
| Performance | 0.67 | p99 frame time at most 16.67 ms | p50 and p99 against 8.33 ms |

Workloads are settled fixed views (400 warm-up, 240 measured frames) and 60 s
scripted traversals (surface flight, cave walk, edited-world tour) with pinned
seeds, preset and content revisions, camera paths and speeds, expected
simulation ticks and cold-cache state. Streaming transients are included; any
excluded window is listed explicitly with a reason. Every frame records wall
time from present to present, CPU submit, present, a whole-frame GPU timestamp
bracket and the per-pass sum (attribution only), each tagged with its
originating frame so late GPU results attach to the right sample and
outstanding queries are drained before the report; unavailable timers are
recorded as unavailable, never as zero. Reports carry p50, p95, p99, maximum and
median absolute deviation using the same percentile definition as
`tools/perf/perf.py`, record the GL vendor and renderer strings, and fail when
the adapter is not the qualified GPU. A capture is invalid, independently of
any threshold, when timer coverage is incomplete, an undeclared calendar or
render debug override is active, the workload manifest does not match, or the
far ladder did not settle within 90 s; invalid captures fail. The far horizon
gate requires complete per-tier coverage against an independently computed
expected wanted set at every qualified station within the settle limit,
below-horizon sky at most 2%, no seam band at any tier radius and no edge at
the outer radius, with fixtures for valid empty tiles and cave openings; a seam
or a missing tile is a failure, not a warning. The activation slice publishes a
requirement-to-evidence matrix naming the executable tests, native commands,
fixtures, thresholds and artifact schemas behind every statement in this
document, and its acceptance includes an executable oracle that a world saved
at tick N, loaded and advanced K ticks equals an uninterrupted N+K run over
every persisted subsystem, the clock, the scheduler and the identity allocator,
with negative controls per subsystem. The traversal workloads include an
identified edit, a successful snapshot commit and the corresponding all-tier
bake inside the measured window, with artifact timestamps proving inclusion,
and a construction above a tile's pristine maximum height is part of the
edited-world tour.

Current behaviour: the benchmark records means only, sums eleven pass timers
instead of bracketing the frame, pins the framebuffer to 3840×1600, and does not
record the renderer string; present-to-present wall timing already exists but
is not retained per frame.

## Station discovery (REQ-E4)

`luminumbra_station_discovery` is a CPU-only tool linked to `luminumbra_common`.
It loads the canonical preset parser with an explicit data root, then constructs
an unstreamed query world with no jobs or water system. Discovery reads terrain;
it does not create a live session, edit terrain, change generation numerics or
produce native qualification evidence.

```text
luminumbra_station_discovery --preset-json PRESET --data-root DATA --seed INTEGER
  --kind mouth|arch|horizon|coverage --origin-mm X Z --radius-m R
  --y-range-m MIN MAX --view-distance-m D --limit N
```

All flags are required exactly once. `DATA` names the data directory, not the
repository root. The seed is 0 through 2147483615, R is 1 through 16384 metres,
D is 0 through 16384 metres and N is 1 through 64. Search radius and horizontal
camera-to-feature distance are independent. Absolute eye positions use metres,
Y-up, and exactly the game's scene-set fields `{x,y,z,yaw,pitch}`. Angles use
degrees: yaw zero faces +X, positive yaw faces +Z, positive pitch points upward.
Feature orientation uses `DeterministicMath`, with yaw in [-180,180) and pitch
clamped to [-89,89].

Success writes one compact, key-sorted UTF-8 JSON document and a final LF to
stdout; diagnostics go to stderr. `luminumbra.station-discovery.v1` includes
`engine_revision`, `inputs_sha256`, `algorithm: "sampled-portals.v1"`,
`numeric_profile: "canonical-worldgen.v1"`, `certified: false`, seed, the echoed
query and candidates. Candidates contain only an ID, an integer-millimetre
`anchor_mm: [x,y,z]` and the five-field pose. The closed JSON Schema 2020-12 is
exported by `python3 -I -B tools/gates/station_discovery_contract.py --schema`;
the same stdlib module validates types, bounds, IDs and ordering. Its `--input`
mode accepts independent `--expected-engine-revision` and
`--expected-inputs-sha256` pins; `--require-certified` currently refuses every
result. Neither schema validation nor a discovery pose certifies native terrain
visibility or continuous cave topology.

The build revision is pinned by `LUMINUMBRA_STATION_ENGINE_REVISION` at configure
time, defaulting to the checkout revision when Git is available. Input identity
is SHA-256 of a compact key-sorted UTF-8 JSON manifest (non-ASCII names remain
unescaped, no final LF), mapping logical relative names to exact-byte SHA-256
digests. The preset is `preset.json`;
consumed biome, structure and species inputs use `data/<relative-name>`. Structure inputs
include optional placement files and every consumed piece in each type directory.
Species files are captured even when biome and structure generation are disabled.
Absolute paths, timestamps, timings and session content identities are excluded.
Each input file is limited to 1048576 bytes and each snapshot (preset plus
dependencies) to 8388608 bytes, checked before allocating file contents.
Captured files and structure type directories share limits of 4096 entries and
1048576 bytes of logical UTF-8 pathname storage, including the preset key and
`data/` prefixes.
Exceeding any byte, entry or pathname limit exits 1 with an `input-limit` refusal and empty stdout.
Each file is parsed and validated as it is captured, before its bytes enter the snapshot.
Dependency bytes and structure integer domains are validated before the preset
loader can consume them. The loader reads only the validated captured bytes.
Logical dependency names must be relative portable UTF-8 paths without root names,
root directories, traversal components, backslashes, colons or NULs.
Their names/bytes are checked again after discovery;
observable changes refuse the whole result.
Run against immutable pinned inputs; these checks do not promise exclusion of
every concurrent filesystem race.

`sampled-portals.v1` freezes the following sampled predicate. Enumerate all
seeded surface-break cells whose footprints can intersect the search disk,
using the same placement decoder as `FindLargestSurfaceBreak`. Scan global 4 m
lattice anchors inside each accepted footprint and the query disk. Loop ranges
are clipped to the disk row by row and to Y values that fit the 12 m stencil;
a span with no such lattice Y returns an empty feature catalogue without visits.
Local index still refers to the full feature bounding box over Z, X, then Y,
including skipped lattice points. At an anchor,
air requires density >= 0.25 and solid requires density <= -0.25. A mouth has
an air anchor, a solid roof at Y+4, and a straight face-connected path through
air at 4 and 8 metres along an ordered cardinal direction. The 8 m endpoint is
exterior only when it and its Y+4/+8/+12 samples are air. An arch additionally
requires that access on the opposite side, solid transverse supports at +/-4 m
at anchor Y, and solid roof samples above both supports at Y+4. All stencil Y
samples must fit within the requested span. These are sampled mouth/arch
candidates; an accepted doline alone is insufficient to classify either.

For each feature, try viewing directions +X, +Z, -X, -Z in that order, placing
the eye D metres behind the anchor. Eye Y is the larger of anchor Y+1.8 and
terrain height at the eye XZ+1.8. Require air at the eye and its six axis offsets
of 0.5 m, then along the eye-to-anchor sightline at equally spaced intervals
of at most 4 m, including the anchor. The interval count is
`max(1, ceil((D + abs(anchor_Y - eye_Y)) / 4))`, using the cardinal path's
length bound. Candidates without a clear sampled pose are omitted. The completed catalogue is ranked by squared integer-millimetre
XZ anchor distance, then signed cell Z, signed cell X and local index; apply N
after ranking. IDs encode kind and signed cells (`n` negative, `p` nonnegative)
plus local index, so ties and negative coordinates have a stable identity.
Mouth ranking does not select the largest opening.

Sampled terrain heights used for poses and control anchors are rounded upward
to millimetres to preserve the minimum terrain clearance.

`horizon` returns up to four control views at the query origin, 1.8 m above
terrain, with yaw 0/90/-180/-90 and pitch zero. `coverage` adds the 80 m elevated
view, yaw 45 and pitch -20. All controls share the terrain anchor Y sampled once
at that origin. Control IDs explicitly contain `-control-`; they do
not discover features, and D is echoed but does not reposition them. They also
require sampled eye clearance and the requested Y span. Neither kind claims
that any tier is covered or settled.

Refuse inverted vertical spans, spans over 512 m, horizontal coordinates or
search/pose/stencil footprints beyond +/-2^23 metres, more than 262144 enumerated
cells, more than 16777216 lattice visits, or more than 16777216 density samples.
Every visited Z/X/Y anchor counts, including those rejected before sampling;
the read-only `StationDiscoveryResult::lattice_visits` diagnostic remains available
on refusal.
Exceeding any budget discards all candidates. Work limits count operations, never
elapsed time. Unsupported/nonfinite sampling also refuses. CLI usage errors
(missing, repeated or unknown flags, invalid integer syntax, or an unknown kind)
exit 2; integer overflow, out-of-range query values, missing/invalid input files,
parser warnings or clamping, unsupported numerics, and budget exhaustion exit 1
with no partial success on stdout.
Completed empty/disabled catalogues exit 0 with `candidates: []`. Output writes
are checked through completion; a write or flush failure exits 1.

The tool currently permits exploratory results only on the existing x86-64
AVX2 query path with IEEE binary32 and round-to-nearest; unsupported ISA or FP
paths refuse before constructing the world. Defensive preset refusals include
JSON nesting above 128, noninteger/out-of-range integer fields, octaves outside
1..32, hydro iterations outside 0..512, malformed optional blocks/spline pairs,
and enabled feature radii below the decoder's 3 m minimum. These checks apply to
discovery only; they do not change the preset loader or terrain generation.
Enabled hydro also requires finite nonnegative parameters, thermal/deposition/
evaporation fractions in 0..1, and
cell sizes at least 2^-39 m (keeping the horizontal domain within +/-2^62 erosion
cells). Discovery checks the complete query footprint and the 64-cell region's
iterations+8 halo before constructing the world. Structure placement integers,
box minima/extents and resulting maxima, socket positions and byte material IDs
are checked before the pool loader converts them. World-backed discovery holds
one shared worldgen epoch across the catalogue snapshot and every sample;
callers must not already hold the world's non-recursive sample scope.
The numeric-profile name reserves
the intended contract, while `certified: false` explicitly records that shared
canonical worldgen numerics and identical GCC/MSVC/UCRT real-seed goldens remain
prerequisites for certification. Existing terrain libm/noise usage is unchanged.
Synthetic topology fixtures establish mouth/arch predicates, signed ranking,
pose clearance/directions, budgets, controls and shared-placement parity;
real-seed cross-platform goldens are a follow-up, not invented expectations.
The stdlib contract tests and CPU CLI repeat/refusal smoke are ordinary CTest
entries without manual or GPU guards.

Discovery emits no `settled` or qualification claims. Native pose/name manifest
capture integration remains required before these arbitrary poses can qualify
through the horizon harness. Each station's clock must begin when its exact
pose and world/render binding are applied, with readiness inclusive at 90 s.
Recompute expected per-tier coverage independently from that camera: current
`Uploaded` and valid `Empty` tiles cover; merely `Ready`, stale generation/binding
or insufficient-span tiles do not. Complete coverage, sky <=2%, zero seam bands
and zero outer edge remain separate native qualification gates, with receipts
for every row/profile/display. Existing deadline, empty-tile, stale-generation,
span and water refusal tests remain in force. Custom-station manifest mismatch
controls belong to that capture integration. Deep-interior discovery is a
separate follow-up; this tool does not complete the game's entire scene set.

## Evidence map

| Contract area | Executable evidence |
|---|---|
| Far ladder, caves, seams | `far_volume_horizon_smoke` scenario (v2 artifact) through `validate-engine-frontier.ps1 -Mode FarLodHorizon` on default, mountains, archipelago and the cave-dense fixture; `FarVolumeTile`, mesher and store gtests in the default ctest lane |
| Edits and far authority | `edit_bake_all_tiers_test`, `far_volume_store_test`, `world_open_refusal_test` cases, the `PersistenceRoundtrip` gate with the edited-world tour save |
| Snapshot commit and recovery | `snapshot_commit_test` (interruption after every rename and during the bake), catalog read-only inspection test, refusal matrix in `world_open_refusal_test` |
| Clock, ledger, pages, creatures, water | Unit gtests per record, `HeadlessServerTickHeavy` oracle extended to N-save-load-K versus N+K over every persisted subsystem with negative controls, `MovingResidency` 20 km drift, `PopulatedWorldReplay` |
| Hash and determinism | `validate-determinism-matrix.ps1` pins, `ecology_hash_test` additivity guards, `ReplayRoundtrip`, `LockstepLoopback` with checkpoint exchange enabled |
| Performance | Benchmark schema v3 artifacts for six fixed views and three traversals per profile per display from the native command set, checked by `tools/perf/render_contract.py` and `validate_render_capture.py` |
| Client hang | `hang_watchdog_test`, the reproduction matrix records and hang reports archived with the campaign evidence |

Names of new tests are binding once their slices land; the activation slice
fills in fixture identifiers, thresholds and artifact schemas per row.

## Acceptance requirement IDs

This is the authoritative list of required mappings for the performance contract,
evidence map, simulation budgets and associated acceptance issues. Each ID must
have one evidence row in `tools/ci/acceptance/rows/`, even when its evidence
is partial, planned or awaiting native qualification. Add requirements here before
mapping their evidence; the checker reads this list independently of the matrix.
The descriptions identify requirements, not their current coverage status.

- `perf.floor-p99`: Both profiles meet the 16.67 ms p99 floor on every workload.
- `perf.target-report-only`: Report the 8.33 ms target without failing captures.
- `perf.adapter-identity`: Record GL identity and refuse an unqualified adapter.
- `perf.timer-coverage`: Record frame wall, CPU submit, present and GPU timings with frame attribution and explicit unavailability.
- `perf.percentile-definition`: Report p50, p95, p99, maximum and median absolute deviation using the shared definition.
- `perf.fixed-view-workload`: Pin fixed-view inputs and use 400 warm-up and 240 measured frames.
- `perf.traversal-60s`: Pin 60-second traversal inputs and include streaming transients.
- `perf.cave-walk-and-edited-tour`: Qualify cave and edited-world traversals with snapshot commit and all-tier bake inside the measured window.
- `perf.invalid-capture`: Refuse incomplete timers, undeclared overrides, workload mismatches and unsettled far ladders.
- `perf.far-horizon-gate`: Require complete wanted-set coverage, bounded below-horizon sky and no seams or outer-radius edge.
- `perf.requirement-matrix`: Map every contract requirement to named evidence, fixtures, thresholds and artifact schemas.
- `perf.save-load-oracle`: Compare N-save-load-K with uninterrupted N+K for every persisted subsystem, with negative controls.
- `em.far-ladder`: Qualify far ladder, caves and seams on default, mountains, archipelago and cave-dense fixtures.
- `em.edits-far-authority`: Preserve all-tier edit authority across save and load.
- `em.snapshot-commit`: Recover interrupted snapshot commits and inspect the catalog read-only.
- `em.clock-ledger-pages`: Persist and round-trip clock, ledger, pages, creatures and water with negative controls.
- `em.hash-determinism`: Verify hash pins, additivity, replay and lockstep checkpoints.
- `em.performance`: Qualify six fixed views and three traversals for every profile and display with schema v3 artifacts.
- `em.client-hang`: Detect client stalls and re-arm the watchdog after heartbeat recovery.
- `sim.budget-capture`: Capture deterministic per-system work on representative worlds.
- `sim.budget-enforcement`: Enforce measured per-system and residency limits and reject incomplete qualification.
- `iss.60`: Bound saved-world catalog validation without blocking the UI thread.
- `iss.61`: Qualify packaged create, edit, save, restart, select, load and world switching.
- `iss.62`: Preserve saved-edit rendering across culling boundaries and world switches.
- `iss.63`: Qualify clean no-UI saved-world loading with a nonblack, context-matched capture.
- `iss.68`: Qualify serial loading, networking soak and performance together in a v0.3 receipt.
- `iss.126`: Give every reviewed contract requirement named evidence.
- `iss.128`: Emit client GL identity and per-frame render distributions for the qualification workloads.
- `iss.129`: Measure representative-world simulation work and propose per-system tick budgets.
- `iss.130`: Adopt reversed-Z float depth without GL error-severity output.
- `iss.134`: Persist the simulation clock and unify the calendar across save and load.
- `iss.141`: Qualify the expanded contract with production simulation and residency budget enforcement.
- `iss.163`: Compare ambient field hashes across different hosts and active ISA dispatch levels.
- `iss.173`: Prove production wind call sites supply padded position arrays for SIMD tail loads.

## Deferred

Traversal beyond 32 km from the origin (origin rebasing), views beyond 16 km,
far shadows and terrain occlusion beyond the cascade range, depth handling on
other rendering backends, hardware tiers beyond the primary machine, delivery
of coarse state and the far authority overlay to remote clients, scent and
foraging at distance, a simulation-only residency class, scheduled game events
and Workshop content distribution are tracked separately and are not part of
this contract.

FW renderer diagnostics and the current horizon artifact/gate contract are described in
[Far world horizon v2](far-world-horizon-v2.md). Ladder is the default requested mode;
`render.far_world_ladder.enabled:false` explicitly opts out to Legacy. Effective
Legacy fallback and refusal diagnostics remain when Ladder cannot bind. Native
ladder qualification remains outstanding.
