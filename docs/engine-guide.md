# Engine/framework guide

This guide describes how Luminumbra fits together at runtime and where an
engine change belongs. It complements the generated C++ reference, which is
best used after choosing the relevant layer here.

## World format compatibility

> This world predates the v0.3.0 format and cannot be opened. Create a new world; migration is not supported.

This is the actionable refusal for recognized obsolete saved-world formats.
Create a new world with a current preset. There is no migration or legacy load
fallback, including when obsolete artifacts coexist with current region files.

| Layer | Current identity |
|---|---|
| World metadata | `world_info.json` declares `container_version: 2` for ordinary unindexed saves, or `container_version: 3` with `snapshotFormat: 1` for indexed saves; missing versions are obsolete |
| Seed conversion | New worlds store `seedConversionVersion: 1` and uint32 `resolvedSeed`; both absent retains legacy conversion |
| Terrain generation | `terrainGenerationRevision` must be the integer `1` in each world metadata file and region manifest |
| Simulation authority | `authorityRulesRevision` must be the integer `25` in each world metadata file and region manifest |
| Terrain mesher revision | New worlds store uint32 `terrainMesherRevision` (current: `kTerrainMesherRevision` in `MarchingCubes.h`); absent reads as 0 and means saved terrain meshes may predate the current mesher |
| Region container | `chunks/region/r.<rx>.<rz>.lmr`: `LMR1` magic, little-endian `u16` container version `2`, `u16` record count, record headers and LZ4 payloads |
| World manifest | `chunks/region/world-manifest.json`: unindexed schema `luminumbra.persistence.world_manifest.v1`, indexed schema `luminumbra.persistence.world_manifest.v2`; both use `container: "LMR1"`, `container_version: 2` |
| Far-LOD record payload | `FSD2` magic, payload version `3` inside the LMR1 container |
| Terrain preset | New presets use integer `schema_rev: 9` with sampling revision `3` or `4`. Revision `6` and omitted revisions retain historical missing-field semantics |

Manifest schemas v1 and v2 are distinct from LMR1 container v2, FSD2 payload
v3, and project version 0.3.0. Lod-0 records retain the canonical
`world_state_snapshot.v1` in-memory serialization. This does not restore support
for obsolete on-disk snapshots, their backups, LMR1 v1, or older far-LOD payloads.

### Terrain generation compatibility {#terrain-generation-compatibility}

Revision 1 records the corrected simplex noise arithmetic. Mixing previously
generated chunks with new ones could create seams. Every platform, including
GCC and Clang builds, refuses revision 0 and saves that omit the marker before
reading any chunk. There is no migration. The diagnostic reads

> This world predates the current terrain generation and cannot be opened. Create a new world; migration is not supported.

`WorldSaveService::kTerrainGenerationRevision` applies to both indexed and
unindexed saves. A new world can have only `world_info.json`. Standalone
snapshots can begin with chunks, a plant roster or a region ledger and use
`chunks/region/world-manifest.json` without world metadata. Each control
file that exists must carry the current revision. Removing both controls
from a populated snapshot also causes refusal. An unsupported higher integer
signals a future format. A negative or non-integer value is corrupt.
The LMR1 payload, simulation authority rules and world hash encoding are
unchanged. Revision 1 also excludes worlds saved before the chunk-boundary
meshing fix. Within admitted worlds, `terrainMesherRevision` independently
controls whether saved meshes can be reused.

### Simulation authority compatibility {#simulation-authority-compatibility}

In v0.3.3, idle scheduling history depends on simulation ownership independently
of which chunks the renderer has streamed. Fixed-tick regional water and this
eviction policy follow `sim.active_regions` in production. Saves in both region modes use
`SimulationIdentityValues::kAuthorityRulesRevision`. Peers and replays use revision 27 with
active regions and `kNonRegionalAuthorityRulesRevision` 22 otherwise.

Every present metadata file and region manifest must carry
`authorityRulesRevision` 27. Missing and older markers require a new world.
Malformed and future values also fail admission before chunk decoding or
replacement. No migration is available. The snapshot index, LMR1 payloads,
water debt and scheduler cursor encodings stay unchanged.

The `luminumbra.plants.v2` member in `chunks/region/plant-entities.json` has its
own revision. Its `authority_revision` field must equal `kPlantEnvelopeRevision`
(24) in both region modes. This revision changes only when the plant snapshot
layout or semantics change. The loader still checks world metadata and the
manifest before loading plants.

### Terrain presets and metadata

`generation_params.terrain.shaping.enabled` and
`generation_params.features.cave_style` are retired selectors. Their **presence
is an error regardless of value**, including `false` or `null`; they are not
unknown-key warnings. Terrain shaping always runs, with default shaping parameters
when its optional tuning block is absent. When `features.caves_enabled` is true,
caves always use the noise router combining cheese, spaghetti, and Worley fields.
There is no selectable legacy cave algorithm. `caves_enabled` still controls
whether caves are generated.

Content tuning remains: base noise and shaping splines/warp, cave frequency and
carve settings, island masks, surface breaks, cliffs, rivers, lakes and structures.
Hydraulic/thermal relief defaults on in revision 7; explicit
`terrain.hydro.enabled: false` disables it. Revision 6 retains historical defaults.
Biome tables, climate frequencies and biome relief retain their controls. The
[SDF contract](shield/sdf-contract.md) describes their sampling semantics.

New saves embed resolved choices in `preset.json` and write `presetFormat: 1`
and `presetIdentity` in `world_info.json`. The identity is `StableChecksum` (FNV-1a)
of the canonical preset JSON (`nlohmann::json::parse(...).dump()`), independent of
whitespace and distinct from the runtime identity that includes dependencies.
A marked save refuses a missing embedded preset, a missing or mismatched identity,
or an unsupported preset format; it never substitutes packaged content. Refusal
does not modify files. A save with the current terrain generation revision may
still lack both `presetFormat` and the embedded preset. In that case the eight
packaged names resolve to frozen revision-6 copies in
`worlds/atlas/presets-rev6/`, and other names retain their original atlas path.
Any recorded legacy identity is still verified. Resaving an opened legacy world
embeds its exact preset and records the marker and identity. This is preset
fallback within the current container format, not obsolete-world migration.

Failures are deliberately distinct. Recognized older versions receive the refusal
above. Higher versions report `unsupported future LMR1 container version`,
`unsupported future world manifest schema`,
`unsupported future world manifest container version`, or
`unsupported future far-LOD payload version`, with the offending value. Malformed
magic, manifest identity, headers, compressed data and truncated payload streams
produce corruption/validation diagnostics, not obsolete-world advice. Loading
refuses invalid durable data rather than regenerating over it. The persistence,
far-LOD and terrain-preset tests cover these boundaries.

New worlds record integer `seedConversionVersion: 1` and `resolvedSeed` (uint32)
in `world_info.json`. Numeric seed text retains `std::stoull` parsing, including
numeric prefixes and truncation to uint32. For nonnumeric text, version 1 hashes
the UTF-8 bytes with FNV-1a 64 (offset 14695981039346656037, prime 1099511628211,
arithmetic modulo 2^64), then XORs the upper and lower 32-bit halves. Empty new
seed input still draws from `std::random_device` and stores its decimal text.
Readers and writers refuse an incomplete pair, invalid integer types or ranges,
unknown conversion versions, empty versioned seed text, and resolved values that
disagree with recomputation. Both fields absent means legacy `std::hash`
conversion for nonnumeric text on the toolchain that created the world; reopening
and resaving retain that absence. This additive conversion version is independent
of the metadata envelope and leaves world-hash encoding unchanged.

New worlds also record uint32 `terrainMesherRevision` in `world_info.json`: the
revision of the terrain mesher whose output the world's chunk records may hold
(`kTerrainMesherRevision` in `MarchingCubes.h`; bump it whenever mesher output
changes for the same input). Saved terrain meshes are reused on load only when the
stored value equals the current constant. An absent, older or newer value drops the
persisted terrain mesh of every adopted chunk that has terrain authority and queues
it for the normal remesh; water meshes come from a separate generator and are kept.
A save made by this build stamps the lower of the revision the world was opened with
and the current constant, because partial saves leave older chunk records in place:
an upgraded old world keeps its stale (absent) stamp rather than vouching for records
it did not rewrite. Readers and writers refuse a value that is not an integer in
the uint32 range. The field is additive and does not change `kAuthorityRulesRevision`.

LREC1 server recordings store `(uint64(1) << 32) | resolvedSeed` in the existing
`seed` slot and retain the original `seed_string`, including empty input. Playback
uses the low uint32 word when the upper word is 1; otherwise it resolves the
original text with legacy conversion before creating the world. Legacy text that
`std::stoull` cannot parse recorded `std::strtoull` as 0 or UINT64_MAX, so it cannot
match this tag. Legacy numeric seeds whose upper word is 1 already resolve to the
same low uint32 word. Numeric parsing, lockstep numeric headers, LREC1 versions
3/4, header layout, and world-hash encoding remain unchanged. Untagged text replays
retain their original toolchain dependency; new recordings carry the resolved
seed and are portable.

Metadata is checked before a missing chunk directory can count as a fresh save.
Unversioned metadata is refused even alongside current containers. A higher
metadata version reports `unsupported future world metadata container version`;
invalid JSON or invalid version types are corruption failures.

### Active-region ledger

The enabled host persists `chunks/region/active-regions.arl` through the same
atomic replacement primitive as region containers. Its ARL1
byte layout, allocation limits, checksum, absent/corrupt/future refusal rules,
activation inputs, scheduler ordering, ecology projection and replay companion
are specified in [Active-region ledger and scheduler](active-regions.md).
Under [authority rules revision 27](@ref simulation-authority-compatibility),
the default scheduler retains edited regions through streaming eviction and
runs regional water once per simulation tick. Profiling is deferred to
v0.8.0 (issue #610).

### Simulation clock metadata {#simulation-clock-metadata}

The hashed `sim.active_regions` key is enabled by default for v0.3.0. When
enabled, each successful persistent `GameSession` save writes the resolved clock
in `world_info.json` beside `waterSimCursor`, through `WorldSaveService`'s existing
temporary-file and atomic replacement path. Region containers remain version 2;
indexed metadata uses envelope version 3 as described above:

```json
"simulationTick": 317,
"calendar": {
  "version": 2,
  "dayLengthTicks": 162000,
  "daysPerYear": 8,
  "daylightNumerator": 2,
  "daylightDenominator": 3,
  "lunarCycleDays": 8
},
"ambientFieldAnchor": { "x": 8.0, "y": 100.0, "z": 8.0 }
```

`simulationTick` is the absolute completed host tick, with no progression while
closed. Tick zero is midnight on day zero in midwinter. New worlds have a
162,000-tick day: 90 minutes at 30 Hz, with 108,000 ticks (60 minutes) of
geometric daylight and 54,000 ticks (30 minutes) of night. Sunrise is tick
27,000 (15 minutes), noon 81,000 (45 minutes), sunset 135,000 (75 minutes).
Existing twilight blends extend beyond the geometric daylight interval. The
eight-day year and independent eight-day lunar month each last 1,296,000 ticks
(12 hours). Seasons change peak solar elevation, without moving the horizon
crossings or varying daylight duration.

| Saved calendar form | Resolved calendar |
|---|---|
| Absent in an existing save or explicit snapshot | Pinned 216,000 ticks/day, 8 days/year, daylight 1/2, lunar month 8 days |
| Unversioned object with exactly `dayLengthTicks`, `daysPerYear` | Recorded day/year; daylight 1/2; lunar month 8 days |
| Complete version 2 object | All five recorded values |
| Newly created world | 162,000 / 8 / 2 / 3 / 8 |

Loading and catalog inspection never rewrite metadata. A successful explicit
save writes the original two-field calendar for daylight 1/2 with an eight-day
lunar cycle; other calendars use version 2. Imported 36,000- and 216,000-tick
calendars remain authoritative. There is no rescaling of ticks,
indices, entities, ledger timestamps or weather history.

| Field / condition | Validation |
|---|---|
| `simulationTick` | JSON unsigned integer in `[0, 2^62)`; absent means zero |
| `legacyAmbientTick` | Regions-off worlds only: JSON unsigned integer, written once the world has ticked; absent means tick zero, and any other JSON type or a negative value refuses the open |
| Version 2 calendar | Exactly `version`, `dayLengthTicks`, `daysPerYear`, `daylightNumerator`, `daylightDenominator`, `lunarCycleDays`; version is integer 2 |
| `dayLengthTicks` | JSON integer in `[1, 2^31)` |
| `daysPerYear` | JSON integer in `[1, 366]` |
| Daylight fraction | Integer `0 < numerator < denominator <= 65535`, reduced by greatest common divisor |
| `lunarCycleDays` | JSON integer in `[1, 366]`, independent of `daysPerYear` |
| `ambientFieldAnchor` in a clock save | Exactly finite numeric `x`, `y`, `z`; absent uses saved or initialized spawn |
| Missing/extra members, unknown versions, invalid bounds, redundant fractions, floats/exponents, bools, nulls, strings, huge integers | Corrupt metadata; refuse before generation or writing |
| Clock metadata with `sim.active_regions` disabled | Incompatible configuration; refuse without changing disk bytes |
| `renderCalendar` together with `calendar`, `simulationTick` or an active-region ledger | Competing authorities; refuse |

These checks apply to metadata-only initialized worlds, catalogs, normal and
explicit snapshot loads, and every save writer. Products promote operands to
`uint64_t` before multiplication. Solar branch comparisons and local offsets use
integer `2 * denominator * remainder` against `day * (denominator ± numerator)`
and `day * denominator`. These products are below 2^49 and convert exactly to
double; only the local ratios and cubic evaluation use floating point, under the
engine's pinned floating-point contract. The symmetric 1/2 path returns the
original `day_phase()` calculation, preserving its arithmetic. No simulation
timing uses a floating accumulator or library transcendental.

`day_phase()`, day/year indices, annual temperature and season phases stay
linear. `solar_phase()` is a midnight-origin, monotonic cubic Hermite mapping:
midnight 0, sunrise 1/4, noon 1/2, sunset 3/4. For daylight fraction `f = n/d`,
the elapsed-day knots are `0, (1-f)/2, 1/2, (1+f)/2, 1`. Each interval has solar
span 1/4 and elapsed span `L` (either `(1-f)/2` or `f/2`). With local coordinate
`t` in `[0,1]` and `a = 4L`, its solar offset is
`[t + (a-1)t(1-t)(1-2t)]/4`. Afternoon quarters reflect the morning quarters.
Its normalized derivative is `a + 6(1-a)t(1-t)`: for every valid fraction,
`0 < a < 2`, so this derivative is positive (at least `a` for `a <= 1`, and
`(3-a)/2` otherwise). The rate with respect to elapsed-day phase is exactly 1
at both ends of every quarter. Thus angle and rate join continuously at dawn,
noon, dusk and the midnight wrap, with no additional fraction bounds. Integer
horizon ticks return exactly 1/4 and 3/4; nonintegral horizons lie between ticks.

Plant daily light, circadian activity, and stimulus time-of-day, daily temperature
and fallback light consume this solar phase at enabled calendar call sites.
Ambient-light and precipitation overrides keep precedence. Migration and
stimulus/sky seasons retain the spring-equinoctial offset of 3/4 year. Weather,
storms, wind and aether retain absolute tick periods.

Clock-disabled **new** worlds instead write `renderCalendar`, containing the same
complete version 2 calendar object, with no persisted tick and no enabled-clock
hash contribution. It is presentation persistence bookkeeping. Unmarked existing
disabled worlds keep the pinned 216,000-tick symmetric rendering calendar and
continue omitting the marker on save. Markers survive normal saves and explicit
snapshots, including metadata-only snapshots. Loading an explicit snapshot
replaces the resolved rendering calendar even when it has no metadata. A
transient disabled preview can export a marked explicit snapshot. Enabled
transient sessions can read snapshots but cannot save them.

The renderer keeps unwarped elapsed phase separate from solar angle. Wall-clock
pacing derives from the selected calendar and canonical tick rate (5,400 seconds
for new worlds). World-clock inputs have a midnight origin; the legacy tick API
and clock-disabled rendering retain their noon-at-zero origin. Sky geometry
receives `wrap(solar_phase + 0.5)`. Direct `set_time_of_day()` values remain solar
pins; a fixed 56-step bisection of the same smooth curve initializes fallback
elapsed time for a continuous resume. Later scenario pins keep frame-order precedence. Both legacy clock setters clear world-clock authority.
A day-length debug override changes only solar pacing: saved season and lunar
periods retain their selected calendar. `[`, `]`, and `\` still adjust simulation
speed, from pause through 16×, with the existing catch-up batching. At ideal 16×,
a new day lasts 337.5 real seconds (225 daylight, 112.5 night).

Lunar phase uses `tick % (uint64(dayLengthTicks) * lunarCycleDays)` divided by
that independent month, without solar warping or resetting at year boundaries.
Tick zero is full moon, default day four reaches the 0.08 new-moon floor, and
day eight is full again. Imported 36,000- and 216,000-tick days yield months of
288,000 and 1,728,000 ticks; imported moon brightness can therefore change.
`LUMIN_MOON` precedes the explicit override, which precedes automatic phase,
with clamping preserved. A wall-only preview can keep its static celestial tick.
The moon remains opposite the sun; the visible disc does not depict phase.

With the feature disabled, simulation daily/annual periods and hash bytes stay
legacy, independently of the presentation marker. With it enabled, clock bytes
fold into the ecology slot without changing top-level hash ordering. Canonical
bytes preserve ASCII `world_clock:v1:` followed by LE `u64 simulationTick`,
LE `u32 dayLengthTicks` and LE `u32 daysPerYear` (16 payload bytes) for daylight
1/2 with an eight-day lunar cycle. Other calendars use `world_clock:v2:` and
append three LE `u32` fields: `daylightNumerator`, `daylightDenominator`,
`lunarCycleDays` (28 payload bytes). They encode resolved values independently
of source JSON. Representable legacy calendars preserve their enabled-clock
hash bytes. The calendar change leaves container v2, LMR1, ARL1 and entity/chunk
formats unchanged. Lockstep Hello v5 and all supported LREC1 versions bind
configuration and preset identity. See the [identity contract](development/system-config-identity.md).
Save calls inside a simulation catch-up batch remain refused; successful
snapshots observe completed tick boundaries.

C1 persists the ambient grid's anchor separately from the player respawn
`spawnPoint`. It is initialized from the spawn when creating or importing a
world and stays fixed for live wind, weather and aether updates. Client quit
and shutdown saves can therefore change `spawnPoint` without moving these
fields or their surviving storms. Loads reconstruct wind and aether ambience
at the restored tick and weather over at most its 240-tick storm lifetime,
using the persisted `ambientFieldAnchor`. In the key-on path, storms move using
base wind; their current gusts then perturb the
authoritative wind consumed by aether, plants and other systems. This removes
storm-to-wind-to-storm motion feedback from that path, so expired storms cannot
carry unbounded history into later storms. The key-off update order and feedback
are unchanged. This is a bounded C1 bridge: it does not provide ambient coverage
following the player at distance. C4 replaces the fixed grids with world-anchored
pages, regional storm records and activation history. Older clock snapshots
without an anchor use their saved spawn; a historical anchor already lost by
such a snapshot cannot be recovered. Indexed saves now stage undo and publication
ownership in a versioned journal and publish the snapshot index last, atomically
committing chunks, plants, energy, ledger and metadata. Failed precommit saves
restore the previous committed tree without acknowledging dirty work. Failed
rollback retains the journal and refuses admission; creation alone may retire the
journal first because its created-artifacts registry retains failed-rollback
evidence and identities until cleanup succeeds. Cleanup failure after the index
commit leaves the new save committed. See the "File and compatibility" section of [save compatibility](active-regions.md).
The shipping clock/ledger foundation is enabled by default. Indexed authority
durability/rehydration is in preparation with native qualification pending. Durable completed work and ground-object continuation,
durable regional fields/weather/scent/energy, and regional foliage/water
continuation are planned for v0.3.1. Five-minute dedicated-server autosave does
not implement those persistence slices. LMR1 v2,
FSD2 v3, and existing canonical chunk and entity serialization
are unchanged; preset revision 7 retains revision 6 omission compatibility.
Ordinary unindexed flag-off saves retain metadata v2 and manifest v1 bytes.
Indexed saves use metadata v3 and manifest v2 as independent required-index
witnesses, including empty saves and flag-off writes to indexed destinations.
Valid legacy clock/ledger saves remain readable without an index; the first
indexed save upgrades atomically. Old readers refuse the new envelope, and
already stripped draft saves remain historically ambiguous.
The additive metadata contract `presetFormat: 1` requires an embedded preset
and its canonical-JSON checksum. It changes neither the container version nor
the existing `StableChecksum` algorithm or runtime dependency-content hash.

An absent energy record restores an empty layer with its next firing on the
next absolute eight-tick boundary. A legacy import may carry a different
cadence phase even after all its energy decays: enabled saves preserve that
phase in a header-only `EFS1` record. Empty layers with the aligned phase omit
the record and remove any stale prior record. This keeps the existing EFS1
format and empty-neutral hash bytes; C4 moves cadence ownership into the ledger
and restores the contract's all-zero record omission there.

## Runtime lifecycle

A normal process follows this sequence:

1. Resolve the runtime root and load generated/configured engine settings.
2. Start `Luminumbra::JobSystem`.
3. Construct `Luminumbra::world::GameSession`, attach the job system, and set
   the runtime root.
4. Create a world from a preset or load an existing world and its authoritative
   state.
5. Advance the session through
   `Luminumbra::world::GameSession::TickSimulation`. The client feeds frame time
   into the fixed-step clock; the server requests exact fixed ticks.
6. Let the client consume simulation state for presentation, or let the server
   compute hashes/checkpoints for replication and replay.
7. Quiesce streaming work, persist authoritative state, destroy the session,
   and shut down the job system.

The graphical and headless programs use the same `GameSession`. They differ in
hosting and presentation, not in the definition of authoritative world state.

## Common engine

The common engine lives in `src/luminumbra_common/` and is deliberately usable
without a window, graphics context, UI toolkit, or audio device.

### Session and fixed-tick simulation

`Luminumbra::world::GameSession` is the composition root for one world. It owns the EnTT registry,
world/physics/water systems, deterministic environmental fields, Lua state,
persistence hooks, `luminumbra::core::SimulationClock`, and
`luminumbra::simulation::OrderedEventBus`.

`Luminumbra::world::GameSession::TickSimulation(frame_dt)` converts elapsed time
into canonical 30 Hz ticks with a bounded catch-up policy. The session compiles
its `PhaseScheduler` once and registers the same task dependencies with
`ModuleRegistry`. The session owns each system. Visitors borrow tick data only
for the duration of dispatch.

Collision preparation must succeed before the session spends a tick. The outer
host retains rigid physics unless session host integration is enabled. Exactly
one owner steps the solver before regional activation.

| Stage | Work |
|---|---|
| Activation and admission | Schedule regions, advance ground objects, capture creature windows and stage field pages |
| Pose | Animation sampling |
| Creature simulation | Plan using prior weather and energy, update perception and scent, blend movement, step bodies and resolve mating |
| Environment | Wind, weather, re-derivable aether, and optional stateful energy |
| Ecology fields | Prepare foliage, irrigation and soil nutrients before sampling growth conditions |
| Plants and living world | Growth, pollination, disease, crop lifecycle, fire, grazing, lifespan, alarm and decay |
| Behaviour | Circadian activity, territory, pack coordination and migration for the next tick |
| Publication | Drain events against the live registry, after committing staged foliage when present |
| Completion | Regional water, carcass cleanup, completed work, field publication, creature synchronization, traces and terrain destruction |

#### Module tasks

A game module adds tasks to the same schedule with
`GameSession::RegisterModule(owner, SessionModule)`. Call it on the host thread
between ticks. Tasks and commands register together, and any refusal leaves the
session unchanged. `SessionModuleResult` names the reason.

Each task has a unique id, a phase and optional `after` and `before` task ids. The
ids can name core tasks or tasks of other modules. A dependency can cross into an
earlier phase and a `before` rule can cross into a later one. Ready tasks in one
phase run in ascending ASCII order of their ids. Modules can use `Activation`,
`Admission`, `Agents`, `Creatures`, `Fields`, `Growth`, `Ecology`, `Wildlife`,
`Behaviour`, `Publication` and `Completion`.

A task receives the session, the registry of its phase, the tick and the fixed step.
With active regions, `Growth`, `Ecology` and `Wildlife` use a staged registry, so a
task must not keep the reference. Tasks must be deterministic.

If the host itself fails inside a task or a queued command, throw `SessionFault`. The
session stops for good and keeps the message in `GetRegionSchedulerFault`, with and without
active regions. Do not use it for an error that every peer sees in the same way.

`UnregisterModule(owner)` removes the tasks and commands. It refuses during a tick,
and while another module still orders its tasks around this owner. Keep the module
loaded after a refusal. Without modules, the schedule and its hashes stay unchanged.

A module with tasks must also set `SessionModule::checkpoint`, or a session that
uses it refuses runtime checkpoints. See [Runtime checkpoints](#runtime-checkpoints).

A module can also declare a version, services and requirements. All of them use the
`ModuleRegistry` that already holds the session's own tasks:

- `requires_modules` names another module and the oldest version that works. The major
  version must match. `requires_services` names a service that a registered module
  provides. A missing module, a missing service, an old version or a failed start hook
  refuses the registration and leaves the session unchanged.
- The `start` hook runs after everything the module needs. It can `publish` an instance
  for each service in `provides`. Other modules read it with `find_service<T>`, in their
  start hook or in a task through `context.modules`.
- The `stop` hook runs once, on `UnregisterModule` or when the client or server destroys
  the session. Modules stop in the reverse of their start order, before the session
  releases the world. A module that others still need cannot leave.
- `context.Random(stream, entity)` returns a random stream for this world, module, stream
  name, entity and tick. It needs no saved state, and other modules cannot change it.

`GetSimulationScheduleTraceHash` covers the order of all tasks.
`GetEcologyScheduleTraceHash` and `GetCropScheduleTraceHash` cover the passes inside
the ecology stages and the crop stage.

`GetSimulationScheduleTraceHash()` accumulates dispatched phase and task IDs
for the session lifetime, including visits with no participants. The diagnostic
stays outside save and replay identities. The populated compatibility fixtures
check it alongside stage completions and canonical world hashes.

Stable entity traversal, explicit random-stream seeds, fixed-point boundaries,
and canonical serialization make run/replay and host/peer comparisons meaningful.

Simulation changes must not depend on unordered container iteration, wall-clock
completion, render state, or device-specific results. If a new subsystem owns
authoritative state, it also needs deterministic ordering, persistence behavior,
a named diagnostic hash, and run/replay coverage.

#### Module components {#module-components}

A module can add its own values to entities and have the engine carry them. List a
`ComponentCodec` for each in `SessionModule::components`:

- `id` is permanent and unique in the session. Saves name it. A second module that
  registers the same id gets `DuplicateComponent`.
- `version` changes whenever the bytes change meaning.
- `encode` writes one record for each entity that has the component. `validate` checks
  untrusted records before anything is restored, and can run on another thread.
  `decode` replaces all values and cannot fail. If the checks depend on data, set
  `validate_with_state` in place of `validate`; it also gets the codec's state.
- `max_record_bytes` is the most that all records together can need, plus
  `kRecordOverheadBytes` for each. All components share the limit
  `ComponentRegistry::kMaxBytes`. A session with script packages needs this size from every
  component, and otherwise refuses with `InvalidComponent`.

A record names its entity by `SimulationIdentityComponent::id` or
`CreatureRegionComponent::persistent_id`, never by an `entt` handle. A creature stays in
the registry while its region sleeps, so its values stay too. If a module keeps values in
its own state by identity, set `forget`. The engine calls it when a plant, a creature, a
container or a ground object is gone for good, so that no value outlives its entity. An
`entt` component goes away with its entity and does not need it.

`required` decides what the values are:

| | Required (default) | Optional |
| --- | --- | --- |
| World hash | included | not included |
| Saves and checkpoints | included | included |
| Replication | included | not included |
| A save has it, the session does not | the world does not open | dropped |
| Another version | the world does not open | dropped |

The engine checks a whole save before it restores any of it, so a refusal leaves the
session and the files unchanged. A session also refuses to save over a world whose
required components it cannot read. Register modules before you open a world. Creating
a world clears all component values. Both sides of a checkpoint need the same component
ids and versions, including the optional ones. If only the components differ, the
receiver refuses the checkpoint and `RuntimeCheckpointReport::error` names them.

Values are stored in `chunks/region/components.cmp`. `ComponentRegistry.h` describes
the format. The file exists only when an entity has a value, so a world without module
components keeps the same bytes and hashes.

`ReplicationServer::BroadcastComponents` sends each client the required values that
changed. A client that joins late gets all of them. On the client, give
`ReplicationClient::components()` the session's registry. After a new state arrives, pass
its blocks to `ComponentRegistry::Restore` with `ComponentScope::Required`. If the two
sides registered different components, the receiver reports an error and applies
nothing; leave the session then. A malformed or oversized packet has the same effect.

`ServerWorldRunner` broadcasts after each tick. If a component cannot be encoded, the run
stops with a fault. The network clients in the composed game show bodies only and keep no
session, so they do not restore components. A player who joins a hosted session gets
components in the checkpoint and simulates them from there.

The session copies the codecs, but the module owns `state` and the functions. Keep both
alive until `UnregisterModule` returns `Ok`. It returns `Busy` while a background save,
a world preparation or a `ReplicationClient` still holds a copy.

To show a component, register a `ComponentPresentation` with the client's
`ComponentPresenter`. Each frame its `lights` function offers lights to the renderer's
budgeted queue, and its `sounds` function returns the sounds that should play now. The
renderer draws point lights only. The client starts, moves and stops the voices. Both
functions get const state and run outside the tick. They do not affect the world hash.
Unregister the presentation before you unload its module.

These headers are part of the engine source, not of the installed SDK. They contain no
game types, and the engine boundary check in CI keeps it that way.

#### Components declared as data {#declared-components}

A component that holds only numbers and switches needs no codec in C++. Describe it in a
JSON file:

```json
{
  "schema": "luminumbra.component.v1",
  "id": "camp.fire",
  "version": 1,
  "required": true,
  "max_entities": 512,
  "fields": [
    {"name": "lit", "type": "boolean", "default": false},
    {"name": "heat", "type": "integer", "min": -40, "max": 1000, "default": 20},
    {"name": "fuel", "type": "fixed", "scale": 1000, "min": 0, "max": 60000, "default": 1500}
  ]
}
```

Every key shown is needed, and any other key is refused. There are no floating-point
fields, because peers must agree on every bit. A `fixed` field counts parts of one unit:
with a `scale` of 1000, the value 1500 means 1.5. Its `min`, `max` and `default` are such
counts too. Values stay within ±9007199254740991, which a script number holds exactly.

`max_entities` is a promise that the engine checks. A declaration whose values could not
fit in a save is refused when it loads, not when a world has grown.

`ComponentDeclaration::Parse` reads the file. `DeclaredComponent` keeps the values by
entity identity, and its `Codec()` goes into `SessionModule::components`. Keep that object
while the module is registered. The session removes the values of an entity that is gone
for good.

The codec version is a hash of the whole declaration, except spaces and key order. After
any change, even to a default, the engine treats older values as another version (see the
table above). Raise `version` when a value changes its meaning and nothing else in the file
does.

#### Runtime checkpoints {#runtime-checkpoints}

`world::RuntimeCheckpoint` copies a running world with active regions so that another
session can continue it. `Capture` runs on the simulation thread between two ticks and
changes nothing. `Encode` can run on a worker while the host continues. `Restore`
builds a separate session and returns it only when its physics owners and authority
hash equal the captured ones. Byte, chunk and time limits apply to `Capture`. The
input to `Restore` is untrusted: its version, sizes, order and digest are checked.

| Runtime state | Handling |
|---|---|
| Tick, seed, preset, content, configuration, schedule revisions | Captured or compared |
| Terrain, edits, water, water cursor, rest levels, cold chunks | Captured |
| Region ledger, identity allocator | Captured |
| Plants, creatures, containers, ground objects, destructibles | Captured |
| Field pages (soil, irrigation, scent, weather), energy, traces | Captured |
| Delayed events and deposits | Captured |
| Physics bodies, avatars, player, body allocator | Captured |
| Random streams | Derived from the seed, identity and tick. No generator state exists |
| Module state behind `SessionModule::checkpoint` | Captured |
| Module tasks without a codec, queued commands, a partial tick, flying debris | `Capture` refuses |
| Retired avatar slots | `Capture` refuses. Call `PhysicsSystem::compact_avatar_characters` first |
| Regions disabled | `Capture` refuses |
| Script state, state of modules with commands only | Not captured. Listed in `not_captured` |
| Event subscribers, command history, schedule trace hashes, telemetry, rendering | Not captured. The new session starts its own |

A module codec has a version, a maximum size and two callbacks. The receiving session
must register the same modules with the same tasks and codec versions before `Restore`.

#### Joining and rejoining a running session {#session-join}

`Net::SessionJoinHost` admits a first-time player while the host keeps ticking.
`Net::SessionJoinClient` is the other end. Each fixed tick the host calls `Poll`,
`BeginTick`, steps its world with the returned `SessionTickRecord`, then calls `EndTick`.

1. The client sends a request. The host refuses another protocol version, another rock
   content pack, other [script packages](scripting.md), another fingerprint,
   or a full session before it makes a checkpoint. The fingerprint covers the content, the
   configuration and the engine line. From 1.0.0 on, two patch versions of one minor version
   share a line, as in server discovery.
2. `RuntimeCheckpointSource` captures at a tick boundary and encodes on a worker. Joiners
   that wait at the same time share one checkpoint.
3. The client restores the checkpoint in a separate world and applies the tick records
   since then. It reports the authority hash on the ticks that the host marks.
4. When the joiner is close behind with a matching hash, and the `spawn` hook says that
   collision is ready, one tick record activates the avatar. `World::SessionRoster` applies
   that record in every world, so the avatar appears everywhere at the same tick.

Each player has a common body (`body::BodyEntry`). `GameSession::ChangeBodyOwners`
changes the roster and the bodies of a tick together or not at all, and every peer repeats
the clearance check. The body key comes from the player number, which a session never gives
to someone else, so a returning player gets the same body and state back. `ServerWorldRunner`
uses the balanced biped when the caller gives no plan, and refuses a plan that is not durable.

`SessionInput` carries `BodyIntentV1` commands. One message repeats the last few and stays
inside the 256-byte limit. Every peer admits them through the ledger of the body. A command
that arrives late moves to the next tick once. A body without a command keeps its movement
for two ticks and then stands still. Bad input is dropped and never fails a tick.

An input can carry one `SessionAction` in front of the commands: dig, fill, plant, water,
fertilize, harvest, pick up, throw, equip or strike. `SessionActions` decides about it at the
same tick in every world, and the hosting player's own actions take the same way. It checks
the distance from the eyes of the body, who carries an item, and the time since the last
action. A refused action also costs its time. The answer and the carried items are part of the
checkpoint and of the session hash. A strike pushes a player away and does no damage. Plants
belong to nobody.

An interrupted, refused or timed-out join leaves no avatar. `SessionJoinLimits` bounds the
players, open connections, simultaneous joins, checkpoint size, pieces in flight, kept
history and time.

One network address gets at most four waiting connections and four places. An unencrypted
connection is closed after five seconds. When there is no room for a new connection, the
oldest one that has waited for a second gives way, unencrypted ones first. When two players of
one address hold the joining slots, the later one gives way to a player from another address.
A player that already has an avatar never does.

The host also forgets the credential of such a join. When it refuses that credential,
`SessionJoinClient::forgotten()` is true and `resume()` is empty, so the next connection
joins as a new player. A player that has had its avatar keeps its credential instead, and
the refusal stands.

`stall_ticks` limits the time without progress, not only the time without an answer.
During a restore, which shows no progress, only `join_ticks` applies.

A player that is lost after its activation keeps its avatar and its place for
`reserve_ticks` (five minutes at 30 Hz). One tick record suspends the avatar, which then has
neutral input. To return, the client starts with `SessionResume` from `resume()`:

- The credential proves who the player is. An unknown player and a wrong credential get the
  same refusal. A return replaces a connection that the host still believes in.
- When the host still has the missed tick records, the player continues its own world.
  Otherwise, or when its hash differs, it gets a new checkpoint.
- After a matching hash, one tick record resumes the same avatar with a new epoch. The host
  drops input from an older epoch. A `BodyPrediction` given to `BindPrediction` discards its
  local predictions whenever the epoch changes.

`Leave` and `Remove` end the membership at once, and so does the end of the reserved time.

`SessionLink` encrypts every session connection, whatever transport carries it. Both ends make
an X25519 key for this connection alone. BLAKE2b turns the shared secret and both opening frames
into one key per direction, and XChaCha20-Poly1305 seals each frame with its number. A changed,
shortened, repeated or missing frame closes the link. A transport that loses or reorders frames
says so in `KeepsFrameOrder`, and then a repeated or plain frame is only dropped. Nothing about a player
crosses an unsealed link, and there is no unencrypted way to join.

Every accepted join brings a new credential, which ends the one before it as soon as the player
answers. To return, the player answers the host's random challenge with an HMAC-SHA-256 proof,
and the host proves itself the same way. A player that lost its credential, for example because
the game was closed, signs the challenge with the key in `multiplayer/players/player.key` under
its save root. The key never leaves that file. Each world sees another public half of it, made
from its seed and preset. Hosts of the same seed and preset therefore see the same player.
Proofs and signatures also cover this one encrypted connection and the seed and preset of the
world, so a host cannot pass them on to another host. Keep credentials and keys out of logs.

Encryption does not show who the host is. Whoever answers at the address can be a false host that
sees what its visitors do there. Discovery is not authenticated either. Therefore both ends still
refuse a TCP peer outside the local network unless `allow_public_plaintext` is set.

Players also return after the host restarts. Every save of a hosted world holds, as
`session_players` in `world_info.json`, who owns its avatars and what they carry. It does not
hold credentials: the host makes each one from a random salt in the record and its own secret,
`session_host.key` in the save root. Keep that file private: with it and the save, anybody can
take a player's place. Both key files are made for the current user alone, and a link in their
place is refused. A returning player's place is kept
for `restart_reserve_ticks` (30 minutes at 30 Hz) from the start of the host.

- A damaged record or key stops the host with an error that names it, and nothing is changed.
- A record from another host's key, one with another number of the host's own avatars, or none
  at all lets nobody return. Those avatars leave, with what they carried, and a warning is logged.
- A player lost before its activation is not in the record.
- The client holds a credential in memory during a visit and never writes it down. After the game
  was closed, or when the host moved to another address, the key brings the player back.
- Anybody with a copy of `player.key` can take the player's place while the player is away. Of
  two copies of the game that play at the same time, the second joins as a new player. Without
  the file the game makes a new key, which hosts see as a new player. A damaged file is kept and
  not used, so the player is new on every visit until the file is removed.

`Server::ServerWorldRunner` hosts when `ServerWorldRunnerConfig::session_host` is set, and
`Server::SessionGuest` joins. `FindSessionSpawn` admits an avatar only where the streamed chunk
has collision. Without those settings, no join class is constructed. In `luminumbra_server_app`:

- `--net-host --session --clients <n>` hosts a world over TCP.
- `--net-join --session --host <address>` joins it as a headless client.
- `--allow-public-plaintext` lifts the restriction to the local network. The session itself stays
  encrypted.
- `--artifact` writes the hashes, and on the host also the size and time of each checkpoint.

The graphical client can host and join worlds too, but its menu entry is off by default. Start
the client with `LUMIN_PLAY_TOGETHER=1` to get **Play together** in the main menu. The page
hosts a new world, one that was hosted before or a copy of a single-player world, and joins a world from the local network list
or a typed address and port. A typed address needs no discovery: the
client asks the host itself for its world (`Ask` and `World` in `SessionJoinProtocol.h`), then
joins. It takes IPv4 numbers on the local network, with port 24642 unless one is typed. Host names
are not resolved.

- A host runs its world in the same program and joins it through the same path as everybody
  else. Hosted worlds are saved in `multiplayer` under the save root, apart from single-player
  worlds.
- Hosting a single-player world makes a copy in `multiplayer` first, named `<id>_copy<N>`. The
  original is only read, because a single-player game cannot continue a world that a host saved.
  The page says so. A save that was interrupted must be opened once in single player first.
- Leaving gives up the player's place. Closing the game or losing the connection keeps it, and
  the client returns with its credential or its key. After a refused credential the page
  offers to join as a new player.
- A visited world follows the host's ticks, and other players are plain figures. The player's
  own body is shown ahead of them: `SessionGuest::forecast` steps a copy of it through the
  commands that the host has not applied yet, 30 at most. A difference from the host fades within
  half a second, and one over 1 m moves the view at once. The forecast is never part of the
  world, so it changes no hash. Sounds wait for the host. Digging,
  filling, planting and tending work as at home. The Grab, Throw, Reload and Melee bindings
  pick up, throw, choose a carried item and strike. When the host refuses an action, the player reads why.
- A visited world looks like one of your own. The animals are the host's: every guest simulates
  the same ones, and `UpdateVisitedWildlife` draws copies of them in the client's scene. Caves are lit
  there too. The far terrain reads the checkpoint that the guest started from, plus the chunks
  that are loaded now. Not shown yet: scent trails, and props that only the client places.

##### Hosting simulates the world twice {#hosting-simulates-twice}

A hosting client is a guest of the host inside its own process, so the world exists twice: about
twice the memory for the loaded world, and twice the time for each tick. This is deliberate for
now, because the host then treats every player alike. To simulate it once:

1. The client shows the host's own `GameSession`. The host ticks on its own thread, so each reader
   on the frame thread (meshes, collisions, far terrain, animals, sounds) needs a committed
   snapshot, or the tick has to move to the frame thread at a point where nothing reads.
2. The hosting player gets a place in `SessionPlayers` without a link. Its commands enter the same
   sealed tick input, so checks for reach, ownership and rate stay the same.
3. Everything that `SessionGuest` gives the view needs a source on the host: the roster, the
   forecast, refused actions and the received ticks.
4. Pausing, leaving and saving act on the one world. Today the visit can be dropped alone.
5. The per-tick hash comparison with the own guest goes away. It finds differences between host and
   guest early, so a test or a debug mode has to replace it.

Proof needed: equal hashes of the host with and without the direct view, a remote guest that stays
equal to it, and measured tick time and memory before and after.

#### Reconnecting lockstep peers {#lockstep-reconnect}

`LockstepSession` connects two established peers and does not use the join protocol. With
`LockstepConfig::reconnect` set on both sides, a lost link suspends the session: `PumpTick`
returns `Suspended` and no tick runs. Call `Reconnect` on both sides with a new link. Each side
proves the key made from two tickets that were exchanged after Hello, then sends the inputs and
hashes that the other side missed.

Both worlds must still be in memory. The session ends as disconnected when the peer said
goodbye or when the kept input history no longer covers the gap. A suspended session has no
time limit of its own: call `Disconnect` to give up. The tickets cross the link once, so this
option has no effect on an unencrypted link outside the local network. Replication and replay
do not use it. `--lockstep-loopback --lockstep-drops <n>` exercises it.

### World generation and streaming

`Luminumbra::Systems::SHIELD_WorldSystem` owns procedural density/height
sampling, chunk generation, streaming, and terrain edits. Near terrain uses
resident chunk data; far terrain uses region tiles and reduced SDF authority.
The [SHIELD SDF contract](shield/sdf-contract.md) defines sign convention,
sample ownership, shared borders, and LOD behavior.

Legacy far snapshots track world/region authority publication separately from
each captured chunk's voxel revision and provenance. A direct edit to a resident
chunk's SDF followed by `mark_voxel_data_dirty()` advances the chunk revision and
stales an earlier capture without advancing the publication counters. Shrinking
or growing the graphics horizon changes derived mesh admission, preserving
edited authority and rejection of stale captures.

Generation and meshing may execute through `JobSystem`, which has high and
normal priority lanes plus starvation protection. Completion timing is not
publication timing: batches become visible in deterministic dispatch/tick order.
World-generator reconfiguration takes an exclusive epoch while sampling jobs
hold shared epochs, preventing a worker from observing a half-rebuilt generator
set.

### ECS and systems

The registry is owned by `GameSession`; component definitions live under
`src/luminumbra_common/components/`. Systems are grouped by responsibility under
`systems/`, `simulation/`, `ai/`, `fields/`, and `foliage/`. A system that
participates in authoritative simulation is called from the explicit fixed-tick
sequence rather than from a presentation frame callback.

Instinct planning, perception/awareness, scent deposition and steering, creature
brains and plant growth already run in this sequence. They operate on entities
with the relevant components. The server can boot deterministic avatar, creature
and plant rosters; an empty default roster does not mean these systems are unwired.

Shipping simulation features are enabled by default. Explicitly disabled features
retain the empty-neutral contract:
when disabled or without participants they allocate no authoritative state,
write no save records, and contribute no hash bytes. This keeps disabled
configurations stable within the current world format.

### Persistence, replay, and networking

`Luminumbra::Persistence::WorldSaveService` persists canonical world/chunk
records. Existing saved chunks are adopted before generation fills gaps, so
procedural regeneration cannot overwrite edits. Replay checkpoints capture the
top-level world hash and named subsystem hashes from one quiesced snapshot.

Networking and replication live under `net/` and `network/`. Transport delivery
is separated from simulation activation: commands and replicated state become
authoritative only at their assigned tick/order. Hashes localize a desync without
making logs or timing part of the state itself.

The multiplayer session check (`SessionPlayers::Hash`, exchanged every
`WorldSessionHost::kHashTicks` ticks) is a separate binary digest, not the canonical
text hash. `GameSession::CaptureSessionDigest` folds the same authority state as the
composite capture (chunks or regions, runtime slots, registered contributors) through
`Core::SessionDigest`, a streaming XXH64 over a defined byte stream: little-endian
integers, counted arrays, exact float bits with every NaN folded to one value and -0.0
kept distinct from +0.0. The session hash adds owner continuation, roster and actions.
It never equals a save, replay, checkpoint or golden hash, and those keep their bytes.
The digest value is what peers compare, so any change to what it covers or how it folds
bumps `Net::kSessionJoinVersion`. Add a chunk field to `ChunkHashField` and the digest
refuses to compile (or throws) until the field has an encoding; add an
`AuthorityRuntimeHashes` member and `ComputeSessionDigest` stops compiling until it is
covered. The per-field tests are in `test/common/SessionDigest_test.cpp`.

TCP admission, lockstep and replay compare effective simulation configuration and
resolved preset-content identities before admitting state or stepping ticks. The
content identity binds canonical preset JSON and a sorted manifest of exact biome
and structure dependency bytes; generation uses that immutable snapshot. Runtime
and soak TCP slots release peers that fail to complete a matching Hello within
10 seconds (issue #315). The shared networking Hello is version 4. Replay readers
distinguish complete recordings from diagnostic suffixes with an elided prefix.
Older Hello layouts are refused. See the
[identity contract](development/system-config-identity.md) for the effective
SystemConfig/presentation split, refusal rules and dependency encoding.

Lockstep is a direct two-peer protocol: Hello must match the configured remote
client slot, and a peer can submit only its own inputs. Hello exchanges start,
minimum and maximum horizons, checkpoint cadence, transport frame size, and
retention budget settings. Local and received settings must satisfy
`0 < horizon_min <= horizon_start <= horizon_max` before any input scheduling.
Both sides must use identical horizon, cadence and budget settings; incompatibility
fails before input scheduling with an explicit `handshake_error`. The frame size is the minimum of both transports and each side's
`max_frame_payload_bytes` setting; callbacks can inspect the result through the
const `AdmissionStatus().frame_limit` diagnostic.
Inputs must be newer than the consumed tick and no more than twice the maximum
configured horizon ahead. Hashes must be cadence checkpoints within that lookahead
and newer than the contiguous confirmed checkpoint prefix; delayed hashes for executed ticks still participate in desync detection.

Retention is derived, rather than dropping reliable messages when a container
fills. Let `L = 2 * horizon_max`, `C = ceil(L / cadence)` and
`W = kReceiveQueueFrameLimit + C + 1` (with no hash slots when cadence is zero).
The sender pauses simulation after `W` unconfirmed checkpoints while continuing
to receive; only the oldest unconfirmed tick advances the confirmation prefix.
The receiver reserves `L` input slots and `W + C` hash slots, including remote
lead and the next checkpoint needed for confirmation regardless of arrival order.
Multiplying these slots by the negotiated maximum frame size gives the encoded
byte bound; overflow is rejected before scheduling. The single remote's per-peer
and aggregate bounds are identical. Zero `peer_retained_byte_limit` and
`peer_retained_message_limit` select these derived bounds; explicit budgets must
fit all negotiated traffic or handshake fails. A tick within the negotiated
window is never discarded for capacity. Invalid slot, stale/future, malformed,
conflicting or oversized messages are dropped and counted in session status.
These rules apply above Loopback, TCP (Windows/POSIX), GNS and Steam transports.

Each `Handshake`, `PumpTick` or `Disconnect` call owns one receive-work budget,
shared with nested input/hash sends, retry refusals and closure drains. It permits
at most 1024 receive polls, including empty or malformed frames and unsuccessful
polls, and stops polling once delivered payload bytes reach 256 KiB. One final
frame can cross the byte threshold; its payload is bounded by the existing
64 MiB transport maximum. Transport queues and read-ahead retain their existing
bounds. Saturation leaves subsequent frames queued and allows an available
agreed tick to advance; it does not change input bytes, ordering or hashes.
`Finished` waits for an empty receive poll. A saturated local disconnect stops
simulation immediately and defers transport close and storage release; its owner
keeps the session and transport alive and calls `Disconnect` or `PumpTick` again
until status becomes terminal. A finite backlog drains over successive calls.
A continuously refilling peer can prolong draining, but cannot monopolize one
call or grow retained storage beyond the negotiated bounds.

Replication server/client public receive and send calls share the same 1024-poll
and 256 KiB threshold, including nested refusal and close drains. Admission
control frames consume that budget; a control-batch yield is distinguished from
an empty source. Closing links and transports stay alive until draining finishes,
so queued commands, ACKs and authoritative snapshots precede terminal close.
Server receive pumping rotates its first client after each call. Transport send
and receive capacities may differ; receive validation and snapshot reconstruction
use the receive capacity, and adapters forward both caps without raising either.
The loopback scenario driver uses fixed default horizons of 3–10 ticks and empty
input payloads, with no configurable backlog injection. Its clean-disconnect
artifact requires both session ends to be terminal and free of desync, including
checkpoints processed during disconnect. Registered regressions require native
execution before qualification is claimed.

On `Bye(T)`, the survivor compares queued hashes and drains buffered inputs only
through the sender's final executed tick T. Pre-scheduled inputs after T are
then discarded. Pending outbound retries cannot cut this drain short; closure
is reported before retained input/hash storage is released.

Consumed inputs and confirmed peer hashes are pruned. An out-of-order hash that
already matches its local checkpoint releases all peer strings and retains only
a confirmation marker. Local hashes retain only
unconfirmed checkpoints plus the latest `kReceiveQueueFrameLimit` diagnostic
ticks. Applied input diagnostics retain at most `kReceiveQueueFrameLimit` ticks
and `kMaxFramePayloadBytes` payload bytes, using a deque. Storage therefore depends
on the negotiated limits rather than session duration. The only internal history
consumer is desync export; save-game state does not consume this history.
Every `LockstepSession` automatically streams merged inputs and local checkpoints
to a `QueuedReplayRecorder` backed by `BoundedReplayRecorder`, including the
server lockstep mode, client network driver, and scenario/test drivers. No hook
installation is required. Handshake performs recorder setup and starts one
worker through the existing `JobSystem`. Each tick only enqueues shared references
to immutable, already-encoded merged inputs and local checkpoint strings; it
performs no recorder I/O, replay encoding, or digest scans. A single ordered
consumer performs those operations, including segment rotation and pruning.
Recording uses buffered disk segments beside the dump destination; no per-tick
flush is performed. Segments hold at most 1024 ticks or 64 MiB, with a larger individual
tick occupying its own segment. Confirmed segments rotate once the retained
suffix exceeds 1024 ticks or 64 MiB. All unconfirmed ticks remain pinned, so even
a delayed mismatch retains the divergent tick and its input bytes. Each segment
is closed before deletion, including on Windows. Destruction or completed clean
disconnection removes the working segments; an in-sync session emits no dump.

Outstanding recorder work, including the active tick, is limited to 4096 ticks
and `max(64 MiB, T)` bytes, plus count-bounded queue metadata. Byte accounting
charges retained input/string capacities as well as encoded sizes. Queue admission
reuses preallocated ring slots, takes constant time, and does not wait for the sink.
On overload it latches the first
failure and stops accepting further ticks. Accepted ticks still drain in order;
the recorder never silently drops or resumes a gapped recording. Desync
finalization returns failure and writes `<dump destination>.incomplete` with the
first failed tick and a clear reason. Sink failures use the same policy. Recorder
progress and failure never change simulation outcomes, input scheduling, hashes,
or session pacing. `LockstepStatus::replay_error` reports a detected recorder
failure without performing tick-path logging; a refused recorder open appends
the recorder's fixed-size `OpenRefusal()` text (the failing setup step, a path
tail, and the OS error). `FlushReplayRecorder` is an explicit blocking persistence
barrier; it is not part of `PumpTick`. Desync finalization and shutdown drain all
accepted work before finalizing or removing working files. Complete artifacts
keep the existing paths, wire bytes, checkpoint cutoff, and incremental FNV-1a
prefix digest. Clean shutdown publishes no dump or incomplete companion.

The disk bound is checked at handshake with overflow-safe arithmetic. With
negotiated maximum frame size `F`, maximum horizon `H`, checkpoint cadence `D`,
and the checkpoint window `W` above, define `T = 3F + 46` (maximum encoded tick),
`U = WD + 2H + D` (zero when hashes are disabled), and
`M = max(64 MiB, T)`. Working segments retain at most `B = UT + 3M` bytes,
independent of session duration. Actual usage follows retained record sizes;
the bound is not preallocated. Finalization streams through a fixed 64 KiB
buffer. The final artifact is bounded by `B + 64 MiB + T + 53` bytes including
the header, prefix metadata, and trailer; temporary disk usage while finalizing
is at most `2B + 64 MiB + T + 53`. I/O failures are logged and never change
simulation or hash results; a failed artifact is never reported as successful.

On desync, the recorder finalizes LREC1 at the configured dump destination and
populates the existing `LockstepStatus::dump_path` (the server's peer destination
still appends `.peer`). It keeps every retained input and the local checkpoints
through the divergence. When the prefix has rotated away, an `ElidedPrefix`
record contains its last tick and a rolling FNV-1a digest of its exact encoded
record bytes. `ReadReplay` exposes `elided_through_tick` and
`elided_prefix_digest`; these artifacts support diagnostics, and `--replay`
explicitly refuses to replay them from the seed. LREC1 uses 3/4 for legacy complete/suffix
recordings, 5/6 for the original authority boot and 7/8 for scheduled weather. A recording of
a session with script packages is version 11: a list of package ids and digests around one of
the other versions. Recordings without packages do not change.
The [body controller fixture](@ref body-network) uses 9/10 with a version 2
boot descriptor. It retains only consumed ticks through the divergence and
checks the final tick even when it falls between scheduled checkpoints.
The optional `LockstepHooks::record_replay_tick` remains available for additional bounded,
caller-owned recording; the buffering `ReplayWriter` must not be used as an
unbounded full-session sink.

The shared `NetSocketsTransport` implements reliable and unreliable delivery for
both GNS and Steam sockets. Loopback and TCP always deliver reliably and ignore
`FrameDelivery`. CI builds the GNS implementation against upstream headers and
libraries; that compile coverage does not test a live GNS/Steam multi-client
connection. The owner-provided Steam SDK needs separate build validation.

#### Layered terrain collision {#terrain-layer-contacts}

The controller and Jolt use the same terrain samples. In each 16 m column,
`SHIELD_WorldSystem` resolves edited, parked and committed terrain and
generates missing pristine slabs with the mesher's full-resolution SDF.
Render LOD and worker completion do not select collision. The vertical band
includes the highest surface slab, four slabs below it and up to three more
for relief. This gives at least 64 m below the high point within world bounds.
Deeper cavities lie outside that band.

A lattice site with air below the upper surface marks the adjacent cells.
Each marked cell uses the marching-cubes crossings, including the floor,
walls, underside and exposed surface. Edge positions round to millimetres.
Marked cells with no crossings stay open throughout the band. The remaining
cells retain the heightfield diagonal. An unmarked column keeps its
original Jolt heightfield. A layered column uses one static mesh in the
same body slot. Jolt mesh quantization can slightly
change even exposed surface contacts there. Water remains a separate
medium. A flooded floor still supports contact, and the water surface
does not act as a solid.

Each SDF face has a stable identity from its column, cell, voxel height
and table triangle. The frozen view sorts candidates by identity. Standing
controllers can step 0.7 m on layered terrain and walk slopes through
50 degrees. The capsule must clear the roof throughout
the step. Jolt avatars and creatures now use the player's stair sweep,
including on the surface. The standard integer biped keeps its original
step and slope limits on ordinary heightfields and explicit solids.

Each simulation horizon admits up to 128 columns and replaces at most 128
shapes per preparation. Each column takes up to eight 17³ lattices and
16,384 layer triangles (at most 458,752 bytes of facet storage) plus at
most 512 ordinary triangles. Excess geometry refuses publication. The
128-entry cache shares immutable geometry with the view. A steady tick
reuses published shapes. Digging and filling
invalidate affected columns even when the roof height stays unchanged.
Restoration derives the same triangles from saved authority and the preset.
The authority revision changes because these contacts affect motion.
The terrain generator and save payload formats stay unchanged.

Run the `CaveCollision.*` tests in `surface_query_test` for the roofed
floor probe, underground walks, edit and restore, and lockstep replay.
At seed 8675309 the probe finds 102 dry samples in Caverns and 23 in
Cave Dense. The Caverns walk starts at `(-269, -20.5, -672)` and checks
ground contact, roof cover and water on each frame in both directions.
`BodySweepCourse.LayeredStepSlopeAndHeadroom` in `common_tests` checks
the step, slope and clearance limits.

#### Player and avatar saves {#player-controller-save}

An ordinary walking save records the feet plus `1.8 × 0.95` metres on Y.
The inverse always uses this same standing height, including after a change
of rig or stance. Detached Noclip saves the camera anchor. The isolated
biped host admits an anchor-only world as an idle player after checking the
world identity, profile, bounds and standing clearance. It refuses a spawn
save that would orphan another owner, a shared action or a held object.

The [body migration](@ref body-migration) introduces **controller scalar
version 3** for explicitly selected bipeds. Legacy Jolt controllers still
use scalar 1. Both tag double precision at bit 16 and refuse a different
precision. The rigid scalar remains 2. The world container stays at 2,
indexed metadata at 3 and terrain generation at 1. The outer
`Persistence::OwnerContinuation` stays at 2 with the same 40-byte avatar
wrapper. Avatar ID, feet, facing and velocity must match the body projection
bit for bit.

The little-endian biped scalar starts with a 32-bit version and 32-bit
payload length. The payload contains the controller kind, wrapper ID, typed
body key with generation, 16 hex digits of body identity, length-prefixed
canonical body state, committed collision shapes, pending impulses, buffered
offline commands, equipment masses, injury flags and optional custody
record. Counts and lengths use 32 bits. Each committed shape retains its
role, index and two segment ends. A positive radius describes a capsule.
A zero radius marks a box with coincident ends at the centre, followed by
three signed 64-bit half extents in millimetres and the four signed 32-bit
components of its local rig quaternion. The loader refuses scalar 2 biped
saves because their enclosing capsules cannot recover the authored boxes.
A 64-bit FNV-1a checksum covers the header and payload. The limits are 4096
bytes per canonical state, 64 KiB per scalar, 1 MiB of combined owner data
including wrappers and terrain samples, and 1536 KiB for the encoded record.

A session declares its save policy at creation. Exact saves require a
complete tick boundary and use the existing full snapshot and undo journal.
An exact record takes precedence over the spawn anchor. The reader restores
terrain and rigid owners in scratch, then validates the ordered body group,
action slices, retained items, support and clearance before adoption.
An incompatible or incomplete exact record refuses the load. Offline
reopen keeps the input queue and future commands. A fresh network join
uses a new session epoch and drops the old transport buffer.

#### Field-page save format (FPG1)

`chunks/region/field-pages.fpg` uses explicit little-endian integers, without C++
struct padding. Its 12-byte header contains `FPG1`, a u16 version, the u16 channel
mask (31), and a u32 section count. Nonempty sections appear in ascending type
order: u16 type, u32 payload length, u32 record count, then records. The payload
length includes the four-byte count. An eight-byte FNV-1a-64 footer covers all
preceding bytes (offset basis 14695981039346656037, prime 1099511628211).
An empty store writes no file; the total file limit is 64 MiB.

The ambient grid is world-anchored: 24 m cells, grouped into 16 x 16 pages.
The 512 m region containing a cell's centre owns it, including on pages shared
by several owners. Initialized cell indices lie in `[-699051, 699050]` on each
axis. A page has four u64 initialization-mask words; cell index is
`local_z * 16 + local_x`, followed by five channel-major arrays of 256 u16 words.
Uninitialized cells contain zero in every channel.

Existing pages evolve under the regional schedule: due-owner interiors relax
toward the epoch target with arithmetic shift 4, while cross-owner exchange
reads sealed previous-tick cells at the common cadence phase. Absent or frozen
owners do not exchange. Frozen content stays unchanged per owner, including
when another owner updates its cells on a shared physical page.

| Channel / mask bit | Stored meaning | Session consumer |
|---|---|---|
| 0 / 1 | Wind X, signed i16 bits in units of 1/1024 m/s | Ground wind; mid/high layers multiply by 2/4 |
| 1 / 2 | Wind Z, same signed units | Ground wind; mid/high layers multiply by 2/4 |
| 2 / 4 | Moisture, unsigned `[0, 65535]` | Rain/snow intensity divided by 65535 |
| 3 / 8 | Front, unsigned `[0, 65535]` | Clear/overcast/rain/snow/fog at thresholds 13107/26214/39321/52428 |
| 4 / 16 | Charge, unsigned `[0, 65535]` | Aether emission divided by 65535 |

The append-only seed registry reserves `+39` for ambient cells and `+40` for
regional weather. Ambient seeding mixes world seed, channel, signed cell X/Z
and epoch `absolute_tick / 8`; initialized cells survive thaw without reseeding.
Regional weather mixes `world_seed + 40` with separate spawn
`0x535041574e000000` and strike `0x535452494b455300` domains. Spawning also uses
owner coordinates and owner active age; strikes use storm salt and storm active
age. These streams retain their existing numeric values; the next free offset
is `+41`. Legacy procedural wind/weather/lightning/aether retain `+11`/`+12`/
`+13`/`+14`; energy retains its RNG-free reserved `+38` slot.

Record widths below exclude the ten-byte section header. Owner coordinates and
cell/page keys are pairs of signed i32 values. Floating state is encoded as
exact binary32 or binary64 bits, never native struct bytes.

| Section | Record layout in wire order | Bytes / record | Record cap |
|---|---|---:|---:|
| 1: ambient | Page key, four u64 masks, five arrays of 256 u16 words | 2600 | 16384 pages |
| 2: storms | Owner, binary32 centre X/Z, velocity X/Z, intensity; u64 absolute spawn tick; u32 lifetime, salt, active age | 48 | 65536 total; 16 per owner |
| 3: strikes | Owner, u64 absolute strike tick; binary32 X/Z, magnitude; u32 storm salt, active age | 36 | 65536 total; 32 per owner |
| 4: scent | One-metre cell key, four binary64 concentrations | 40 | 65536 cells |
| 5: soil | One-metre page key, four u64 masks, 256 i32 values | 1064 | 4096 pages |
| 6: irrigation | One-metre page key, four u64 masks, 256 i32 values | 1064 | 4096 pages |
| 7: weather clocks | Owner, u64 active age | 16 | 65536 owners |
| 8: scent floors (v3) | Aligned one-metre block key, four u64 masks | 40 | 4096 blocks |

Pages, scent cells/blocks and clocks sort by signed `(x, z)`. Storms sort by
`(spawn_tick, salt)` and strikes by `(strike_tick, storm_salt, world_x_bits,
world_z_bits)`. Storm identity is unique across owners. Weather positions are
finite and within `[-16777216, 16777216)` metres, and their position-derived
owners match the stored owners. Velocity components are finite with absolute
value at most 32 m/s; intensity and magnitude are finite in `[0, 1]`. Storm
lifetime is nonzero and active age is less than lifetime; strike active age is
at most one. Absolute weather ticks and owner ages are below the WorldClock
tick limit. Scent concentrations are finite and nonnegative. Soil and
irrigation values lie in `[0, 1000000]` and `[0, 4000000]`, respectively.

The save service checks every initialized ambient/soil/irrigation cell and
every storm, strike, scent cell/floor block and weather clock against the saved
active-region ledger. A nonempty field store requires that ledger and an indexed
snapshot transaction. A missing optional FPG member loads an empty store only
when consistent with the snapshot index. A present empty file is corrupt.
On this implementation, empty ambient authority retains procedural sampling;
automatic first-due activation and procedural-storm adoption remain pending
for issue #136. Missing-file admission alone does not establish activation.

| Input or save condition | Current refusal/result |
|---|---|
| Missing FPG, absent or consistently absent in the index | Empty store; no load-time advancement |
| Present FPG without an index; indexed presence, size or checksum mismatch | Inconsistent snapshot |
| Unreadable file or file over 64 MiB | Field pages load failed: unreadable or oversized file |
| Truncation, checksum mismatch, wrong magic/channel mask, unsupported version (including future versions) | Field pages load failed; generic corrupt typed record diagnostic |
| Invalid section type/order/count/length, record cap, duplicate identity/key, noncanonical encoding or invalid numeric state | Field pages load failed; corrupt record or specific page-validation diagnostic |
| Empty page mask, nonzero uninitialized cell or initialized cell outside the grid domain | Field pages load failed; specific page-validation diagnostic |
| Nonempty store without the saved ledger, or any owner absent from it | Corrupt field pages: orphaned owner |
| Nonempty save outside an indexed transaction | Field pages save refused |
| Cancelled load | Saved-world validation cancelled |

Parsing and loading stage candidates before replacing output; refusals preserve
the caller's field state. Whole-world entry applies its separate transactional
admission rules before publication.

Version 3 adds section 8 for compact scent floors. Each 40-byte record contains
signed i32 world-cell x and z, both aligned to multiples of eight, followed by
four u64 masks in scent-channel order. The block spans 8 x 8 one-metre cells;
bit `(cell_x - x) * 8 + (cell_z - z)` represents the exact binary64 concentration
`1.0e-9` in that channel. Cleared bits contribute zero. At least one mask must
be nonzero. Blocks are unique and sorted by signed (x, z). Both coordinates must
lie in `[-16777216, 16777216)`. Section 8 holds at most 4096 blocks; section 4
continues to hold at most 65536 explicit scent cells, each with four binary64
bit patterns. A floor bit and a nonzero explicit value cannot occupy the same
cell/channel. Other channels in the same cell can use either representation.

The writer selects v3 exactly when floor blocks are present, and v2 otherwise.
The reader accepts v2 and v3, validates the records, and requires byte-identical
re-encoding: v2 with section 8 and v3 without it are rejected, as are duplicate,
unordered, empty, conflicting, oversized or otherwise noncanonical records.
Existing v2 saves keep their bytes, including explicitly stored floor values;
unchanged captures preserve that encoding. Readers supporting only v2 must
refuse v3 as an unsupported format rather than silently dropping section 8.

Canonical whole-store identity is `field_pages:v3:` followed by the file bytes
when floors exist, and `field_pages:v2:` otherwise (empty stores contribute
nothing). Per-region evolution bytes use `|evolution:v3:` when that owner has
floor blocks, and `|evolution:v2:` otherwise, with section 8 included only when
nonempty. Runtime retention protects frozen owners and cached digests. At either
scent limit, a capture may retire eligible historical entries outside its
window, in signed (x, z) order. The retirement scan examines at most twice the
window's cell count. If it cannot free enough storage, the window update is
refused transactionally, the live grid is restored from authority, and later
simulation ticks continue.

## Client framework

The client under `src/luminumbra_client/` owns windowing, input, UI, audio, and
rendering. It may read common state and maintain presentation caches, but it may
not mutate simulation based on frame rate, GPU visibility, capture output, or
audio availability.

### Frame and render graph

`main_client.cpp` hosts the frame loop. Fixed simulation ticks run independently
of presentation; render preparation then consumes the current world state.

`Luminumbra::Rendering::RenderGraph` declares the ordered GPU stages and their
named read/write resources.
`Luminumbra::Rendering::BuildLuminumbraFrameGraph()` is the canonical graph; the
runtime executor trace is tested against its schedule. A new pass therefore
needs both graph resource declarations and an executor implementation.
Structural tests catch read-before-write and ordering errors, while
software-OpenGL captures validate visible output.

Backend-specific handles remain behind the rendering/RHI boundary. Common engine
types do not include OpenGL or Diligent objects, which preserves the headless
server dependency boundary.

OpenGL is the shipping renderer. The opt-in Diligent targets have a required CI
lane with software GL and Vulkan device bring-up and calibration-cube parity;
they do not provide a shipping second renderer. The G-buffer already supplies
camera reprojection and instanced foliage wind-sway motion to TAAU. Previous
rigid-object transforms and previous skinned bone poses remain missing.

Far-tree impostors are enabled by default. At load, the renderer selects an
atlas tier from detected VRAM capacity. Changing the texture pool adjusts
resident mips within that tier. A species can set a shorter
[draw distance](@ref parts-canopy).

| Hardware tier | Views | Image side | Bytes per BC7 image with mips | Maximum range | Atlas share of texture pool |
| --- | --- | --- | --- | --- | --- |
| GTX 1060 (up to 6 GiB) | 8 × 8 at 128 px | 1024 px | 1,398,128 | 1500 m | 1/8 |
| RTX 4070 (above 6 GiB) | 12 × 12 at 170 px | 2048 px | 5,592,432 | 3000 m | 1/4 |

If the driver omits capacity, a recognized Low GPU model selects the smaller
tier. Other models use the larger tier subject to the pool cap.

Each mesh variant gets its own albedo and surface image pair. Enable **Share
tree impostors per species** (`shared_tree_impostors`) in graphics settings
to keep only the first variant's pair per species. Nearby trees retain their
mesh variants. Temporal antialiasing dithers the handover in both directions.

The pool meter counts both images and every resident mip. The renderer also
limits atlas memory to the space below 90% of the pool after material arrays
and the lookup table. Under pressure it drops the largest mip across the
species until the set fits. If even 256 px images exceed the cap, it releases
the set and uses the mesh fallback. Mesh LOD policy stays independent.
Packed chains in CPU memory allow detail to return when the pool grows.

Scene depth uses `GL_DEPTH_COMPONENT32F` with reversed-Z and
`glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE)`: the 0.1 m near plane maps to 1,
the 3200 m far plane and cleared sky map to 0, and visible geometry wins with
`GL_GREATER` (or `GL_GEQUAL` for equal-depth overlays). Depth reconstruction
uses the sampled value directly as clip Z. Camera frustum extraction uses
`row3 - row2` for the near plane and `row2` for the far plane.
Shadow cascades retain conventional orthographic depth, clear to 1, and use
`GL_LESS`; ShadowPass temporarily selects `GL_NEGATIVE_ONE_TO_ONE` and restores
the scene convention afterward. Shadow-coordinate sampling remains unchanged.

See [lighting settings and mod submissions](@ref lighting-settings) for the
Low, High and Ultra-RT presets, scene overrides, capability refusals and
the bounded SDK queue for dynamic lights and effects.

Directional-light inputs describe ray travel; surface lighting uses their
opposite. Each shadow cascade clears its own depth layer every frame. Aether
enhances authored emissive materials without making ordinary ground emit light.
The contrast curve preserves black and shaded material differences. Public
procedural tree leaves use a two-sided cutout with consistent reflectance across
mesh LODs. Ground-cover sizes in `data/common/foliage/scatter_set.json` are metres
before 20% variation; grass is 12–20 cm tall, with wind bend bounded by blade height.
Grass anchors use the triangles uploaded to the terrain renderer, including mesh
replacement and removal. Visibility follows the frustum and scene depth, without
an artificial screen-height cutoff. Live rain and snow use camera-relative spawn
volumes with particles that retain world-space positions; wind does not distort
the terrain image. Ground snow cover samples weather at the terrain elevation.
The weather fog layer activates for fog weather; clear-air haze belongs to the
aerial pass. Both layers account for how much of an elevated sightline passes
through air near the ground.

Ground cover from a kit may carry a surface page (`cover_kit_surface.v1`,
@ref parts-cover-surface). The page index rides above the palette index in the instance's
`rampIndex` (1024 per page), so the 40-byte instance and the scatter compute shader do not
change, and a card without a page keeps the drawn blade bit for bit. `foliage.frag` then reads
three layered images, lights the leaf from behind with the canopy rules (`u_leafLight` of
`g_buffer.frag`: share x thickness x cut-out, snow stops it), flips the normal on the side
that faces away from the eye, and applies the page's back tint. Both devices draw it: OpenGL
binds the arrays on texture units 12 to 14, Vulkan through the program's resources.

Live thunder and lightning consume the same visible weather events, including
the strike tick, storm salt, position and magnitude. The terrain height sampled
at impact fixes both the listener distance and the base of the bolt. Thunder
travels at 343 m/s. The renderer keeps the eight strongest flashes, resolving
ties in schedule order. Each flash reserves one of the 32 point-light slots
for its lower channel, leaving the remaining slots for the nearest scene lights.
Clipping the bolt out of view still lets it light nearby ground.

The moving cloud field can screen up to 35% of the flash even at night.
The point light uses the same rain-darkened albedo and film-dependent roughness
as other lights. The weather capture checks the light count, cloud shadows and
wetness alongside the measured pulse, bolt shape and contrast.

Underwater effects require the camera to be between a water bed and its surface.
Dry underground space below sea level remains air. Underground streaming retains
a bounded full-SDF neighbourhood around the player below the surface band,
up to 128 m horizontally and 64 m vertically within the active chunk budget.
Aerial haze and water depth reconstruction distinguish cleared sky depth from
all visible terrain depths. Screen-space god rays use opaque depth to mask land.
The current far terrain radius is approximately 3 km, with a 3200 m camera far
plane; it is a finite horizon and does not provide unlimited distant terrain.
Distant surface tiles remain resident beneath the live terrain ring. The camera-region
near-plane guard applies only near that region's vertical bounds, so an elevated view
does not lose a square of ground beneath it. Water tint and caustics use the water pass;
opaque cave floors do not become water-coloured simply because they are below sea level.

### UI, audio, and optional data

RmlUi documents and engine-owned component/listener lifetimes form the UI layer.
Audio banks in Git are metadata only; sound binaries remain optional and
external. `--no-audio` selects `Luminumbra::Client::NullAudioManager`. Normal
startup loads the metadata manifests, while absent external event files degrade
to silence without preventing the world from starting.

Audio coverage includes synthetic silent-WAV bank fixtures for manifest paths,
event references and species calls, mixer/environment math, volume readback math,
and physics-backed occlusion tests. These tests do not establish the fidelity of
external recordings, device playback or a complete reverb implementation.
Environmental audio authoring packs use the `client_cosmetic` JSON schemas and
validator documented in [audio-authoring-schemas.md](audio-authoring-schemas.md).

`Luminumbra::Client::Audio::AcousticEnvironmentEstimator` estimates surrounding
enclosure openness, characteristic room size, and three-band surface absorption
(from `data/common/physical_materials.json`) using a bounded spherical probe
ring amortised under a fixed per-frame ray budget. It maps those metrics to
reverb parameters with spatial and output hysteresis so small listener motion
does not oscillate the reverb stage. Authored overrides per zone or per biome
(`reverb.override: true` in `biomes.json`) replace the estimate so stylised
spaces keep explicit tuning.

## Headless server

`Luminumbra::Server::ServerWorldRunner` is the supported headless host around
`GameSession`. `Boot()` starts jobs, creates or loads the world, adopts saved
state before streaming, and prepares the spawn region. `RunFixedTicks()` advances
exact ticks in the server order: physics, session simulation, anchor streaming,
then publication of batches due for that tick. Full streaming quiesces are
reserved for boot, hash/checkpoint, mutation, save, and teardown boundaries.
The runner exposes world/subsystem hashes, replay checkpoints, availability
traces, and full-snapshot persistence for verification and networking.

The server target links the common engine without OpenGL, GLFW, RmlUi, ImGui, or
audio backends. This link boundary is tested and is the practical check that a
new common feature remains genuinely headless.

Avatar state contributes to the `entities` sub-hash. Opt-in creature and plant
rosters exercise simulation and persistence through separate ecology and plant
sub-hashes in the composite world hash.

### Edited terrain {#edited-terrain}

Use `--edited-terrain` to run the heavy save and reload comparison with
a fixed voxel roster. From the repository root, capture the short fixture with

```sh
build/debug/bin/luminumbra_server_app --root . --edited-terrain \
  --preset default --seed 424242 --radius 1 --collision-radius 1 \
  --test-streaming-radius-cap 2 --ticks 2 --heavy-resim 1 \
  --artifact build/edited-terrain.json
```

At tick zero the runner digs a 3 m sphere across the west face of the spawn
chunk, fills the inner 1.5 m and paints the solid core stone. Each stage
records six lattice samples in increasing X order. The middle two are the
shared node read from each chunk. The outer samples stay air after the fill.
After `--ticks` steps the server saves a full snapshot, reopens it in another
runner and advances both worlds by `--heavy-resim` steps. Each count must
be an integer from 1 through 54,000.

The `luminumbra.server_tick_heavy.v1` artifact adds `edited_terrain.center`
and four stages under `edited_terrain` named `initial`, `dig`, `fill` and
`material`. Pin `world_hash` and `sub_hashes.terrain` at each stage and at
the top-level checkpoints `original_at_save`, `loaded_at_load`,
`original_final` and `loaded_final`. Ignore the throwaway `world_id`.
Each checkpoint also reports the observed `sdf` and `materials` arrays.
Exit 0 requires matching saved and continued state. A failed edit, capture,
comparison or artifact write returns 1. Missing output paths, invalid tick
counts, conflicting modes and existing world IDs return 2.

### Smoke budget profiles {#smoke-budget-profiles}

`--sim-budget-profile <path>` enables paired smoke and telemetry. Supply a
`luminumbra.sim_budget_profile.v1` JSON object of at most 64 KiB. The optional
`stages` and `residency` maps take unsigned integer caps, including zero.
The former accepts timed stage names and work counter names such as
`active_region_due`, `streaming_generation` and `streaming_meshing`. The latter
can measure `streamed_sdf`, `streamed_heightmap` and `streamed_mesh`. Omit
`region_scheduler` to retain the configured scheduling defaults.

The CLI refuses malformed or unreadable profiles before boot with exit 2.
An exceeded cap, missing observation or replay mismatch fails smoke with
exit 1. Inspect `sim_budget.enforcement.violations` and `unevaluated` separately.
An unknown counter name remains unevaluated even if no observed limit failed.

## Data and configuration

Runtime inputs have explicit homes:

| Path | Contract |
|---|---|
| `src/luminumbra_common/core/ConfigSchema.json` | Typed system configuration schema and simulation/render residency source of truth |
| `data/common/systems.json` | Engine configuration defaults |
| `data/common/game/systems.json` | The composed game's tuning of its own systems, applied over the engine defaults |
| `src/luminumbra_common/core/*.gen.h` and `res/shaders/config_constants.gen.glsl` | Generated outputs; regenerate with `tools/config_codegen.py` |
| `config/public-asset-inventory.json` | Classification and hashes for published non-source assets |
| `data/` | Manifested runtime data copied into build trees |
| `res/shaders/` | Runtime shader sources and reflection inputs |
| `worlds/` | Authored world definitions and presets |
| Local `.glb` staging | Optional authored model inputs converted to `.lmesh` at configure/build time; not included in this source release |

Configuration keys are declared in the schema and generated into C++ rather
than duplicated by hand. Authoritative keys are distinguished from render-only
keys. Published non-source assets are classified and hashed in the public asset
inventory, with licensing recorded in `THIRD_PARTY_LICENSES.md`.

The far-world requested mode defaults to Ladder, including when systems.json is
missing or the flag is absent. For an explicit Legacy opt-out, set
`render.far_world_ladder.enabled` to `false` in `data/common/systems.json` and
restart the client. The per-user settings overlay only reads `user.*`; this flag
has no environment or CLI override. Effective selection still falls back to
Legacy when Ladder cannot bind, with requested/effective mode and refusals in
the debug HUD and diagnostics. See [Far world horizon v2](far-world-horizon-v2.md)
for the config example and qualification gates. Saved-world far production
authority remains fixture-only until FW S8 (v0.3.1); the renderer reports an
explicit unavailable/refusal diagnostic.

### Gamepad input {#gamepad-input}

The client picks one gamepad backend at startup. GLFW is the default on all
platforms. On Windows, `LUMINUMBRA_ENABLE_GAMEINPUT=ON` first tries GameInput
v4. If creation or device callback registration fails, one warning gives the
reason and the client uses GLFW for the session. An empty device list keeps
GameInput active for hot-plug. The public header and loader are MIT licensed.
The separately licensed runtime must be installed for GameInput and is not
bundled. See [GameInput setup and redistribution](@ref gameinput-dependency).

GLFW recognizes pads in its SDL mapping database. GameInput accepts devices
exposing `GameInputKindGamepad`, with Guide available through system-button
readings. A generic joystick may lack either mapping. Each backend keeps one
primary pad until disconnect. A reconnect, even between polls, starts a new
connection. `GamepadInput` applies dead zones, rebinding and the keyboard
gameplay gate. Held controls on a new pad or across UI capture stay suppressed
until released or centred. Only the resulting `GamepadFrame` enters
`LocalBodyHost`, which builds the body command for the next tick.

### Developer console

The ordinary and QA clients provide the same developer console in Release and
other configurations. F1 opens its searchable widget hub by default; ordinary
Settings provides console access and the default-on performance HUD switch.
Visibility, resolved shortcuts and interactive panel layouts persist under
`user.developer` without changing simulation hashes. The Controls settings section
links to the hub for developer rebinding and hotkey help. Generated help includes
current developer and gameplay bindings. Interactive panels share input/cursor
ownership; passive HUDs do not capture gameplay. Opening the console does not
pause simulation.

| Default hotkey | Module / action |
|---|---|
| F1 | Open or close the developer hub |
| F3 | GPU profiler panel |
| F5 | Reload all shaders (`shader.reload`, no panel) |
| F6 | Cycle debug views (`render.debug-cycle`) |
| F7 | World generation preview panel |
| F8 | Client settings panel |
| F9 | Toggle wireframe effect (`render.wireframe-toggle`) |
| F10 | Shader panel |
| `[` | Slow time (`time.slower`) |
| `]` | Speed up time (`time.faster`) |
| `\` | Reset time scale (`time.reset`) |

The hub shows every module's description and current hotkeys, including unbound
panels and passive overlays. Debug-view, wireframe and time-control panel visibility
is separate from their effect hotkeys. The time keys work only during play,
except `time.reset`, which also works in the free camera.
Developer actions and rebound panel keys work while a panel owns input; focused
text fields block them. `--no-ui`, automated captures and scenario runs suppress
developer overlays and shortcuts without modifying saved preferences.

See [Developer console](developer-console.md) for the complete inventory,
registration API, typed commands, focus rules, save retries and capture overrides.
The generation inspector edits an independent preview; only its explicit
**Apply & Regenerate** button can apply changes to an ordinary local world.

### Environment controls

These are the `LUMIN_*` controls read by the current client/render source. Set
them before starting the process. They affect presentation or diagnostics, not
authoritative simulation hashes. The similarly named `LUMINUMBRA_ENABLE_*`
variables in CMake are build options, not these runtime environment controls.

| Variable | Default and accepted behavior | Read timing |
|---|---|---|
| `LUMIN_RENDER_SCALE` | Uses `user.render_scale` (default `1.0`). A positive `strtof` value overrides it and is clamped to `[0.5, 1.0]`; empty, nonnumeric or nonpositive values leave the configured scale. | Each pipeline startup, after config seeding |
| `LUMIN_TREE_IMPOSTORS` | Unset enables atlas baking and far-tree impostors. Empty or any value beginning with `0` disables; every other nonempty value enables. A failed atlas bake leaves them disabled. | Each pipeline startup |
| `LUMIN_CLOUD_QUALITY` | Client default `2`: quarter resolution per axis. `0` = full, `1` = half, `2` = quarter. Parsed with `atoi`, clamped to `[0, 2]`; empty/nonnumeric becomes `0`. | Client startup |
| `LUMIN_SSAO_QUALITY` | Client default `3`: half-resolution GTAO High with depth-aware upsampling. `0` = 64-sample hemisphere SSAO, `1` = full-resolution GTAO Low (8 samples), `2` = full-resolution GTAO High (18 samples), `3` = half-resolution High. `atoi`, clamped to `[0, 3]`; empty/nonnumeric becomes `0`. | Client startup |
| `LUMIN_ATMOS` | `density,maxDistance,inscatterStrength,warmth`; all four floats must parse to override the current atmosphere. Initial defaults are `0.00045,3000,60,1`. | Once per process on first aerial-context use |
| `LUMIN_GRADE` | `exposure,saturation,contrast,warmR,warmG,warmB`; defaults `1.12,1.30,1.42,1.06,1.0,0.92`. A parsed prefix replaces those fields; remaining fields retain defaults. A positive render-context exposure takes precedence over the grade exposure. | Once per process on first lighting use |
| `LUMIN_MOON` | No forced illumination by default. A nonnegative float overrides moon illumination, clamped to `[0, 1]`. Negative or unparseable input falls back to the pipeline override or lunar cycle. | Once per process on first celestial update |
| `LUMIN_MOON_WRAP_FLOOR` | Float, default `0.25`; parse failure retains the default. The C++ environment parser does not clamp it. | Once per process on first lighting use |
| `LUMIN_CAVE_AO` | `enabled,maxDist,floor,steps,thickness`; defaults `1,24,0.06,8,1.5` (on). Parses a float prefix with an integer fourth field; unparsed fields retain defaults. This is screen-space cave/sky-visibility AO, independent of terrain cave generation. | Once per process on first lighting use |
| `LUMIN_SCENT_DECAL` | On when absent. Exactly `0` disables the scent ground decal; other values enable it. Requires scent data to display. | Cached on first scent-decal initialization |
| `LUMIN_PLAY_TOGETHER` | Off when absent. Exactly `1` shows the page to host or join a world in the main menu. Ignored in scenarios and captures. | Client startup |
| `LUMIN_TRACE_FIELDS` | On by default. Exactly `0` disables ground traces and grass wear. | Client startup |
| `LUMIN_FRAME_SCAN_SETTLE` | Frame-scan capture default `90` frames. A positive `atoi` result overrides the settle target; other values leave it unchanged. This diagnostic override is not set by the gates. | Client argument/capture setup |
| `LUMIN_GL_DEBUG` | Off if absent, empty or exactly `0`. Other values install synchronous GL debug output when KHR_debug entry points exist; exactly `verbose` also enables notification messages (low/medium warnings are already enabled). With Vulkan they switch the Khronos validation layer on instead, if it is installed. | Callback installation; subsequent calls return immediately once installed |
| `LUMIN_RHI` | Selector default `gl`; case-insensitive `gl`/`opengl`, `vulkan`/`vk`. Empty leaves the saved `backend` graphics setting in charge; unknown values log a warning and select GL. Vulkan needs a build with `LUMINUMBRA_ENABLE_DILIGENT` and is experimental. Where it cannot start, the client logs the reason and starts GL. If the Vulkan device is lost during play, the client saves, leaves and starts itself again on GL. | Once at client startup, before the window |
| `LUMIN_VULKAN_MODULES` | Exactly `require` makes Vulkan refuse to start without the compiled shaders in `vulkan.modules` beside the executable, and refuse a shader they lack, as a packaged game always does. Otherwise such a shader is compiled during play and the log says so. No effect with GL. | Vulkan startup |
| `LUMIN_RHI_LOSE_AFTER` | Off if absent. A positive number makes the client treat its Vulkan device as lost after that many frames, to test the restart. No effect with GL. | Vulkan startup |

Numeric parsers accept numeric prefixes rather than requiring the entire value
to match. Presence is preserved by `Core::ReadEnvironment`: an empty value and
an absent variable differ where noted above. Updating the environment after a
cached read does not retune a running process.

High-resolution water is instead the supported `sim.water_high_res` configuration
flag, default on: explicit false selects Medium, with 8×8 cells per 16 m chunk (2 m cells); High uses
16×16 (1 m cells). It changes hashed water state and must match on every peer.
`GameSession` applies the chosen resolution at world creation/load; the underlying
solver also supports amortized grid resizing. See the [water limits](known-limitations.md).

### Ground traces

The simulation records grounded walking, combustion transitions and predator
catches of everybody, and every peer draws the same field. Each entry into a one-metre cell increases soil tint and
reduces grass density and height. Four crossings leave about a quarter of the
blades at a quarter of their height. Fire suppresses grass and darkens the soil
until 900 simulation ticks (30 seconds) after burnout. Regrowth restores any
underlying path or blood stain.

World authors can supply `worlds/atlas/ecotopes/<worldType>.json` with an
`old_roads` array of world-space ground positions in metres. For example,
`{"old_roads":[[12,8,-5],[13,8,-5]]}` seeds two fully worn cells. Missing
inputs leave the ground untouched. Each client draws these roads from its own
files, under the shared tracks. They never fade and never enter the simulation.

The renderer publishes up to 256 changed cells per frame, including seeds and
expirations. Bursts drain over subsequent frames. A 512 by 512 cache checks
world tile and ground height before applying each stamp. Distant cells sharing
a slot evict one another. Tracks and stains fade after 18,000 ticks (10 minutes).
The field is part of authority and saves, and holds at most 65,536 cells. Captures
and scenarios keep a field of their own client, which resets on world entry.

## Install and embed the runtime {#installed-runtime-sdk}

Build the standalone C++20 SDK with a compatible host toolchain. No game
checkout, dependency downloads or asset installation are required.

```sh
cmake -S tools/sdk -B build/sdk -DCMAKE_BUILD_TYPE=Release
cmake --build build/sdk --config Release --parallel 1
cmake --install build/sdk --config Release --prefix "$PWD/build/prefix" --component SDK
```

Point the consuming project's `CMAKE_PREFIX_PATH` at the installed prefix.
Select individual services in the host's CMake project.

```cmake
find_package(Luminumbra CONFIG REQUIRED COMPONENTS Runtime SimulationClock)
target_link_libraries(host PRIVATE Luminumbra::Runtime Luminumbra::SimulationClock)
```

| Imported target | Interface |
| --- | --- |
| `Luminumbra::ABI` | C plugin procedure tables and the inline C++ body feature helper |
| `Luminumbra::ModuleContracts` | C++20 declarations under `luminumbra/modules/` |
| `Luminumbra::Runtime` | Module lifecycle, phase scheduling, execution traces, configuration and authority registration, and the inline behavior helpers |
| `Luminumbra::SimulationClock` | Fixed ticks and the ordered queue in `luminumbra/core/OrderedEventBus.h` |
| `Luminumbra::Commands` | Typed local and tick-queued commands via `luminumbra/core/CommandRegistry.h` |
| `Luminumbra::Fields` | Optional integer grids in `luminumbra/core/FieldService.h` |

The standalone build enables all services by default. Set any of
`LUMINUMBRA_SDK_SIMULATION_CLOCK`, `LUMINUMBRA_SDK_COMMANDS` or
`LUMINUMBRA_SDK_FIELDS` to `OFF` when configuring the producer to omit that
service and its headers. Install into a fresh prefix when changing selections.
For just the two header targets, pass `-DLUMINUMBRA_SDK_RUNTIME=OFF`.
Use the C ABI for native plugins across toolchains.

The independent project in `test/sdk/runtime_hosts/` builds a headless command
host, an X11 window host and an in-memory surface host. The surface needs only
the runtime and clock. To build it without X11, commands or fields, point the
consumer at the relocated installation and disable the other samples.

```sh
cmake -S test/sdk/runtime_hosts -B build/hosts -DCMAKE_PREFIX_PATH="$PWD/build/prefix" \
  -DBUILD_HEADLESS_HOST=OFF -DBUILD_GRAPHICAL_HOST=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build build/hosts --config Release --target surface
```

On Linux, `python3 -I -B test/sdk/test_installed_sdk.py --hosts` builds the
headless and X11 hosts and uses `xvfb-run` for window creation and pixel readback.
Use `--surface` for the display-free check with commands and fields omitted.
Both checks relocate the SDK, delete the producer, build the selected hosts
and remove the installation before running each executable twice.

### Register configuration and authority

Link `Luminumbra::Runtime` and include `luminumbra/modules/ConfigRegistry.h`
and `luminumbra/modules/AuthorityContributor.h`. The host owns the schema,
resolved values, metadata format and required module identities.

Register keys with `Luminumbra::ConfigRegistry::RegisterKey` before their
parameters. Key positions range from 0 through 31 and parameter positions
from 0 through 63 across all owners. Each parameter names its owner by key
position. A collision returns false and retains the earlier registration.
Pass a `ConfigRegistry::ParamRange` to `RegisterParam` to declare inclusive
bounds and a unit. A value outside the bounds or NaN is refused, never clamped.
`FindParamRange` returns the declaration. Ranges and units stay out of the
canonical bytes and the hash.
`SerializeCanonical()` emits enabled hashed keys in position order, with
each key's parameters in position order. `ComputeSubHash()` returns an empty
string when no such keys are enabled. In the composed game,
`SystemConfig::CreateConfigRegistry()` supplies a snapshot with the generated
positions already occupied. Extending it leaves the session identity unchanged.

Use `Luminumbra::AuthorityContributorRegistry<Metadata>` with a host-owned
staging type. Register canonical state with `Register` or bind a metadata
adapter to its versioned module ID with `RegisterMetadata`. Keep contributors
alive through capture. Start the module graph before calling `WriteMetadata`
or `RestoreMetadata` with the format's required IDs. Both validate the whole
set before invoking adapters. Restore prepares every adapter before committing
any changes. The game retains its JSON projection and clock hash slot through
the persistence adapter. Additional composite state belongs in
`AuthorityRuntimeHashes::contributors`.

A game changes engine defaults through its own config file. After loading the
defaults, call `SystemConfig::ApplyGamePackage`: the file has the `systems.json`
shape, limited to `sim` and `render`, and changes only what it names. Unknown
names, wrong types and unreadable files are refused with the config unchanged.
Player settings stay in their own layer.

The composed client and server do this with `data/common/game/systems.json`,
through `GameSession::RegisterComposedGame`. An explicit
configuration, such as one frozen in a replay, is complete and skips the file.
A file that does not parse stops the boot. The file names no `enabled` flags,
so `"enabled": false` in `data/common/systems.json` still turns a system off.

Hosts take the same choices as fields. `EngineConfig` and `SessionPaths` have
an optional `game_config` file and a `structures_folder`. `SessionPaths` also
has a `species_folder`, because only a game session can run species. Inside the engine, call `GameSession::SetGamePackage` after
`ApplySystemConfig` and before a world is open. Leave them alone to run
without a game. `EngineState::config_hash` shows the resolved settings.

`LoadTerrainPreset` and `LoadTerrainPresetFromJson` accept
`WorldgenContentRoots`, the folders below the data root that hold the game's
structures and species. The folder names are part of the preset identity, so a
released game must keep them. The defaults are `common/structures` and
`common/creatures/species`.

### Host a headless game session {#sdk-session-host}

The full engine build adds `Luminumbra::SessionHost` and [EngineHost](@ref sdk-engine-host) to the SDK. From a configured
Release engine build, install the shared library, public header and default
simulation content together.

```sh
cmake --build build --config Release --target luminumbra_session_host luminumbra_engine_host --parallel 1
cmake --install build --config Release --prefix "$PWD/build/prefix" --component SDK
```

Set `CMAKE_PREFIX_PATH` to that prefix in the game project. Use a matching C++20
toolchain and runtime. On Windows, deploy the installed DLL beside the executable.

```cmake
find_package(Luminumbra CONFIG REQUIRED COMPONENTS SessionHost)
target_link_libraries(game PRIVATE Luminumbra::SessionHost)
enable_testing()
add_test(NAME GameSessionSmoke COMMAND game "${Luminumbra_SESSION_ROOT}")
```

Pass the content directory from `Luminumbra_SESSION_ROOT` and a writable save root
to the host. The latter contains `worlds/saves/<id>/`. Use a nonempty seed for
repeatable creation. The engine assigns a separate ID to each new world.

```cpp
#include <luminumbra/session/SessionHost.h>

bool RoundTrip(const std::filesystem::path& content_root, const std::filesystem::path& save_root) {
    using namespace luminumbra::session;
    const SessionPaths paths{content_root, save_root};
    WorldId id;
    std::string hash;
    {
        SessionHost game(paths, NewWorld{"Example", "1337"});
        id = game.world_id();
        game.tick();
        hash = game.world_hash();
        game.save();
    }
    SessionHost resumed(paths, id);
    return resumed.tick_count() == 1 && resumed.world_hash() == hash;
}
```

Each call to `tick()` runs one fixed simulation step. The host owns the ECS,
world and persistence services. It leaves rendering, player input and networking
to the game. Use it on one thread and save explicitly. Failed operations throw.
The independent project in `test/sdk/session_consumer/` exercises reload,
continuation and corrupt save refusal against a relocated installation.

### Host the engine without a game {#sdk-engine-host}

`Luminumbra::EngineHost` runs terrain, wind, weather and physics with no game
rules, window or save. Install it as for `SessionHost`. The package sets
`Luminumbra_ENGINE_ROOT` to a content root with one plain preset.

```cpp
#include <luminumbra/engine/EngineHost.h>

std::string WindAfterOneSecond(const std::filesystem::path& content_root) {
    luminumbra::engine::EngineConfig config;
    config.content_root = content_root;
    config.preset = content_root / "presets/plain.json";
    luminumbra::engine::EngineHost host(config);
    while (host.tick_count() < 60) host.tick();
    return host.state().wind_hash;
}
```

The host refuses content that needs game rules, such as species. It throws
`std::invalid_argument` for refused input. `InstalledSdkEngine` builds
`src/luminumbra_engine_host/HeadlessHost.cpp` from a relocated package and
compares its output with the program built in the engine tree.

### Register simulation services {#sdk-simulation-services}

The headless example in `test/sdk/runtime_hosts/headless.cpp` binds a machine
battery and service interval to fields of its own record. Include
`luminumbra/core/Behavior.h` for these header-only operations. A `Resource`
clamps each adjustment. A `Lifetime` advances to the first terminal tick and
leaves the transition to the host. Register scored actions with a fresh
`UtilityChoice` each evaluation. The highest finite score wins, with the
lowest nonnegative ID breaking ties. The default budget is 256 actions.
These bindings allocate no storage for instances. The host owns the records,
their serialization and the policies for scoring and transitions.

Use `OrderedEventBus::schedule_at` with an absolute tick or `schedule_after`
with a clock and a delay. During catch-up pass the executing tick instead
of the clock, which already points to the end of the frame. Drain once per
executed tick. Events run by tick, signed lane and then sequence. The returned
sequence can be cancelled until the due batch starts. A handler's publications
enter the next batch. A `subscribe_when` predicate runs at delivery and can
skip that handler. The default queue admits 16,384 records and 8 MiB of text.

At a completed tick boundary, save the clock alongside the queued records
and next sequence returned by `snapshot()`. Restore the queue with `restore()`
and bind the same handlers in the same order. Cancellation leaves a gap
in the sequence. The game's
regional session already stores the queue and cursor in `SPN1`. Hosts without
that persistence adapter must store the snapshot themselves.

Link `Luminumbra::Fields` only for hosts using grids. Register up to 16 numeric
channel IDs. An empty service allocates no cell buffers and steps zero cells.
Each grid holds up to 1,048,576 row-major 16-bit cells. Signed adjustments
saturate. Each step processes IDs in ascending order, applies integer decay
and performs up to 16 four-neighbour diffusion sweeps with sealed edges.
Diffusion uses one 32-bit scratch value per cell. Save the cells and host
configuration, excluding scratch. The game's sparse field projects each
active window into the same `FieldChannel` kernel.

### Check extraction compatibility {#sdk-extraction-fixtures}

Run `ExtractionCompatibility.*` in `world_open_refusal_test`. The fixtures
in `test/fixtures/extraction/` were captured with the game implementations
from `9cf3675ca7` before moving the queue, behavior and grid operations.
Both populated hosts run the same seed, one avatar, eight creatures and
six plants. Each tick must run the physics solver exactly once. The fixtures
pin stage order, boot bytes, authority and subsystem hashes. Each host
also replays the recording and reopens a save. The loaded and continued
checkpoints are independent baselines. For instance, the outer host does
not restore the fresh ecology roster. Authority revisions 18 and 21 cover
the outer and regional paths respectively. Both paths reject revision 14.

The preset test resolves each shipped and archived preset in both historical
and new-world modes. It includes omitted settings and canonical bytes for
the unversioned case and revisions 6 through 9. On a mismatch, inspect the
reported JSON changes against the intended compatibility decision. Refresh
only the affected fixture and rerun both hosts. The field fixture also pins
the canonical projection and `EFS1` record across a page seam.

For [edited terrain](#edited-terrain), `EditedTerrainContract` compares two
independent server processes. The `ExtractionCompatibility` material test
changes stone to soil while retaining the same geometry and requires distinct
terrain hashes after painting, saving, loading and continuing.

## Embed the common engine

The composed in-tree hosts also manage jobs and a game session. These interfaces
remain private to the source tree. Their ownership pattern is shown below.

```cpp
Luminumbra::JobSystem jobs;
jobs.startup();

{
    Luminumbra::world::GameSession session;
    session.SetJobSystem(&jobs);
    session.SetRootPath(runtime_root.string());

    if (!session.CreateWorld("Example", "1337", "default"))
        throw std::runtime_error("world creation failed");

    session.LoadWorldState();
    while (running)
        session.TickSimulation(frame_seconds);

    // This call quiesces streaming before it snapshots authoritative state.
    if (!session.SaveWorldState())
        throw std::runtime_error("world save failed");
} // Destroy the session before its worker pool.

jobs.shutdown();
```

For a load path, replace `CreateWorld(...)` and `LoadWorldState()` with
`LoadWorld(world_id)` followed by `LoadWorldState()`. A production host should
also configure required assets and feature tuning before world creation, as the
client and `Luminumbra::Server::ServerWorldRunner` do.

## Extending the engine

### Add an authoritative simulation system

1. Put state and logic in the common engine; keep presentation adapters in the
   client.
2. Define its position in `GameSession`'s fixed tick order.
3. Make entity/record iteration canonical and randomness seed-derived.
4. Define save/load and empty/disabled behavior.
5. Add a diagnostic sub-hash when the system owns persistent state.
6. Test deterministic replay, failure paths, and headless operation.

### Add a rendering pass

1. Declare graph reads, writes, and conditional behavior in
   `Luminumbra::Rendering::BuildLuminumbraFrameGraph()`.
2. Add the executor and keep resources behind the render/RHI boundary.
3. Add shader reflection/layout coverage.
4. Add structural render tests and a maintained visual observation when the
   result cannot be established from resource contracts alone.

### Add configuration or runtime content

1. Add configuration to the schema, assign simulation or render residency, and
   regenerate/check generated sources.
2. Add runtime files to the explicit runtime-data manifest.
3. Classify any publishable non-source asset in the public asset inventory and
   update third-party licensing when applicable.
4. Verify both client and headless behavior for optional content.

## Where to read next

- [v1-compatibility-charter.md](v1-compatibility-charter.md) for the 1.0
  compatibility charter covering saves, modding surfaces, native ABI, network
  protocol, release platforms, stability tiers, deprecations, and CLI/config
  contracts.
- [Public API compatibility checks](public-api-compatibility.md) for the SDK
  snapshot, native ABI layouts, mod manifests and Lua deprecation workflow.
- [Architecture](architecture.md) for dependency boundaries.
- [Development and testing](development.md) for builds and CI tiers.
- [Performance measurement](performance.md) for relative regression gates.
- [1.0 soak bar](v1-soak-bar.md) for multi-hour populated stability thresholds and owner playtest sign-off.
- [Visual regression](visual-regression.md) for capture evidence.
- [SHIELD SDF contract](shield/sdf-contract.md) for terrain invariants.
- [Support and crash reporting](support-and-crash-reporting.md) for the crash report flow, local diagnostic log bundle layout, privacy guarantees, and `1.x` support/EOL policy.
- [Security threat model](security-threat-model.md) for trust boundaries,
  untrusted input mitigations, fuzzing coverage, third-party SBOM policy, and
  crash-capture rules.

## Shipping defaults

All registered `sim.*` and `render.*` SystemConfig gates, including
`render.far_world_ladder`, are enabled in the compiled mask and
in the shipped configuration. `data/common/systems.json` states the engine's
gates; the game's own systems are tuned in `data/common/game/systems.json` and
keep their compiled gate. Missing or malformed enabled fields
retain defaults; an explicit boolean false clears its bit. Simulation tuning
selectors use the packaged tuning. `sim.erosion`, `render.moonlight` and
`render.tree_wind` are declared gates without runtime activation consumers;
turning them on does not add a new erosion pass, moon strength or wind system.
The config:v1 serializer is unchanged: the default sim sub-hash is now nonempty,
and an explicitly all-disabled sim configuration still has an empty sub-hash.
`sim.*` is hashed when enabled; `render.*` is excluded from this diagnostic sub-hash.
The separate effective session identity includes `render.circadian` amplitude
because simulation consumes it, plus session options and effective scheduler
settings. Presentation-only gates and `user.*` settings remain excluded. See the
[identity contract](development/system-config-identity.md).

Client and server apply the same GameSession resolver before Create/Load, including
active regions/absolute clock, High water, weather rain/events, stateful aether and
all simulation tuning. Finite hydrology is on, with existing rain scale 25 mm and
zero constant rain/evaporation rates. Explicit false water resolution selects
Medium; lower-level session setters can retain disabled compatibility workloads.
Diagnostic rosters and telemetry remain opt-in.

TCP Hello admission, the lockstep handshake and replay playback compare the same
`GameSession::PresetContentHash()` alongside the effective configuration identity.
The content hash binds the resolved preset and its biome/structure dependencies,
plus every immediate regular `data/common/creatures/species/*.json` file, including
inline `brain` and `genome_ranges` overrides (issue #338). Species apply even with
biomes and structures disabled. All dependencies use one manifest: sorted generic
UTF-8 logical paths with `/` separators and exact-byte FNV-1a-64 file hashes, folded
with the canonical preset JSON. Absolute runtime roots and clocks are excluded.
The loader captures the species registry from those same bytes and GameSession
adopts it on create/load; it never rereads species after computing the hash.
Malformed JSON warns and skips the entry while its bytes remain bound; present
unreadable files/directories refuse resolution without replacing a running world.
Directory-open, entry-status and iteration failures are reported by the registry
without escaping to client metadata callers; a failed scan adds no species. Logical
dependency names must be well-formed UTF-8, and an invalid species filename refuses
the scan before any reads. Resolver exceptions, including JSON serialization
failures, return diagnostics without publishing an identity or dependency snapshot;
failed create/load leaves the live world unchanged.

The foliage `SpeciesRegistry::LoadFromDirectory` appends valid templates in UTF-8
filename order and skips malformed names or JSON with diagnostics. It returns
the appended count; scan or file I/O failure returns zero and rolls back every
append from that attempt. The optional `io_failed` output is reset on entry and
set only for those failures, distinguishing them from a successful empty load.
The errors vector retains previous entries and appends new diagnostics. Callers
stop retrying after success to avoid duplicate appends. The interactive farming
cache retries I/O failures at five-second intervals using the existing frame
clock, logs only changed failure diagnostics and recovery, and caches successful
loads (including empty directories and valid neighbours of malformed JSON).

Hello v5 carries negotiated lockstep admission limits and the engine, replication
and mod-set identity. Legacy LREC1 streams use
version 3 and their elided diagnostic suffixes use version 4. Binding species does not
change those layouts. A species mismatch refuses TCP admission, lockstep handshake
and replay verification before simulation advances. Existing content-mismatch
diagnostics apply; lockstep and replay name
`preset/species` content. Older v0.3.0-era preset-only replay hashes mismatch when
species records are present, in either engine direction, following the existing
preset dependency compatibility rule. With no species directory, no new records
are added. Current-format saves store no session content identity and adopt the
loading installation's species content; the optional historical `presetIdentity`
check still checks frozen preset JSON only. Older world-format refusals and save
container versions are unchanged. See the full
[identity contract](development/system-config-identity.md).

Playback, vsync, TAAU, tier-1 froxel volumetrics, cave AO, scent decals and aether
material gain 1 are on. `--no-audio`, `--volumetric-quality 0`, `LUMIN_CAVE_AO=0`,
`LUMIN_SCENT_DECAL=0`, explicit config values and renderer setters remain available.
User overlays contain only `user.*` plus `settings_schema_version` (currently 2,
independent of world, save and protocol formats). Schema 1 keeps its graphics,
controls, audio and developer settings. Older profiles start with hybrid theme C
and reduced motion off. The next save records `user.video.theme_id` and
`user.video.reduced_motion`. Accessibility policies, UI scaling bounds,
colour-blind-safe palettes, subtitles/captions, localization catalogs, and
pseudo-locale verification are documented in
[accessibility-and-localization.md](accessibility-and-localization.md). Saved false vsync and saved
volumes win over defaults. `user.graphics` owns presentation settings: a
`base_preset`, its `preset_revision`, explicit `overrides` and optional detection
metadata. A file without a schema version migrates to Ultra plus its explicit
values, including `user.video.render_scale`. A malformed, unreadable or future
version file is reported as Recovery: defaults apply for the session and saves
are refused so the original file is never overwritten. Locations are
`%APPDATA%/Luminumbra/settings.json`, `$XDG_CONFIG_HOME/luminumbra/settings.json`,
or `$HOME/.config/luminumbra/settings.json`.

Settings → Graphics offers Low, Medium, High and Ultra, with Custom displayed when
overrides differ from the retained base. Reset overrides restores that base;
selecting a preset clears overrides. Controls show session-only CLI/environment
values and identify and disable those overridden controls. They never save those
temporary values. Graphics edits apply together on the render thread, invalidate
temporal history, and save after a 500 ms debounce. Save failures remain visible;
Save graphics retries, and leaving settings or exiting flushes pending changes.

Detect & Apply recollects the active GPU, logical CPU threads and available
dedicated VRAM, displays the recommendation, and applies it with overrides cleared.
`--detect-and-apply-graphics` performs the same explicit action at startup. Only
a first launch automatically selects and saves a recommendation. Existing and
migrated selections remain intact across GPU/driver changes. Recovery continues
to protect malformed or unsupported overlays from writes, including explicit saves.

New Low, Medium and High graphics selections use revision 3 with the approved
visual reductions below. Ultra retains revision 2, identical resolved values and
identical saved bytes.
Ultra retains the current grass density, High water and all existing rendering
features; presets leave active regions and the configured GNS transport unchanged.
Vsync and frame cap remain independent `user.video` choices, included in resolved
graphics and preserved by selection, reset and detection. Measurement runs retain
their temporary uncapped, vsync-off policy.

Existing saved revision-1 and revision-2 selections keep their immutable values
and overrides until the player selects a preset again. Reselecting Low, Medium or
High upgrades to revision 3 and clears overrides. Revision 3 reuses revision 1's
complete visual table; revision 2 retains Ultra visuals for every tier. The
following reductions are approved and applied to new revision-3 selections:

| Setting | Ultra / all revision-2 tiers | Revision-1/3 Low | Revision-1/3 Medium | Revision-1/3 High | Visual impact of reduction |
| --- | --- | --- | --- | --- | --- |
| Render scale | 1.0 | 0.67 | 0.80 | 1.0 | Softer scene at lower internal resolution |
| Grass density | 1.6 | 0.4 | 0.8 | 1.2 | Sparser grass |
| Grass fade start / end (m) | 48 / 92 | 24 / 48 | 32 / 64 | 40 / 80 | Grass fades closer to the camera |
| Far terrain wanted / outer clip (m) | 3000 / 3050 | 1500 / 1550 | 2250 / 2300 | 3000 / 3050 | Shorter distant terrain horizon |
| Shadow atlas resolution | 2048 | 1024 | 1536 | 2048 | Less detailed shadows |
| Volumetric quality | 1 | 0 | 0 | 1 | Froxel volumetrics disabled; analytic aerial remains |
| UI backdrop blur | Full | Off | Half | Full | Sharper backdrop behind menus |

All other preset values remain equal to Ultra. Native persistence, renderer and
settings UI regressions are registered; execution and visual qualification remain
pending.

Replication defaults to acknowledged deltas and radius-3 chunk AOI with a 16,000 mm
chunk edge. Millimeter AOI is an alternative: disable chunk AOI before selecting it.
Locomotion defaults use separation radius 2 m/strength 0.6, flock radius 12 m,
cohesion 0.5 and alignment 0.4. Server autosaves default to every 9000 ticks:
five minutes at the canonical 30 Hz clock, to avoid saving every second during
normal play. Smoke fixtures explicitly use 30 ticks to exercise saves at ticks
30/60/90; explicit zero suppresses autosaves, including recorder fixtures.

## Terrain presets and headless qualification

Revisions 7 through 9 turn on omitted island masks, surface breaks, biomes,
biome relief, cliffs, rivers, lakes, structures and hydraulic/thermal erosion.
A missing table field resolves to the historical `common/biomes.json`. Shipping
presets explicitly use `common/atlas_biomes.json`. Empty string disables biomes.
An absent table file warns and selects legacy classification. A malformed file
fails admission. Revision 6 and unversioned presets retain their historical
defaults. Explicit switches take precedence.

### Biome borders

Set `"blend_width_m": 16` alongside `biomes` in a biome table for an eight-metre
transition on each side of a border. The value must be finite and nonnegative.
Omitting it or setting it to zero preserves the original table hash, surface
classification and scatter placement. The shipped presets use
`atlas_biomes.json`, which sets 16; `biomes.json` keeps the default for older presets.
A positive width changes the terrain cache key.

The first matching row still determines the biome ID, wildlife and reverb.
For blended surfaces and vegetation, the sampler estimates distance in metres
by dividing the climate margin by the local rate of change, measured with
one-metre X and Z probes. It considers entry into higher-priority rows and
exit from the winning row. The nearest different match gains weight linearly
from zero at the edge of the band to half at the border. Unmatched columns
keep their legacy material. A seeded draw per signed metre column selects
one palette for all depths and mesh resolutions.

Ground cover interpolates the climate and its rates from shared four-metre
samples at each candidate position. The same weights interpolate vegetation
density and determine which row supplies the ordered scatter keys. Each key
maps through `data/common/atlas_content.json` to a scatter part, which selects
the cover profile by part ID. Keep the ordered part lists in the scatter set
consistent with these bindings. Both rows share one candidate budget and
the same ground, spawn clearance and landmark checks.

### Local climate and sound

Each row in the biome table (`docs/schemas/biome-table.v1.schema.json`) can include
an optional `environment` object alongside `climate` and `surface`. The climate
ranges select the row. The environment changes how the camera and listener
experience the current weather. This example gives a sheltered basin a cooler
daylight colour and a stronger rain response.

```json
{
  "wetness_bias": 0.15,
  "wind_strength": 0.65,
  "gust_scale": 0.8,
  "weather_weights": {"rain": 1.2, "fog": 1.5},
  "day_tint": [0.88, 0.96, 1.0],
  "night_tint": [0.9, 1.0, 1.1],
  "ambient_sounds": ["basin_frogs", "reed_rustle"]
}
```

All multipliers accept 0 to 2 and default to 1.

- `wetness_bias` accepts −1 to 1 and defaults to 0. It adds to surface film,
  pore moisture and cloud coverage. Results stay in [0, 1].
- `wind_strength` scales wind for foliage, particles, cloud drift and audio.
  A second multiplier varies from 1 in calm air to `gust_scale` at full storm strength.
- `weather_weights` scales precipitation, storm intensity, fog and cloud coverage
  for the current category. Keys are `clear`, `overcast`, `rain`, `snow` and `fog`.
  The simulation schedule stays unchanged.
- `day_tint` and `night_tint` are RGB multipliers. The sky daylight factor
  interpolates between the colours for the dome, sunlight and ambient light.
- `ambient_sounds` adds up to eight unique sound bank event IDs as looping layers
  over the global soundscape. It defaults to an empty list. Supply the example
  IDs in your bank or substitute existing events. Missing events stay silent.

Numeric values and loop gains follow the same `blend_width_m` as vegetation.
A sound present on both sides keeps one voice at full gain. Leaving the band
stops sounds exclusive to the other side. Unmatched columns use global settings.
The table hash includes effective environment values and sorted sound IDs.
Omitted and explicitly neutral environments preserve the original table hash.
The preset dependency manifest still tracks the exact file bytes.

### Compatibility

Schema 9 gates sampling revisions 3 and 4. Creation selects 3 for an omitted selector.
Atlas default explicitly selects 4 to preserve two metres of rock between the
carved opening and cave noise. Saved revision 3 retains its original cave field.
Saved historical omission still means 1 with canonical schema 7. Explicit 2 keeps
schema 8, complete activation and material sampling, and the historical erosion
substrate. Both earlier algorithms keep their old noise, material thresholds,
dependency paths and cache keys. Never repoint the old biome file. Embedded saves
retain their resolved choices. The revision-6 fallback and refusal rules above
still apply. For example, the frozen cave-dense checksum is `e70158a4777ee36b`
and the shipping checksum is `dd8b34e77fc8ee3d`. The new file has SHA-256
`23b28d23e30b9aa20d9dca488ec08a1b2f628c0a8b7d592c802cb234e11cf798`.
External qualification fixtures must select the intended revision explicitly.

Revision 3 softens island shores, attenuates high amplitude at high frequency,
and bakes erosion against the complete analytic surface. Climate changes
landforms continuously. Cold uplands accentuate ridges, dry ground suppresses
small detail and wet eroded lowlands settle into basins. Humidity breaks river
courses at dry divides. Lakes stop lowering their water plane at sea level.
The river band starts with a single bed at the valley fold. Moving its lower
edge inward grows a second bank. Funnels are wide at the surface and even zero
rounding can open a shaft. Sea level is 0 m. Dry lowlands use their own palettes.

The atlas uses first matching row in file order. Climate intervals are increasing
pairs in −1…1. Omitted dimensions cover the entire input. Alpine, desert,
wetland and tundra come first, followed by badlands, highlands, woodland,
strand and the plains fallback. Continentalness, erosion, peaks/valleys,
temperature and humidity select the palette, vegetation and reverb. Continuous
weights control height across row boundaries. Flat Lands keeps gentle relief,
a dry surface and structures, with climate palettes enabled and relief shaping
by biome disabled. Cave Dense retains its 0.54 threshold, 0.55 break density
and 52 m maximum radius.

### Landmark start

A preset can ask that the player begins where a great landmark is in sight:

```json
"generation_params": { "start": { "landmark_in_sight": true } }
```

Without the block (or with `landmark_in_sight` false) the start is the ring search of
`TerrainSpawn`, bit for bit. The block is not terrain identity: it does not change any
height, the content hash of a preset without it, or a saved world's recorded start.
Optional keys: `min_relief_m` (default 100; the summit stands this far above the start),
`min_walk_s` and `max_walk_s` (default 300 and 600; the walk to the landmark at the
body step's walking speed), `search_radius_m` (default 1024) and `max_candidates`
(default 64, at most 256).

At world creation the search tries candidates on a 64 m lattice outward from the origin.
A candidate must pass `ViableSpawn`, stand on walkable ground that carries the player a
kilometre away, and have a summit in line of sight whose walk falls in the time window.
The first candidate that meets all of it is the start. If the cap ends the search first,
the best-scoring candidate is the start and `StartChoice::met` is false; world creation
never fails because of it. The sight and walking rules are `world/LandmarkSight.h`, the
same code `mountain_probe` measures with. The result is a pure function of seed and
settings. Every reader of the start (`TerrainSpawn`) reaches the same value through
`World::ChooseStart`, computed once per world.

Ranking when no candidate meets every rule: a start that is not trapped (room to walk
at least `kStartReachM` from it) always outranks a trapped one, whatever else it scores;
between two trapped starts the one with more room wins. When the window holds no dry
ground at all the start is the legacy ring-search position and `StartChoice::trapped`
says whether it is closed in. The search also stops after `kStartMaxWalkedCells` cells
walked in total, so the worst legal setting (long walk, wide radius, 256 candidates)
costs a bounded amount; that stop sets `capped` like the candidate cap does.

A saved world keeps its start. At creation the search result is recorded as the world's
spawn point; at open, and when a continuation of an owner's world is admitted, the saved
spawn point is placed in the world's start memo (`SHIELD_WorldSystem::RecordStart`), so
the site rules that clear a circle around the start read the saved value and never the
current search. Retuning the search rules affects new worlds only. Worlds that predate
the recorded spawn point recompute their start.

The loader refuses a `max_candidates` that is not a whole number, and warns when the
block cannot apply: no `landmark_in_sight` key, or a `surface_sampling_revision` below 3
(the rule needs the climate terrain revision).

### Settings contract

`src/luminumbra_common/world/TerrainSettings.h` supplies inclusive loader bounds
and response expectations. The advanced UI may expose narrower ranges.
Names below are relative to `generation_params`. The first six rows belong to
`knob_layer.knobs`. Move a knob through `ApplyKnobLayer` or `WriteKnobLayer`.
A value of 0.5 preserves the authored control, including omitted fields.
Advanced overrides win. The form sends only raw edits since seeding. A saved
preset reuses its original baseline, so reopening cannot compound a response.
Malformed UI knobs warn and finite outliers clamp with a warning. The engine
rejects invalid direct vectors. A saved vector, baseline and override list describe
the resolved raw controls for editing. Loading generation parameters never
applies that vector a second time. Name, description and realism exemption
are metadata. Schema selects compatibility and defaults.

Switches gate their respective numeric fields. Erosion needs passes and a
nonzero offset budget. Relief needs a biome table. Entrances require caves
and surface breaks. A disabled cave field may use frequency zero. Each spline
has 2–128 finite pairs, strictly increasing inputs in −1…1 after conversion to
float, and outputs in the listed range. The river minimum must be strictly
below its maximum. The feature radius must be smaller than the cell pitch.
Other out-of-range inputs fail before a content identity is issued.

The sweep varies one control over low, middle and high values, or both choices
for a switch. It pools the three fixed seeds. Feature-specific fixtures keep
dependent gates open and avoid saturation. Up and Down require ordered means
within 0.00001 and a net change greater than 0.00001. Distribution requires
a change in the sampled field at every step, with absolute differences summing
to at least 0.00001. A field can move geographically with unchanged total area.
Non-finite samples fail.

| Metric | Measurement |
| --- | --- |
| Height | Surface elevation in metres |
| Spread | Mean square height with zero offset and isolated relief |
| Detail | Absolute one-metre second difference |
| Mask | Island weight |
| Erosion | Absolute displacement from the analytic surface |
| Climate | Biome ID field |
| Water | Water depth above the bed, zero on dry land |
| River | Share of points with river influence |
| Air, Cave | Air fraction and positive density 40 m below the surface |
| Opening | Signed density at three depths below accepted mouths |
| Radius, Sites | Mean break radius and accepted break count in a fixed area |
| Structures | Number of scheduled structure sites |
| Revision | Classified vertex material field |

| Control | Kind | Range | Metric | Response |
| --- | --- | --- | --- | --- |
| `mountainousness` | Real | 0…1 | Height | Up |
| `ruggedness` | Real | 0…1 | Detail | Up |
| `wetness` | Real | 0…1 | Water | Up |
| `erosion` | Real | 0…1 | Erosion | Up |
| `climate` | Real | 0…1 | Climate | Distribution |
| `feature_density` | Real | 0…1 | Sites | Up |
| `terrain.surface_sampling_revision` | Integer | 1…4 | Revision | Distribution |
| `terrain.base_frequency` | Real | 0.0001…0.05 | Height | Distribution |
| `terrain.base_amplitude` | Real | 0…200 | Spread | Up |
| `terrain.octaves` | Integer | 1…8 | Detail | Up |
| `terrain.persistence` | Real | 0…1 | Detail | Up |
| `terrain.lacunarity` | Real | 1…3 | Detail | Up |
| `terrain.height_offset` | Real | -128…256 | Height | Up |
| `terrain.island_mask_enabled` | Flag | false / true | Mask | Distribution |
| `terrain.island_mask_frequency` | Real | 0.0001…0.02 | Mask | Distribution |
| `terrain.shaping.continentalness_frequency` | Real | 0.0001…0.02 | Height | Distribution |
| `terrain.shaping.erosion_frequency` | Real | 0.0001…0.02 | Height | Distribution |
| `terrain.shaping.peaks_frequency` | Real | 0.0001…0.02 | Height | Distribution |
| `terrain.shaping.peaks_amplitude` | Real | 0…150 | Height | Up |
| `terrain.shaping.domain_warp_amplitude` | Real | 0…60 | Height | Distribution |
| `terrain.shaping.domain_warp_frequency` | Real | 0.0001…0.02 | Height | Distribution |
| `terrain.shaping.ridge_amplitude` | Real | 0…400 | Height | Up |
| `terrain.shaping.ridge_frequency` | Real | 0.0001…0.01 | Height | Distribution |
| `terrain.shaping.ridge_width` | Real | 0.05…1 | Height | Up |
| `terrain.shaping.ridge_variation` | Real | 0…1 | Height | Down |
| `terrain.shaping.gorge_depth` | Real | 0…200 | Height | Down |
| `terrain.shaping.gorge_frequency` | Real | 0.0001…0.01 | Height | Distribution |
| `terrain.shaping.gorge_width` | Real | 0.05…1 | Height | Down |
| `terrain.shaping.gorge_variation` | Real | 0…1 | Height | Up |
| `terrain.shaping.crease_onset` | Real | -1…1 | Height | Distribution |
| `terrain.shaping.continental_spline` | Spline | -200…200 | Height | Up |
| `terrain.shaping.erosion_spline` | Spline | 0…2 | Spread | Up |
| `terrain.shaping.peaks_spline` | Spline | 0…1 | Height | Up |
| `terrain.shaping.crown_height_m` | Real | 0…120 | Height | Up |
| `terrain.shaping.crown_start` | Real | 0…0.95 | Height | Down |
| `terrain.shaping.crown_frequency` | Real | 0.0005…0.05 | Height | Distribution |
| `terrain.shaping.crown_sharpness` | Integer | 1…4 | Height | Down |
| `terrain.hydro.enabled` | Flag | false / true | Erosion | Up |
| `terrain.hydro.iterations` | Integer | 0…32 | Erosion | Up |
| `terrain.hydro.cell_size_m` | Real | 2…32 | Height | Distribution |
| `terrain.hydro.talus_height` | Real | 0…16 | Erosion | Down |
| `terrain.hydro.thermal_rate` | Real | 0…1 | Erosion | Up |
| `terrain.hydro.rain_per_sweep` | Real | 0…0.1 | Height | Distribution |
| `terrain.hydro.solubility` | Real | 0…1 | Height | Distribution |
| `terrain.hydro.deposition` | Real | 0…1 | Height | Distribution |
| `terrain.hydro.evaporation` | Real | 0…1 | Height | Distribution |
| `terrain.hydro.sediment_capacity` | Real | 0…1 | Height | Distribution |
| `terrain.hydro.max_offset` | Real | 0…32 | Erosion | Up |
| `biomes.table` | Table | empty / data path | Climate | Distribution |
| `biomes.culture_table` | Table | empty / data path | Culture | Up |
| `biomes.temperature_frequency` | Real | 0.0001…0.02 | Climate | Distribution |
| `biomes.humidity_frequency` | Real | 0.0001…0.02 | Climate | Distribution |
| `biomes.relief_enabled` | Flag | false / true | Height | Distribution |
| `biomes.relief_strength` | Real | 0…1 | Height | Distribution |
| `features.caves_enabled` | Flag | false / true | Air | Up |
| `features.cave_frequency` | Real | 0.001…0.1 | Cave | Distribution |
| `features.cave_threshold` | Real | 0…1 | Air | Down |
| `features.cave_carve_value` | Real | 0.01…16 | Cave | Up |
| `features.spaghetti_frequency` | Real | 0.001…0.1 | Cave | Distribution |
| `features.spaghetti_thickness` | Real | 0.0001…0.5 | Air | Up |
| `features.worley_frequency` | Real | 0.001…0.1 | Cave | Distribution |
| `features.worley_threshold` | Real | 0…1 | Air | Up |
| `features.rivers_enabled` | Flag | false / true | River | Up |
| `features.river_frequency` | Real | 0.0001…0.01 | River | Distribution |
| `features.river_depth` | Real | 0…20 | Water | Up |
| `features.river_pv_min` | Real | -1…1 | River | Down |
| `features.river_pv_max` | Real | -1…1 | River | Up |
| `features.river_max_carve` | Real | 0…60 | Height | Down |
| `features.river_terrace_step_m` | Real | 0…40 | Height | Distribution |
| `features.river_terrace_min_influence` | Real | 0…0.9 | Height | Distribution |
| `features.river_terrace_riser` | Real | 0.05…0.6 | Height | Distribution |
| `features.lakes_enabled` | Flag | false / true | Water | Up |
| `features.lake_frequency` | Real | 0.0001…0.01 | Water | Distribution |
| `features.lake_threshold` | Real | -1…1 | Water | Down |
| `features.lake_depth` | Real | 0…20 | Height | Down |
| `features.lake_max_carve` | Real | 0…60 | Height | Down |
| `features.lake_bank_offset` | Real | 0…32 | Water | Down |
| `features.cliffs_enabled` | Flag | false / true | Height | Distribution |
| `features.cliff_frequency` | Real | 0.0001…0.01 | Height | Distribution |
| `features.cliff_threshold` | Real | -1…1 | Height | Distribution |
| `features.cliff_step` | Real | 1…32 | Height | Distribution |
| `features.structures_enabled` | Flag | false / true | Structures | Up |
| `features.surface_breaks_enabled` | Flag | false / true | Sites | Up |
| `features.surface_break_density` | Real | 0…1 | Sites | Up |
| `features.feature_cell_size` | Real | 16…512 | Sites | Down |
| `features.max_feature_radius` | Real | 3…60 | Radius | Up |
| `features.carve_smoothness` | Real | 0…8 | Opening | Up |
| `features.entrance_min_cap` | Real | 0…18 | Opening | Down |

### Probe, goldens and limits

From a configured test build, substitute its directory for `build/wg`.

```sh
cmake --build build/wg -j4 --target terrain_report terrain_contract_test
build/wg/bin/terrain_report build/wg/report.json worlds/atlas/presets build/wg/maps
ctest --test-dir build/wg -R '^Terrain(Settings|SettingsCompleteness|Playability|Determinism)$' --output-on-failure
```

Only the output filename is required. Supplying a preset directory and map
directory writes one PNG per preset and seed. Left to right, the panels show
height with blue water, slope from green to red, and biome colours. The JSON
includes the resolved dependency hash, native terrain identity, digest,
spawn coordinates, regional statistics and statistics by biome.

The seeds are 424242, 8675309 and 1337. The 97×97 grid spans −384…384 m
on each horizontal axis at 8 m spacing. Slope uses the larger absolute drop
on each axis across the two neighbouring 1 m faces. The arctangent of the
gradient magnitude gives degrees. Reported p50, p90 and p99 use sorted samples
at floor((n−1) × percentile). Steep means above Jolt's 50° player limit shared
through `TerrainCollision.h`. Jaggedness is p95 of the greater absolute
residual from the mean of opposite neighbours on each axis, in metres.
Boundary sharpness is p95 absolute rise/run across adjacent differing IDs.
These are sampled surface guards. Small openings and individual collision
triangles can fall between grid points.

Land is strictly above generated water. Connectivity is the largest four-way
connected component of dry walkable samples divided by all land. Spawn uses
a separate 5×5 metre-spaced footprint with walkable gradients, more than 0.25 m
water clearance and solid density half a metre below the surface. Creation
searches square rings at 16 m intervals around (8, 8) through 1024 m per axis
and refuses creation if none works. Historical selectors keep their anchors.

Every preset and seed requires viable spawn, at least eight biome IDs and
at most 30% of total samples in any one biome. Every declared row must be
reached across the atlas. On Default, averaging the three seeds, highlands
must be over 2 m higher than wetlands and wetlands must have over five
percentage points more water than deserts. Woodland and desert cover densities
must differ by over 0.5, with distinct top materials. These checks catch
climate labels that have lost their physical or visual differences.

Limits below apply to each run. Mainland floors
leave at least nine tenths of land in one travel network. Archipelago keeps
open sea and separate islands. Higher allowances for mountainous and cave
terrain preserve steep local features while limiting metre-scale noise.

| Preset | Max steep | Max jaggedness (m) | Min connected | Land | Max boundary |
| --- | ---: | ---: | ---: | ---: | ---: |
| Default | 2% | 0.23 | 90% | 80–98% | 0.50 |
| Temperate Forest | 2% | 0.20 | 90% | 80–98% | 0.50 |
| Flat Lands | 0.1% | 0.05 | 99% | 100% | 0.20 |
| Archipelago | 2% | 0.18 | 30% | 10–30% | 0.50 |
| Caverns and Cave Dense | 4% | 0.23 | 90% | 80–98% | 0.65 |
| Mountains and Amplified | 6% | 0.32 | 90% | 80–98% | 0.65 |
| Mountains Band Limited | 5% | 0.27 | 90% | 80–98% | 0.65 |

The biome connectivity denominator is that biome's dry area. Mainland
numerators count its members in the region's largest component. On islands,
at least 10% of each biome's dry area must belong to one walkable component
containing that biome. An entirely submerged biome has no dry connectivity
requirement. Steepness and roughness cover all samples, including the bed.

| Biome | Max steep | Max jaggedness (m) | Min mainland connected |
| --- | ---: | ---: | ---: |
| Alpine | 16% | 0.45 | 80% |
| Highlands | 22% | 0.55 | 75% |
| Badlands | 10% | 0.50 | 85% |
| Woodland | 8% | 0.45 | 85% |
| Desert, plains, strand, tundra and wetland | 6% | 0.33 | 85% |

The 64-bit FNV-1a digest mixes exact float bits and integer IDs in fixed
little-endian slots. Eight chunks include a contiguous square straddling the
origin, underground and distant samples. The digest covers heightmaps, SDF,
material bytes, point heights, biomes, water levels, surface materials,
structure site seeds and assembled voxel hashes. Tests repeat fresh generators
in forward and reverse order, then reverse with four workers. Slots always
fold in coordinate order.

After an intentional algorithm change, review the report, revision choice,
historical digest, bounds and images first. Regenerate **only** the shipping
digest file with this explicit command, inspect the diff and rerun the tests.
CI never updates these pins.

```sh
python3 -B tools/worldgen_goldens.py build/wg/report.json
```

## Release-candidate and 1.0 milestone gate

The 1.0 milestone gate, owner-exception waiver schema, release-candidate cadence
and blocker rules, deterministic release-notes generator, and patch-release
dry-run procedure are documented in
[1.0 release-candidate process and milestone gate](v1-release-candidate-process.md)
and enforced by `tools/release/v1_milestone_gate.py`.
