# Creature entity save format

Authority rules revision 17 activated this codec for kinematic creatures
admitted to an active-region session through `GameSession::AdmitCreature`.
The ledger assigns each creature a shared persistent ID. The session updates
ownership before eviction and at tick publication, including births and the
last departure from a region. Only current occupants set the population bit.
Legacy runtime-only creatures still protect their live location. The persistent
roster must cover all creatures in a participating session.

## Distant policy {#distant-creature-policy}

With active regions enabled, revision 18 resolves the optional
`data/common/sim/distant_policy.json` once per world preparation.
A minimal example admitting one species follows.

```json
{
  "schema": "luminumbra.distant_policy.v1",
  "creature_species": {
    "grovestrider": {
      "coarse_need_rate_ppm": 0,
      "coarse_travel_m_per_cadence": 0,
      "promote_distance_m": 512,
      "lifespan_cadences": 0,
      "reproduce_cadences": 0
    }
  },
  "population": {
    "max_creatures": 256,
    "max_per_species": 128,
    "max_per_region": 32
  }
}
```

Every field is required. Numeric fields are unsigned integers. The five
species fields above have inclusive maxima of 1,000,000, 512, 65,535,
4,294,967,295 and 4,294,967,295 respectively. Zero disables the corresponding
rate or interval. The total cap is 1 to 16,384. Each other cap is 1 to the
total cap. The allowlist may be empty. A missing document selects the
example's species rules for every captured species and sets all caps to
16,384. An empty inventory admits no species. The coarse kernel uses this
table for admitted creatures. Loading a policy creates no creatures.

An optional `plant_species` object maps up to 256 names to overrides such as
`{"wheat":{"max_cadence_shift":1,"resume_cap_ticks":2}}`. Both fields are
required unsigned integers. The shift is 1 through 8 and the resume cap is
0 through 36,000 ticks. Entries use the foliage species ID and contribute
to the policy identity. Unlisted plants follow the owner window. A listed
plant in a Reduced region uses the smaller of the owner and species shifts
with the owner's phase for that shift. Its early tick leaves the page
schedule unchanged. On thaw the elapsed interval is limited by the owner
resume window, the plant stamp and the species cap. A zero cap acknowledges
the resume and advances the stamp without growth or nutrient uptake.

The loader refuses unknown keys, unknown creature species, duplicate keys and
colliding species IDs. Each document is bounded to 1 MiB. At most 256
species definitions and 16 MiB of species bytes are admitted. Lookup and
admission use the same immutable table in `src/luminumbra_common/ai/DistantPolicy.h`.
An authored policy binds at creation. Compiled defaults bind when the first
persistent creature joins. The identity survives the last departure.

The regional ledger uses ARL1 envelope version 4 for a bound world. Its
required type 3 extension holds 48 lowercase hexadecimal bytes, in order
the checksums of canonical schema and rules, species manifest and population
limits. This identity contributes to the authority hash and must match on
restore. Existing unbound v1 to v3 ledgers admit a legacy roster only after
validation. The next save carries its binding. The ledger size limit and
the creature snapshot schema stay unchanged.

## Regional wildlife activation

To populate wildlife from game data, add `"founders": ["grovestrider", "grovestrider"]`
inside the example's `population` object. The optional list contains up to 32
allowlisted names in spawn order. Repeats request multiple animals. The list must
fit the limits of an empty world. An empty list enables notifications alone.
Omitting the key preserves manual admission, existing policy bytes and legacy
client dressing. Changing the list changes the population part of content identity.

The shipped `data/common/sim/distant_policy.json` founds all ten species. Each
512 m region offers 21 slots and habitat leaves at most 4 to 13 of them, so animals stay
sparse. Coarse aging and breeding are off. A world binds the policy, the founder
list and the species files when it is created or first opened with them. It
refuses to open after any of them changes, so treat them as frozen per release.

On each fixed tick, the scheduler selects up to eight Active regions in signed
X then Z order. A visit, edit or pin qualifies a region. Weather and energy
ownership alone leave it untouched. Remaining eligible regions wait for another
tick. The game samples each slot from the world seed, region key and population
RNG domain at tick zero. Each slot consumes three indexed draws for horizontal
position and sex. Terrain height, water level and species habitat use world
generation data independent of streaming. Slots outside the habitat, under water
or beyond live roster limits stay empty. A completed decision remains final even when every slot was empty.

Founders share the persistent allocator and enter the ordinary coarse projection
before proximity selection. Their creation stamp defers movement and metabolism
until a later due tick. Each admission charges one entity update to the region.
The client dresses Full animals with the ambient rig and leaves controller creation
and retirement to the simulation.

The ordered bus delivers `region.activated` on lane -1 with payload `x,z,first`
for the first decision and `x,z,wake` on direct thaw or reactivation after eviction.
The event tick is the tick of admission to the bus. The existing pending-event
codec saves undelivered events and their sequence cursor. Loading alone emits
nothing. Subscribers can observe a committed decision and must leave spawning to
the game. Failed enqueue rolls back that region's founders, cursor and decision.

ARL1 version 4 adds optional type 8 after the content binding. Its value is a
little-endian u32 count followed by strictly ascending rows of i32 X, i32 Z and
a one-byte pending-wake flag (0 or 1). History is bounded by the ledger's region
count limit and shares its byte ceiling. Rows survive eviction and extinction.
The same value follows `|population:v1:` in canonical ledger bytes. Absent
history contributes no bytes. The creature codec and rules revision stay unchanged.

## Wildlife bounds

An optional `bounds` object in `population` keeps wild animals in their habitat
and spread out. All six fields are required:

```json
"bounds": {
  "player_distance_m": 12,
  "predator_distance_m": 64,
  "animals_per_square": 6,
  "predators_per_square": 1,
  "active_near_player": 24,
  "generalists": []
}
```

- No founder is placed closer to a player than `player_distance_m`, and no
  predator closer than `predator_distance_m`. The largest distance is 256 m.
- `animals_per_square` and `predators_per_square` limit the living animals in
  each square of a fixed 64 m grid. Founding, births, distant travel and nearby
  movement all obey the limits. Founders obey them in every 64 m window of
  their region.
- At most `active_near_player` animals within 96 m of a player are simulated in
  full. Animals that are already active keep their place, then the nearest ones
  go first. The others stay in the distant simulation.
- A species that names no biome can only be founded if `generalists` lists it.
- An animal does not wander out of its biomes. Fleeing and walking to water may
  lead it out, and it may always walk back in.
- A founder needs dry ground with a walkable way through. Up to eight places
  are drawn for a founder that finds its place crowded or blocked.

A policy without `bounds` keeps its bytes, its identity and the earlier rules.
Nocturnal species are founded at any hour and sleep by day. Sounds and drawn
wildlife outside the simulation do not count towards the limits.

## Drinking

In a world with active regions, thirsty animals find generated water as well as
placed water holes. The nearest shore is looked up on a fixed grid from the
terrain alone, so the answer does not depend on loaded chunks or on earlier
lookups.

## Creature snapshot

Enabled sessions store complete creature authority in
`chunks/region/creature-entities.json`. This member joins the existing snapshot
index and undo journal; it introduces no chunk, network or replay layout change.
The root has exactly `schema` and `entities`. The schema is
`luminumbra.creature_entities.v1`. Each entity has exactly `id` and `components`.
Records ascend by shared PersistentId. Components form a name-sorted object;
each value has exactly `version` (integer 1) and `data` (an object).

Writers use compact UTF-8 JSON followed by one newline. Readers reject duplicate
keys, unknown keys, unknown components, future schema/component versions, wrong
scalar kinds, narrowing, missing required fields and unordered/duplicate IDs.
They accept insignificant JSON whitespace. Limits are 16,384 records, a legacy
base of 64 MiB including the trailing newline, 1,024 UTF-8 bytes per string,
256 elements per vector, 256 keys per object (the same collection budget), and
nesting depth 32.
For `R` records and `C` present compact Controller member bytes, reading,
canonical validation and writing use the same byte bound:
`67,108,864 + min(C, R × 63)`. Each present member earns only its compact bytes,
including its key and separating comma, capped individually at 63. The largest
stamp is `,"Controller":{"data":{"physics_controlled":false},"version":1}`;
`true` occupies 62 bytes, an empty legacy `data` object occupies 37, and an absent
block earns zero. Whitespace earns no allowance. An unstamped legacy document
therefore retains the exact 64 MiB guard. Before Controller presence is known,
file reads and SAX input use only the absolute allocation ceiling:
`67,108,864 + 16,384 × 63 = 68,141,056` bytes. The parser counts present compact
Controller bytes and applies the document-specific bound after parsing.

The original SAX node budget remains 4,194,304 values, containers and keys.
For `N` present Controller nodes the bound is
`4,194,304 + min(N, R × 8)`, with at most eight credited nodes per present member:
the Controller key, its object, the data key/object, the physics_controlled
key/boolean and the version key/integer. An empty legacy data object earns six
nodes; an absent block earns zero. The absolute stamped ceiling is therefore
`4,194,304 + 16,384 × 8 = 4,325,376` nodes. Controller nodes are counted during
SAX parsing; excess nodes in other payloads do not earn credit. The SAX decoder
checks node and collection budgets before insertion; oversized collections are
never fully materialized. Writers apply the same budgets before emitting bytes.
Loading also checks the adopted, stamped snapshot against these writer budgets
before publishing it, so every accepted legacy snapshot can be stamped and saved.
Numeric strings and fractional integer encodings are refused. Booleans are JSON booleans, except existing u8 flags, which retain
integer 0/1 (nocturnal retains its full u8 nonzero phenotype). Counters retain
their declared unsigned width; signed coordinates and indexes retain their
declared signed width.

Every f32 field uses the JSON key `<field>_bits` and a u32 IEEE-754 bit pattern.
Planner f64 values use u64 bit patterns. No object memory, padding, numeric float
conversion or runtime EnTT identity is serialized. Finite values, including
negative zero and subnormals, retain their exact bits. Non-finite values refuse.
Normalized pressures, activity, alarm, proximity, vigilance, awareness and biomass
are in [0,1]; FOV cosines are in [-1,1]. Speeds, ranges, durations, gains and rates
with nonnegative contracts refuse negative values. A scent sense sign is -1 or +1.
Action IDs are 0 through 6. Decay ticks do not exceed duration, nutrient release
is at most 1,000, and combustion fuel/moisture are at most 1,000 with burn state
0 through 2. Awareness states are 0 through 4; stimulus channels are 0 through 5.
Emitter radius is an integer in [0,31], bounding a gather to at most 3,969
cells. A u32 rate shifted by 32 or more is zero, so 31 is the last useful
Chebyshev ring under the existing falloff rule. Larger radii refuse even for
zero-rate emitters.
Plan/path indexes may equal vector length to denote completion. A planner ranking
index is -1 or identifies an existing candidate.

Required components are `Transform`, `Creature`, `Region` and `Coarse`.
Writers also stamp `Controller`; older v1 documents without that block or its
`physics_controlled` field adopt `false` (no controller participation), including
when velocity state is present. This legacy form is normalized before canonical
reprojection comparison and stamped explicitly on the next save. Present malformed
controller metadata still refuses. Every other component's presence is independent, including empty vectors and marker
components. Restore does not infer tags or install absent optional components.
The following inventory names every field. Dots in source field paths become
underscores in JSON keys; the float-bit suffix rule above applies afterward.

| Component | Fields |
|---|---|
| `Transform` | `position.x`, `position.y`, `position.z`, `rotation.w`, `rotation.x`, `rotation.y`, `rotation.z`, `scale.x`, `scale.y`, `scale.z` |
| `Region` | `persistent_id`, `owner_x`, `owner_z`, `region_stamp` |
| `Coarse` | `tier`, `transition`, `x_mm`, `y_mm`, `z_mm`, `hunger_ppm`, `thirst_ppm`, `needs`, `age_cadences`, `reproduce_cadences`, `reproduce_cooldown_cadences`, `courting_cadences`, `travel_pending`, `destination_x`, `destination_z` |
| `Controller` | boolean `physics_controlled` |
| `LocomotionState` | `velocity_x`, `velocity_y`, `velocity_z`, `grounded` |
| `Creature` | `is_predator`, `species_id`, `hunger`, `stamina`, `energy`, `move_speed`, `last_action`, `wish_x`, `wish_z`, `eaten` |
| `Genome` | `move_speed`, `vigilance`, `hunger_threshold`, `size_scale`, `vision_cos_half_fov`, `vision_range`, `hearing_range`, `age_ticks`, `reproduce_cooldown`, `generation`, `female`, `courting_ticks` |
| `Mortal` | `age_ticks`, `lifespan_ticks`, `dead` |
| `Wound` | `health`, `from_x`, `from_z`, `hit_tick` (present only on a hurt creature; `health` is the share left in millionths at `hit_tick`, and it heals with time from there. The species file's `health`, 1 to 100,000 damage points, says how much a hit takes. See [Damage and death](damage-and-death.md)) |
| `Threat` | `stage`, `since`, `until`, `seen_tick`, `target`, `target_generation`, `aim_x_mm`, `aim_z_mm`, `chase_tick`, `start_x_mm`, `start_z_mm`, `mark_tick`, `mark_x_mm`, `mark_z_mm`, `strike_tick` (present only on a hunter that deals with a player or just left one alone; a save without it loads calm. See [Hunters that attack players](hunter-attacks.md)) |
| `Decay` | `decay_ticks`, `decay_duration`, `nutrient_released_milli`, `fully_decomposed` |
| `Thirst` | `thirst`, `wish_x`, `wish_z`, `drinking`, `water_proximity` |
| `Circadian` | `nocturnal`, `activity` |
| `Flight` | `mode`, `agl`, `heading_x`, `heading_z`, `vertical_speed`, `energy`, `mode_ticks`, `anchor_x`, `anchor_z`, `circle_dir`, `site_valid` (present only on creatures of a species with a `flight` block; a save without it loads grounded) |
| `Alarm` | `level`, `alarmed` |
| `PackHunter` | `coord_x`, `coord_z`, `in_pack` |
| `Territory` | `home_x`, `home_z`, `radius`, `established` |
| `TerritoryBias` | `wish_x`, `wish_z` |
| `Migratory` | `drive`, `wish_x`, `wish_z` |
| `Scavenger` | `wish_x`, `wish_z`, `feeding` |
| `Needs` | `needs` |
| `Senses` | `nearest_food_source`, `nearest_water_source`, `nearest_threat`, `threat_distance` |
| `Opportunity` | `id`, `action`, `target`, `need`, `satisfaction`, `urgency`, `risk`, `stamina_cost`, `radius` |
| `ActionPlan` | `plan`, `current_action_index`, `time_in_current_action` |
| `InstinctAgent` | Empty marker object |
| `LocomotionProfile` | `move_speed`, `arrival_radius`, `slow_radius`, `separation_radius`, `separation_strength`, `flock_radius`, `cohesion_strength`, `alignment_strength` |
| `Sensable` | `scent_channel`, `scent_deposit`, `noise_loudness`, `noise_pitch`, `faction` |
| `Perception` | `vision_cos_half_fov`, `vision_range`, `facing_x`, `facing_z`, `ear.range`, `ear.peak_pitch`, `ear.bandwidth`, `ear.gain`, `ear.threshold`, `faction` |
| `Awareness` | `awareness.meter`, `awareness.state`, `awareness.has_last_known`, `awareness.last_known_x`, `awareness.last_known_z`, `awareness.time_since_signal`, `params.gain`, `params.decay`, `params.suspicious_at`, `params.alert_at`, `params.engaged_at` |
| `LocomotionIntent` | `wish_xz.x`, `wish_xz.y`, `arrived` |
| `ScentSense` | `channel`, `sign`, `strength`, `floor`, `weber_k` |
| `LocomotionPath` | `waypoints`, `index` |
| `StimulusSubscription` | `subscriptions` |
| `InstinctAgentState` | `actor_id`, `archetype`, `replan_interval_ticks`, `last_planned_tick`, `plans_executed`, `current_plan` |
| `Forager` | `cell_x`, `cell_z`, `home_x`, `home_z`, `carrying_food`, `deliveries` |
| `FoodSource` | `cell_x`, `cell_z`, `amount` |
| `FieldEmitter` | `channel`, `rate_raw_per_tick`, `radius_cells` |
| `PendingDeletion` | Empty marker object |
| `ReproductionBorn` | Empty marker object retaining newborn carcass cleanup eligibility |
| `Grazeable` | `biomass`, `last_grazed_tick` |
| `WaterHole` | `radius` |
| `Combustible` | `fuel_milli`, `moisture_milli`, `burn_state`, `burn_ticks_remaining`, `ignition_radius` |
| `IgnitionSource` | `radius`, `intensity` |
| `WaterSource` | `output` |
| `WaterFlowSource` | `flow_rate` |

`Region.persistent_id` is a u64 equal to record `id`. IDs obey `0 < id < next`,
with allocator exhaustion at 2^63. They are unique across ground objects,
plants and creatures. Owner coordinates are i32 in [-32768,32768); the owner
must exist in the ledger and contain the Transform's XZ position. Position is
finite with XZ in [-2^24,2^24) metres and Y in [-2^20,2^20). The u64 region stamp
cannot exceed the saved ledger tick. Species IDs are nonzero u16; session
adoption checks their presence in the captured species inventory.

`Coarse.tier` is u8: 0 full, 1 coarse. `transition` is u8: 0 none, 1 pending
promotion, 2 pending demotion. Millimetre positions are i64 with the same spatial
limits. A coarse position must lie inside its owner under mathematical floor
division by 512,000. Hunger/thirst and named coarse pressures are u32 ppm in
[0,1,000,000]. Cadence counters are u64, separate from full-AI tick counters.
`needs` entries have exactly a nonempty unique `name` and u32 `pressure_ppm`.
`travel_pending` is boolean; destination coordinates have the owner-coordinate
bounds and may designate an absent or frozen region. Persistence advances none
of these counters and installs no creature ResumeHook. Admission rounding,
travel and tier conversion rules belong to the simulation consumers.

`LocomotionState` holds all three velocity bits and the grounded flag.
`Controller.physics_controlled` records participation independently of the
runtime handle. A true bit requires `LocomotionState`. A saved controller
has no `CreaturePhysics.avatar_index`. Before the first admitted Full step,
the session creates the character from the transform and locomotion state
in persistent ID order. Accepted movement updates this state. Refusal
restores the character to its pre-step state. Leaving Full or suspension
releases the runtime character without losing the controller's intent.
These characters use separate handles from the host player slots.

Nested vectors and planner objects have these exact inventories:

| Value | Fields |
|---|---|
| `Needs.needs[]` | string name, u32 pressure_bits, u32 growth_per_tick_bits |
| `ActionPlan.plan[]` | string name, persistent target reference, u32 duration_bits, boolean flee |
| `LocomotionPath.waypoints[]` | u32 x_bits, u32 y_bits |
| `StimulusSubscription.subscriptions[]` | u8 channel, string need, u32 gain_bits |
| `InstinctAgentState.current_plan` | string actor_id, string archetype, string decision_contract, candidates vector, i32 selected_index, string checksum, boolean passed |
| `current_plan.candidates[]` | i32 rank, strings id/action/target/need, u64 score_bits, u64 need_pressure_bits, string reason |

Planner target strings retain their authored meaning; entity-valued targets use
persistent references. `Senses`' three references and every `Action.target` have
exactly `kind` and `id`: `{kind:"null",id:0}`, `{kind:"creature",id:<u64>}`, or
`{kind:"plant",id:<u64>}`. A non-null target must exist in the corresponding
durable store. Wrong-kind, dangling and unsupported targets refuse; unadmitted
runtime targets cannot be saved. Ground objects have no ECS reference adapter in
this version. Restore creates every creature identity before resolving any
reference, so forward and cyclic creature references work. Plant targets are
resolved against plants already restored into the registry. Validation decodes
in scratch state, including all reference resolution, before destination entity
allocation or component signals. Input refusal leaves destination allocation and
generations unchanged. Session loading validates every persistent creature against the
captured distant policy, including its regional and species counts.
A reload replaces the durable roster before resolving its references, so
repeated loads do not duplicate creatures.

A save after the final creature leaves removes the indexed member durably.
Saves that have never held a creature can omit the member. A present empty
file, an unindexed file or a missing indexed-present file refuses admission.

Creature replacements/deletions use the same outer transaction as metadata,
ledger, chunks, plants, fields and ground objects. Failure after creature
replacement rolls back all members and suppresses deferred acknowledgements.
Creature snapshots are complete projections and have no independently cleared
dirty/revision state. Saving adds no full-world decode. Region digests append
`|creatures:` plus the complete region projection after ground and page inputs;
empty creature projections add nothing. Creature ownership retains ledger
records. The `ecology:v3:` checksum covers the complete canonical creature file,
including the final newline. The legacy runtime roster retains its v2 hash.

## Body continuation {#creature-body}

Every physics-controlled persistent creature carries the common body state:
position in millimetres, velocity, gait, resources, queued actions and support.
It gets one when it is founded, born or admitted. Creatures from a v1 save get
one when the world opens, and the next save is v2. Own worlds, hosted worlds,
checkpoints for visitors and saves all carry it.

`ai/CreatureBodyMirror.h` keeps the body equal to whatever moves the animal: the
physics avatar in full simulation, the coarse step at a distance. The body does
not move by itself yet, because the common body step has no creature profiles
(#2391). So yaw stays zero and a grounded body has a placeholder support.

A document with at least one `Body` member uses
`luminumbra.creature_entities.v2`. Load and build refuse such a document unless
the caller passes `CreatureSnapshotOptions{.bodies = true}`. They never drop a
body. `Body.data` has one key, `blocks`: lowercase hexadecimal text of one
versioned record that ends in a digest, cut into blocks of 1024 characters.

| Limit | Value |
| --- | --- |
| Record | 8,192 bytes, of which the body state is at most 4,096 |
| Pending impulses | 16 |
| Linked group | 64 bodies |
| All `Body` text in one document | 64 MiB |

Every check runs before the destination registry changes:

- `Controller` is true exactly when `Body` is present. A true controller also
  needs `LocomotionState`. Velocity or a missing member never implies either.
- The body key is the persistent ID. Position, velocity, support and tier agree
  with `Transform`, `LocomotionState` and `Coarse`.
- A parent, impulse source or action target must be a body in the same document,
  with the same generation. Avatar parents are refused until players have keys.
- Each record has one spelling, so equal bodies hash alike.

## Body tier transfer {#creature-body-tiers}

`ai/CreatureTierTransfer.h` holds the rules that move a body between full,
coarse and suspended simulation. The session uses them like this:

- The species' `promote_distance_m` and the wildlife bounds select the animals
  that are near enough. The plan then ranks them for the owners that players
  leave free. An animal without an owner stays coarse and asks again next tick.
- The saved tier is Full, Coarse or Suspended. A frozen region suspends its
  bodies. Their last simulated tick stays where it was.

The body pool, the 48 m and 64 m distances, and the certified routes below wait
for the common body step.

| Tier | Owner | Time |
| --- | --- | --- |
| Full | The shared body pool, 64 owners | One step each tick |
| Coarse | Certified route segments, X before Z | Whole visits, each tick once |
| Suspended | Nobody | None |

The plan sorts its input, so input order has no effect. A creature enters full
simulation at 48 m. It leaves after 30 eligible ticks beyond 64 m. Bodies that
cannot leave yet reserve owners first. Then come interactions and linked groups,
then 8 m distance bins, then the persistent ID. Linked bodies always move
together, and a group that does not fit is deferred and suspended.

Promotion checks every body of the group against its scene in scratch. An
overlap or a missing support changes nothing, and the creature needs another
route. The body then takes its first step on the next tick. A suspended gap is
skipped: action, queue and impulse ticks move with the clock.

Coarse travel stops at the last millimetre before a frozen, uncertified or
forbidden segment, or an interaction. It continues once a frozen segment opens.
The other edges need full simulation. Time spent waiting never becomes distance.

## Coarse simulation and admission {#creature-coarse}

Under revision 18 the session selects the tier before
`CreatureTickAdmission::Capture` seals the previous owner and tier for the
tick. Active owners permit Full simulation within the species' nonzero
horizontal `promote_distance_m` of a simulation anchor. An existing Full
creature retains that tier for a further 64 metres. Other Active creatures
and Reduced owners use coarse simulation. A Frozen owner preserves the
saved tier. Frozen and off-cadence owners suspend both paths. Legacy
creatures keep their existing regional windows.

Full creatures participate in perception, instinct planning, flocking and
steering as actors and sources. The handoff to `StepCoarseCreatures` captures
position in millimetres and need pressures in ppm. Full re-entry restores
those values. Kinematic and controller steps both check every owner crossed
by the actual floating-point segment. An exact corner requires both side
owners. A missing or Frozen owner, or a full destination, refuses the move.
The session updates the owner and transform together on acceptance.

Each due owner permits one step per absolute window `tick >> cadence_shift`.
A nonzero `region_stamp` in the same window prevents a second step after a
transfer. A thaw permits one ordinary step. Neither elapsed time nor plant
replay multiplies creature updates. Age and reproduction counters saturate,
cooldown decreases by one, and each pressure grows by the species rate up
to 1,000,000 ppm. The full AI counters retain their own units. Reaching a
nonzero lifespan suppresses movement and mating. Existing carcasses with
decay state advance once on subsequent due steps.

Workers evaluate independent projections. The session resolves births and
then movement in persistent ID order. A surviving prey animal with a genome
can court after 90 cadences if its prior stamina is at least 500,000 ppm,
thirst is at most 300,000 ppm, hunger is within its genome threshold, and
the nonzero reproduction period has elapsed with no cooldown. A female
selects the nearest unused eligible male of her species in her previous
region within 2,600 mm horizontally. Lower IDs win distance ties. Three
consecutive qualifying steps permit one child at her previous position.
Both parents receive the species cooldown on success. New coarse offspring
first participate on a later tick.

Both birth paths reserve capacity with `DistantPolicy::TryAdd` before
allocating an ID. The census includes suspended owners and retained
carcasses until removal. A transfer spends one destination slot and
releases one source slot. The previous owner receives the work charge.

Travel uses integer millimetres along one axis. Pending requests follow X
before Z and finish on entry. A missing, frozen or full neighbor parks the
traveler just inside the source until a later cadence. An authored zero rate
leaves pending travel untouched. With no policy document, explicit kinematic
requests retain the original speed-based step and may enter a new region.

`src/luminumbra_common/world/RegionRng.h` defines indexed streams. Version 1
starts with `DeterministicRng::mix(seed + tag)`, then XORs and remixes each of
the version, unsigned 32-bit X and Z, absolute tick, persistent ID and draw
index in order. Needs, travel, population and reproduction have tags 41
through 44 respectively. Needs use the exact constant rate. Travel takes the
low two bits of draw zero. Reproduction uses the mother's owner and ID with
the father's ID as draw index. The resulting seed drives genome blending
and its mixed low bit determines sex. No cursor needs saving. The existing
`ecology:v3:` projection covers the resulting state across save and reload.

### Natural lifetimes {#creature-lifetimes}

`sim.reproduction` in `data/common/game/systems.json` is the one source for how fast
animals live. The engine's own defaults keep natural lifetimes off, so a bare engine keeps
the cadence rules above.

| Setting | Game value | Meaning at 30 ticks per second |
|---|---|---|
| `maturity_ticks` | 108,000 | One hour to grow up |
| `lifespan_min_ticks`, `lifespan_max_ticks` | 324,000 to 432,000 | Three to four hours, drawn for each animal |
| `old_age_percent` | 75 | Old from this share of its own lifespan |
| `cooldown_ticks` | 54,000 | Half an hour between young, one at a time |
| `sim.ecology.predator_hunger_growth_per_second` | 0.0003 | About one hunt in 45 minutes |

`LifeStageOf` in `ai/LifeStage.h` turns age, maturity and lifespan into `Young`, `Adult`
or `Old`. Breeding uses it. Models, sounds and behaviour must use it too, and must not
compare ages themselves.

While natural lifetimes are on:

- Each founder starts at an age, lifespan and cooldown drawn from the world seed, its region
  and its number. A new world has every life stage, and its animals do not die together.
- Distant animals age by the ticks that passed since their last step, at most one cadence
  window. A frozen region does not age. They mature, rest and die by the same numbers as
  near animals. A species rule with its own `lifespan_cadences` or `reproduce_cadences`
  keeps the cadence rules.
- A distant pair may meet anywhere in its region. Distant predators breed as well.
- Births in a region stop once a third of its founder places are filled, which is about what
  a new region holds. No herd passes its founder share by more than one. A species with fewer
  living animals in the whole world than twice its founder share may breed in a full region.
- When a region holds no grown partner for a distant animal, that animal still has young. Its
  partner counts as one that passed through from outside, so small herds do not die out by
  chance. The young one takes after its only parent. This never happens beside a player.
- A dead founder leaves a carcass and then frees its place, as a dead newborn does.

Animals from a save without natural lifetimes load unchanged. Its founders have no end of
life.

## Continuation checks

The `PopulatedWorldReplay` gate compares two 54,000-tick runs at 30 Hz.
One run reopens a checkpoint with a journey in progress. It compares full
projections, cyclic references, allocator state and observed ownership and tier
changes against the uninterrupted run. CTest runs the same producer for 16 ticks
and checks rejected evidence, including a changed state with a valid checksum.

When the root's distant policy authors founders, the same server mode drops its
fixed pair and uses the regional population. The host alternates between two
regions every 900 ticks. `PopulatedContinuationContract` runs this for 1,200
ticks with `test/fixtures/regional_population/distant_policy.json` and requires
travel, promotion, demotion and an identical result after a reload.

With `sim.active_regions` false, GameSession does not project, write,
remove or restore creature records, sample their controllers, or include their
new metadata in region digests. Existing disabled-path save/hash/artifact bytes
are unchanged. Existing content-identity compatibility rules still apply.
