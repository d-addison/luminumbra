# Effective simulation configuration identity

`GameSession::SystemConfigIdentity()` computes identity on demand from the session's
current simulation gates and tuning. It works without `ApplySystemConfig`, using the
compiled session defaults, and observes subsequent public tuning setters. Peers compare
this identity before TCP lockstep join or TCP remote replication admission; replay playback
compares the recorded identity with the live session before stepping any replay tick.
Missing identities on either side always fail compatibility, including two empty strings.

The fields are the simulation keys and owned parameters in `ConfigSchema.json`, plus
`render.circadian` amplitude, which reaches `RunCircadianOnTick`, and the session options
for finite hydrology, weather rain scale, region scheduler configuration and the resolved
calendar. The five registry gates are hydrology weather, weather events, aether state,
water resolution and active regions.
Other key slots are normalized to enabled: their config flags select compiled fallback
tuning rather than disable the session system; erosion has no session gate. Disabling
such an override with default tuning therefore leaves the effective identity unchanged.
Parameters come from current session storage, including clamped plant mutation and the
integer reproduction counts resolved by `ApplySystemConfig`. Scheduler values come
directly from the live active-region ledger's effective `config()`. Other presentation and
user settings are excluded. This contract covers effective session rules, rather than world
content, initial rosters or per-tick inputs.

Canonical bytes start with ASCII `system-config:v4:`. In generated schema order, each
included key emits its `SysKey` id as u8, then its effective enabled flag as u8. Each owned
parameter emits its `SysParam` id as u8, then a scalar type tag and little-endian value:

- Tag 0: IEEE binary32 for ordinary tuning floats.
- Tag 1: three IEEE binary32 components for vector parameters.
- Tag 2: IEEE binary64 for the three foraging values.
- Tag 3: u32 for reproduction maturity, cooldown and courtship tick counts.

After the registry slots, v4 appends these fixed-width little-endian values without
padding: finite hydrology (u8, 0 or 1), rain scale (i32, modulo-2^32 representation), region
work limit (u64), hold ticks (u32), reduced cadence shift (u8) and authority-rules
revision (u32, 27 with active regions, 22 otherwise). All six values are included even when their
associated feature is disabled. No float conversion loses adjacent integer values.
The enabled defaults append `0119000000ffffffffffffffff1e0000000117000000`.
The explicit historical revision-3 encoder starts with `system-config:v3:` and ends with
`0119000000ffffffffffffffff1e00000001`, without an appended revision integer.
Next comes ASCII `calendar-epoch:v1:`, followed by five little-endian u32 values:
`dayLengthTicks`, `daysPerYear`, `daylightNumerator`, `daylightDenominator` and
`lunarCycleDays`. Epoch v1 means tick zero is midnight on day zero in midwinter,
with lunar phase zero. This epoch is fixed by WorldClock, rather than configurable in
metadata. A future epoch change must change the tag. All resolved calendar fields enter
the identity, including presentation calendars when active regions are disabled. The
current simulation tick is mutable state and is excluded. Calendar encoding versions
are excluded: equivalent resolved legacy/v2 calendars identify equally.
The domain version changes so older identities cannot be mistaken for this encoding.
This configuration encoding is independent of the resolved preset hash below.

The registry field order and scalar encoding from v2 are preserved. Exact foraging doubles
and reproduction integers would lose adjacent values if converted to binary32. Signed
zeros remain distinct. FNV-1a uses offset
14695981039346656037 and prime 1099511628211, with unsigned 64-bit wraparound. The result
is 16 lowercase hex digits emitted without locale formatting. Shipped defaults serialize
to **359 bytes → `bf6db63ff12b73ff`** for revision 27 with active regions enabled.
The final 20 bytes are ASCII `regional-cadence:v1:`, appended after the calendar
only for enabled configurations at revision 9 or later. This distinguishes the earlier enabled
revision-9 profile (**339 bytes → `bf48b15682a969bd`**) before elapsed consumers
and fixed-tick regional water were activated.
The off profile uses revision 22 and **339 bytes → `9efc075f55a44727`**.
The explicit legacy revision-3 encoder still yields **297 bytes → `60ab3c242d54ce89`**. The independent stdlib computation in
`test/tools/test_system_config_identity.py` resolves JSON inputs through binary32 as
SystemConfig does, applies effective fallback/clamping/count conversion, encodes with
`struct.pack('<f' / '<d' / '<I', value)`, and folds each byte as
`h = ((h ^ byte) * 1099511628211) & ((1 << 64) - 1)`.

## Stable simulation identity

Stable simulation identity uses
one ledger-owned allocator for plants, creatures, ground objects and other
authoritative participants in both region modes. The mandatory
`luminumbra.plants.v2` envelope replaces v1 and the sidecar entirely, persists
the consumed cursor even for zero plants and refuses pre-v2 saves without a
converter. A genuinely absent world remains a clean bootstrap. Revision 17
preserves the IDs of admitted regional creatures across reloads (issue #137).
Wildlife recreated from runtime spawn requests still represents new incarnations.

`kAuthorityRulesRevision` 20 activates the plant field inventory in `docs/distant-world.md`.
The indexed `chunks/region/plant-entities.json` member stores strictly ascending
simulation IDs and component names. The `plant:v2` checkpoint covers the shared
cursor, stable IDs, component presence and each field in inventory order.
A state reload replaces the saved roster and retains the greater live or saved
cursor. It refuses an ID collision with a retained resident before adoption.
Admitted creatures use the canonical snapshot for `ecology:v3` since revision 17,
as described in `docs/creature-entities.md`.

Plant growth, pollination and births use stable identity ordering. The
plant envelope and checkpoint share the session allocator. Configuration and
resolved-content identity fields reject earlier rules before advancement in
TCP on Windows/POSIX, loopback, Steam, GNS and replay recording/playback.
Hello, checkpoint and LREC layouts remain unchanged; replication's `uint32_t`
entity alias is never a narrowed simulation ID. Replay from a resumed snapshot
still requires a boot contract supplying its stable IDs and cursor.

## Setter audit and pins

Regional foliage pages, plant ownership and water continuation use the existing
identity slots. Enabled active regions select fixed-tick regional water in production.
These consumers add no configuration field or mutable-state hash binding.
Revisions 10 through 27 change the rules identity as described below.
Persistence resource limits and autosave intervals remain outside the simulation identity.

`GameSession` supplies the current finite-hydrology boolean, signed rain scale, all
three live ledger `RegionSchedulerConfig` fields and its resolved calendar to the core encoder.
With active regions enabled, the clock supplies the calendar; otherwise a render marker
supplies it, falling back to the legacy calendar when absent. The scheduler's work limit,
hold ticks and reduced shift affect which regions tick or freeze; the server can override
them through `--sim-budget-profile`. Runtime Hello construction and replay boot apply the
same scheduler override as the runner. High-resolution water, weather rain/events,
active regions and aether state gates were already covered, as were every ecology,
foliage, thirst, scavenging, foraging, reproduction, plant mutation and circadian tuning
setter. Water resolution wiring selects fixed Medium/High solver settings from its hashed
gate. Erosion has no GameSession setter or effective SystemConfig gate; terrain erosion
parameters come from the world preset, outside this rules identity.

Deliberate exclusions from the setter audit:

- Moonlight, tree wind, plant rendering, TAAU, sky LUT, live-weather visuals, aether-tap
  visuals, snow cover, far-world ladder and user video/audio/controls are presentation.
  Circadian amplitude remains included because simulation consumes it.
- Creature/foraging spawn controls and timelapse rain/evaporation demos belong to client
  scenario setup/capture. They can create or mutate world state, but are not GameSession
  rule setters used by the admitted headless peers. They remain client-only workloads.
- Spawn points, local player positions, replicated anchors, edits and region pins are
  mutable world state or simulation inputs, not configuration; their state follows the
  existing world/region hash and input contracts.
- Budget telemetry and job-worker selection are observation/scheduling only. Root paths
  locate content, and required-client-asset lists validate client files; neither is a
  simulation rule value. Worldgen content is bound separately by the preset identity below.

The encoder selects authority-rules revision 27 with active regions and 22
otherwise. Admission distinguishes compiled rules and configured values. It retains the resolved
calendar that the admission identity already folds in. The shipping identity
changed from `49f694fd70645bcc` to the revision-4 value `2f2a9405252345a8` when the revision
field was added, and revision 5 (regional scent eligibility, advancement and persistence rules)
changed it to `35e233a89e8c87b1`. Revision 6 (region-gated irrigation, soil regeneration and
non-creature decomposition) changed it to `b439df88e7c3623a`. Revision 7 (durable authority
restored on the first SHIELD update) changed it to `bf3da613768a50cb`. Revision 8
(reproduction-born creatures die, decompose and leave the population) changes it again to
`45664f7615d96904`. The shared issue #136/#138 activation revision is 9, named
`kRegionalActivationAuthorityRulesRevision`; issue #138 reuses this value.
Revision 10 (issue #1331) preserves parents and identity cursors when farming
refuses crop birth, completes senescence only after successful child creation,
and lets recovered plants become infected again while retaining acquired resistance.
Both legacy one-tick and elapsed consumers use these rules.
Revision 11 (issue #1514) replaces the regional weather producer: wind, moisture and
front targets are slow, spatially coherent lattice noise instead of per-cell white noise
redrawn every eight ticks, and Snow requires the cold season. The page file format is
unchanged. Revision-10 enabled recordings (`a281d995a5f63702`) and off identities
(`6f0b1285671af053`) are refused by admission.
Revision 12 (issue #1522) covers the regional water residency changes that land under it:
the window around each simulation anchor widens from 3x3 to 5x5 columns, and detected
waterfall crest columns are admitted alongside explicit flowing-water sources, so crest
chunks hold a live water grid. The page file format is unchanged. Revision-11 enabled recordings (`b371f110a92c82ef`) and off
identities (`24b22697cd1d73c2`) are refused by admission.
Revision 13 reserves the water scheduling envelope identity for checked replay capture.
Revision 14 makes MSVC Windows AVX2 Simplex unskew and fractal accumulation match
GCC/Linux arithmetic. GCC/Linux terrain output and the existing mesh goldens are
unchanged. Revision-13 peers and replays are refused in both region modes before
advancement: their enabled identity is `d927d41f80a63381` and their off identity is
`f3262c50214c5f40`.
Revision 15 (issues #1387 and #818) lets distinct colocated infected plants contribute
disease pressure while excluding the receiving entity itself. Existing soil grids keep
regenerating toward baseline with no feeders; existing regional soil pages retain staged
publication and rollback. The page file format is unchanged. Revision-14 enabled recordings
(`458db7209241a996`) and off identities (`c9bde1ac55e9be1f`) are refused by admission.

Revision 16 (issue #1592) changes the fresh boot budget for generated rivers with
perpetual springs. The shorter run changes the initial water depths, momentum
and sleep counters. Both region modes share the authority revision.
Revision-15 peers and replays with enabled identity `342142f30fc7d753` or off
identity `50ee4cebf51212de` fail admission before advancement. The water schedule
envelope still starts at revision 13. Validated saves retain their water and cursor,
skip settling on load and resume under current rules.

Revision 17 covers persistent creature ownership, regional travel and promotion,
and the full persistent ecology projection. Admission rejects revision-16 peers
and replays (`2f9b14f07886cb10` enabled, `5fd11664db9fcaad` off).

`kAuthorityRulesRevision` 18 adds strict distant species and population admission for active
regions. Enabled sessions reject revision-17 peers and recordings
(`76ed4b4f10779f45`).

`kAuthorityRulesRevision` 19 (`kNonRegionalAuthorityRulesRevision` 17) is one bump covering
these rule changes:

- One checked water cursor for the streamed, regional and diagnostic projections.
  Replay and lockstep compare every captured checkpoint field.
- Idle ledger retention without streamed chunk residency. The shipping active-region
  gate selects this eviction policy and fixed-tick regional water.
- Pending event delivery order and payloads and retained regional energy deposits
  bound to enabled world hashes. Legacy Frozen digests without
  a declared projection are rebuilt on load. The optional indexed member
  `chunks/region/simulation-pending.spn` uses SPN1 version 1. Ground notifications
  remain in the ground member and share the sequence cursor.
- Game-hour storms keep drifting far from the origin: the regional weather scheduler
  advances each storm centre in binary64 and resolves a sub-spacing step with a
  deterministic per-tick dither instead of rounding it away in binary32.

Disabled sessions retain revision 17: every rule above is gated on active regions,
and the checkpoint water comparison only verifies sections that both revisions
already compute identically. Enabled peers and recordings from revision 18
(`c77b015c7d1db61a`) and revision 17 (`76ed4b4f10779f45`) fail admission before
advancement.

`kAuthorityRulesRevision` 20 (`kNonRegionalAuthorityRulesRevision` 18) adds plant persistence
and checkpoint identity in both region modes. Plant identities come from the shared ledger
allocator, and saves require the indexed plant envelope even after extinction. Enabled peers
and replays using revision 19 (`817f21186553d7c7`) and disabled ones using revision 17
(`55226f4e073e8f0c`) fail admission before advancement.

`kAuthorityRulesRevision` 21 covers creature tier selection, coarse steps and controller
continuation in active regions. The full set ships together. Enabled peers and replays using
revision 20 (`85ad75eb0241b724`) fail admission before advancement. Disabled sessions retain
revision 18, but the save marker is shared, so saves from revision 20 and earlier require a
new world in both region modes.

Revision 22 (19 without active regions) includes source injection in mesh cadence
and calm time. Regional ground objects use the first supporting surface in edited
terrain. Revision 21 and off revision 18 are incompatible. Save layouts are unchanged.

`kAuthorityRulesRevision` 23 (`kNonRegionalAuthorityRulesRevision` stays 19) adds prop
container state hashing and replication in active regions. Enabled peers and replays using
revision 22 (`20d5aab174fec48e`) fail admission before advancement. Disabled sessions retain
revision 19, but the save marker is shared, so saves from revision 22 and earlier require a
new world in both region modes.

`kAuthorityRulesRevision` 24 (`kNonRegionalAuthorityRulesRevision` 20) introduces
[layered terrain collision](@ref terrain-layer-contacts). Both profiles simulate
underground contacts. Peers and replays with the previous identities
`0a43814eb2168d0b` and `b796dfbcb733780a` fail admission. Both save modes require
the shared revision 24 marker, including worlds with caves disabled because
terrain edits can create enclosed rooms.

`kAuthorityRulesRevision` 25 binds destructible props, rubble and terrain carves
to simulation authority. The shipping configuration retains the regional cadence
suffix and advances from `51ac3566060bf9a8` to `8beb22a82a91d65d`. Disabling only
active regions kept revision 20 and identity `777187cfc7a26889`.

`kAuthorityRulesRevision` 26 (`kNonRegionalAuthorityRulesRevision` 21) moves player
characters from the legacy physics players to the shared body controller on the client
and the server. Player motion changes in both region modes, so both profiles advance:
the shipping configuration to `e036440a9367a6d2` and the off profile to
`d1a78ca3525730e8`. Peers, replays and saves from revision 25 (20 without active
regions) are refused.

`kAuthorityRulesRevision` 27 (`kNonRegionalAuthorityRulesRevision` 22) covers these
rules, which landed together. All but the regional wildlife rules apply in both modes:

- **Hands.** The host can put an item into a free hand, or take one out, within a body
  step. A command that carries press 1 can release such an item. After a reset of the
  input (a reconnect or a change of control) the held item counts as taken by press 1,
  so the first press can let go of it. Commands from before the reset are still refused
  by their epoch. An item that is put down comes to rest on level and uneven ground,
  without a gap below it or an overlap.
- **Belongings.** Bodies have a pack, and placed containers hold items. Opening, closing,
  taking, storing, arranging, stowing and eating are session actions, checked by the host
  tick and hashed. The item, container and body tables join the content that peers compare.
- **Body needs and fires.** Hunger, warmth, wetness and tiredness advance with the tick.
  Players can feed fires and stand in their warmth.
- **Danger.** Live plants burn, sicken and grow back. Spread and lightning ignition follow
  a saved rule of each world, which is off by default.
- **Bodies.** A character's kind sets its body size, eye height and the origin of the
  ray that chooses what an action reaches. The kind is part of the session roster.
- **Solid scenery.** Trees, boulders and structures have collision shapes.
- **Generated world.** Every lake lies below the ground that holds it, and plants and
  ground materials mix gradually where two biomes meet.
- **Creatures.** Creatures can fly, keep their body between simulation tiers, saves and
  joins, and wild animals follow the habitat and spacing rules of their region.
- **Loose and thrown items, tracks and places.** They are simulated or recorded by the
  host tick, saved and hashed.

The shipping configuration advances to `bf6db63ff12b73ff` and the off profile to
`9efc075f55a44727`. Peers, replays and saves from revision 26 (21 without active
regions) are refused.

Animal lives were added within the same revision. Four settings, `lifespan_min_ticks`,
`lifespan_max_ticks`, `old_age_percent` and `predator_hunger_growth_per_second`, do not have
a slot in the table. Each one that differs from its compiled default appends ASCII
`lifetimes:v1:`, its parameter byte and its value (u32, or binary32 for the hunger rate)
after the calendar. A configuration that does not set them keeps its bytes. The composed
game sets them, together with slower growth, and identifies as `6afa26bda775db78`.

The same step to `kNonRegionalAuthorityRulesRevision` 21 also floors a water source to its
cell before subtracting the chunk origin. Without active regions, sources at negative
fractional positions could fill the next cell; positions at or above zero and whole metres
are unchanged. Sessions with active regions already floored. The save marker does not change
for it.

Replay boot capture uses the same effective revision selector. Earlier enabled
identities, including revision-9 cadence identity `c1cfd4e42aa58f8d`, and off
revision-8 identity `bafe22eabc5fc385` refuse peer and replay admission before
advancement. Historical replay parsing remains available for inspection. Save admission requires the plant envelope even after extinction.
Older regional saves without a creature binding validate the roster against the resolved policy
before adoption. Bound ledgers also require matching content on reload. Save
metadata and region manifests require [authority rules revision 27](@ref simulation-authority-compatibility).
World-state, water and replay checkpoint encodings remain unchanged.

The current vectors in `SystemConfig_test.cpp` cover the complete encoding
(339 bytes off, 359 bytes enabled): the 297-byte registry/session prefix with the
v4 domain, four revision bytes, then the 18-byte calendar epoch tag and five u32
calendar values, followed by the enabled-only 20-byte cadence suffix. Older
301-byte vectors omitted that calendar suffix. Every current per-setting and
session-option digest includes the resolved calendar and the enabled-only suffix.
With active regions off and no world marker, the calendar is
`(216000, 8, 1, 2, 8)`; with regions on it is `(162000, 8, 2, 3, 8)`.
The independent encoder checks every literal in both C++ vector tables, including
binary32 rounding before adding one to each configuration parameter.

Historical revision-3 bytes and all corresponding frozen vectors remain unchanged.
`ComputeLegacyRevision3Identity` and `LegacyRevision3SystemConfigIdentity` expose
that 297-byte projection for explicit inspection only. Live admission continues
to compare the current identity directly, without retrying the legacy projection.
The shared mismatch fixture includes the calendar-only identity, historical
revision-3 identity `60ab3c242d54ce89`, earlier authority identity
`49f2cb57730f3caf`, and column-ownership identity `6a02c73e706e06fc`.
Existing matching codec literals are fixtures, not a live admission fallback.
Hello version and wire layout are unchanged.

The current historical-defaults-off configuration has identity `3516c62c76ef0a1b`.
Its explicit revision-3 identity remains `74f285c5fa387d66`. Newly created worlds
record the current render calendar even when active regions are disabled, so the
live identity continues to follow that marker.

Restoring persisted region scheduler configuration does not itself change profile pins: compiled/default schedulers
still encode the same bytes, and setter-only nondefault identities already encode their
effective values. Sessions loading a nondefault persisted ledger now identify that
ledger's settings instead of stale defaults; sessions with an absent ledger keep their
configured scheduler. These effective identities are compared against independently
configured sessions in regressions rather than assigned new hardcoded pins.
Preserving an override on an absent-ledger load can change nondefault scheduling and its
derived world/replay hashes compared with the previous default-substitution bug; no pins
for that incorrect behavior are retained or introduced.

Lockstep Hello is version 4. LREC1 complete and diagnostic versions come in pairs.
The legacy layout uses 3/4, authority boot v1 uses 5/6, weather schedules use
7/8 and the isolated body fixture uses 9/10 with authority boot v2. Version 11 adds a
list of script packages to any of them. Only a
complete recording supports playback from seed. Hello and
replay headers carry length-prefixed configuration identity and `preset_content_hash`
strings. Versions 1
and 2 are explicitly rejected because they cannot bind resolved preset content.
Desync replay dumps include both identities captured at handshake. TCP (including
runtime/soak modes) hosts validate the same Hello compatibility fields before adding a
replication client. TCP joiners send Hello before user commands. TCP lockstep and replay
enforce both identities before simulation starts.

Runtime and soak hosts keep one TCP listener open across joins and departures.
All players use the logged address and port. The default `--host 127.0.0.1` accepts
players on the same computer only. For remote players, set `--host` to the server's LAN
IPv4 address, or to `0.0.0.0` for every interface. With `--port 0`
the OS chooses the port.
With `--artifact <path>` the host publishes a live JSON record containing
`endpoint.host`, `endpoint.port` and `endpoint.transport`. Discovery clients can pass
that host and port directly to `--net-join` for any `--player-id`. The final run report
replaces the record and retains the same endpoint.

Each accepted connection gets 10 seconds of `std::chrono::steady_clock` time to send
a complete matching Hello. The host polls up to eight new sockets per iteration and
retains up to 32 incomplete handshakes, closing the oldest excess connections first.
Only a valid Hello can claim a free player ID. Expiry is independent of simulation
ticks, simulation hashes and replay.

`GameSession::PresetContentHash()` captures the preset used at world creation or load.
Its canonical form first materializes revision-dependent defaults, then stamps the
current schema revision (the same operation used for embedded presets). It serializes
the resolved JSON with sorted object keys, no whitespace, ASCII escapes and nlohmann's
locale-independent binary64 number serialization. The identity envelope is compact ASCII
JSON with the shape `{"dependencies":[["logical/path","file_hash",...],...],"preset":{...}}`.
Entries for files carry their exact-byte hash and, for biome tables, the loader outcome.
Directory and absent-file entries carry explicit state markers instead of file hashes.
The manifest sorts entries by logical `data_root`-relative path, normalizes dot components
and uses UTF-8 with `/` separators. Each file hash covers the exact bytes read in binary mode,
including whitespace; absolute or escaping dependency paths are refused. Logical
names must be well-formed UTF-8 before entering the manifest or species registry;
invalid species filenames fail the scan before any reads. Resolver exceptions,
including JSON serialization failures, return diagnostics without publishing an
identity or dependency snapshot, leaving an existing live world unchanged.
Runtime-resolved absolute asset paths and diagnostic provenance are excluded.
FNV-1a-64 for both the envelope and each dependency file uses offset
`14695981039346656037`, prime `1099511628211`, modulo-2^64 arithmetic and exactly 16
lowercase hex digits, encoded without locale-sensitive formatting. Equivalent key order
and preset whitespace produce identical bytes and hashes; a changed terrain override or
dependency file under the same preset name is incompatible. Identical inputs under
different runtime roots produce the same identity. Dependency-free presets use an empty
manifest; `TerrainPresetContentHash(json)` computes only that form, so runtime callers
must use the loader result to bind resolved files.

The manifest follows the generator's actual disk reads: the selected biome table when
biomes are enabled, and every immediate type directory under `common/structures` when
structures are enabled. Each type contributes its optional `placement.json`, if present,
and immediate regular `*.json` pieces actually read by `LoadStructureTemplatePool`.
A malformed placement rejects that pool before any pieces are read; a malformed piece
rejects the pool after the loader finishes reading its pieces. The manifest uses the
same biome/pool loaders as the generator and records their acceptance or fallback
decisions alongside the consumed bytes. The loader retains those objects and the
manifest in an immutable snapshot carried by `TerrainGenParams`, including through
GameSession's create/open adoption paths. Generation consumes that snapshot without
reading the dependencies again, so mutations during the handoff cannot change its
inputs. Structure types and pieces use the manifest's canonical UTF-8 logical-name
order; authored biome rows, boxes and sockets retain their JSON array order.
Direct generators constructed without a preset snapshot still load their biome table
and structure pools from disk. Nested files and other extensions are
not inputs. An absent selected biome table loads with the marker
`biome-table-absent:legacy-classification`. A present rejected/empty biome table
refuses preset loading without publishing an identity. Enabled structures require a
present directory and valid, nonempty pools; the manifest binds
`structures-directory-present` and `pool-accepted` for each type. An absent placement binds
`placement-absent:compiled-defaults`. All of these states produce distinct identities.
A present unreadable dependency, directory enumeration failure or incomplete file read
refuses loading without publishing an identity; it never becomes an absence marker.
Biome material names resolve to compiled material IDs, and neither biome nor structure JSON recursively references other files.
Procedural shaping, hydro, caves, rivers, lakes, cliffs and surface breaks use preset
parameters and compiled algorithms, without additional disk inputs. Runtime species
definitions drive GameSession creature behavior rather than terrain generation.
The fix for issue #338 extends the same dependency manifest to bind that session
content too: every immediate regular `*.json` under
`data/common/creatures/species`, regardless of biome/structure feature flags.
The logical paths are `common/creatures/species/<filename>`, converted with
`Filesystem::GenericUtf8PathString` and sorted with the other dependency records.
Each record uses the same exact-byte FNV-1a-64 file hash, including whitespace and
malformed JSON. A present directory contributes `species-directory-present`;
an absent directory contributes no records and resolves an empty registry.
Nested files and other extensions are not consumed. Species JSON references no
additional files; `brain` and `genome_ranges` are inline blocks.

The species loader parses the bytes supplied by the manifest reader. Its immutable
registry is retained in `WorldgenDependencySnapshot` and adopted by GameSession
on both create and load, without reopening the files. The general registry warns and
skips malformed entries. Active-region sessions validate species strictly
during the same read and refuse malformed or duplicate species.
A present unreadable species input, non-directory species path or enumeration
failure refuses resolution without publishing an identity. The runtime world is
not replaced on this refusal. The registry reports directory-open, entry-status and
iteration errors through diagnostics and its I/O failure flag; a failed scan reads
no files and leaves existing entries unchanged. Loader exceptions are contained
within the registry, including for client metadata callers. Registry order uses
the same generic UTF-8 filename order, including when native UTF-16 path order
would differ.

An authored `data/common/sim/distant_policy.json` in an active-region
session extends the 16-digit preset hash with `:distant-v1:` and three
16-digit checksums for the canonical policy, captured species manifest and
population limits. See [Distant policy](@ref distant-creature-policy)
for the schema and ledger binding. Without that document the authority
revision fixes the compiled defaults and the preset manifest binds species.

The same string continues through protocol-v4 Hello, replay-header-v3 (or v4 for
elided diagnostic suffixes), server modes and NetworkedSessionDriver. Hello v4
appends negotiated lockstep admission limits; the configuration identity encoding
and complete replay layout are unchanged. Earlier JSON-only identities will
mismatch the expanded identity and refuse admission/verification.

Lockstep, replication and replay compare the full `preset_content_hash` captured
by the session. The numeric replay `preset_hash` identifies the preset name only.
If the configuration matches but neither supported preset resolution matches the
recorded content, replay refuses before creating the world with
`ConfigurationRefusal::SimulationContentIdentityMismatch` and logs
`simulation content identity mismatch`. The boot check also requires the
recorded identity so a dependency edit after preflight cannot enter playback.

The GNS and Steam transports are optional and disabled by default. Both use the
unconditionally compiled `Luminumbra::Net` replication admission gate from issue #278.
A connected joiner sends the existing v4 Hello reliably. The host checks its assigned
client ID and `HelloMatches` compatibility (protocol, seed, preset, tick rate, nonempty
SystemConfig identity and resolved preset content hash). Host identities come from the
booted runner session, replacing the two identity fields constructed by
`RuntimeHelloFrom(options)`. GNS retains its port-to-client-slot mapping; Steam retains
one remote slot, client ID 1.

The host's reliable Hello with `client_id = 0` is the admission acknowledgement.
Successful enqueueing admits the host slot and permits `AddClient`; the joiner admits
only after validating the acknowledgement. Until then the adapter suppresses command
and snapshot-ack sends and discards snapshots without updating reconstruction history.
Commands arriving before Hello are discarded without disconnecting or extending the
deadline. Unreliable Hello or acknowledgement frames are rejected. Repeated compatible
Hello frames are consumed as control and may resend the acknowledgement without
registering another client. Malformed control, incompatible identity, send failure,
disconnect and deadline expiry close with specific diagnostic reasons. Received delivery
flags are retained before releasing each sockets message.

`kAdmissionTimeoutTicks = 150` uses elapsed `steady_clock` time at the local 30 Hz
handshake cadence: 150 ticks / approximately 5 seconds, independent of simulation
progress and callback or replication loop iteration counts. The host starts at
connection establishment; the joiner starts when its Hello is successfully enqueued.
Expiry is at elapsed tick `>= 150`. Each admission pump drains at most 32 frames, so
continuous traffic cannot postpone deadline checks. The connection-establishment limit
remains separately 30 seconds. Runtime and soak TCP slots use their separate
10-second `RuntimeTcpHost::kHelloTimeout` steady-clock deadline. This
optional-transport gate does not alter TCP admission or add a TCP acknowledgement.

Hello and user commands share tag `0x01`. Admission validates the complete outer frame
length first: exactly `kUsercmdPayloadBytes = 19` payload bytes (24 total) identifies a
command, even when its tick starts with `LSTP1`. Other frames with this tag must carry
the Hello magic and satisfy `DecodeHello(frame, hello) && EncodeHello(hello) == frame`.
Failed Hello decoding never falls back to command decoding. The shared Hello decoder
requires the complete v4 identity and admission fields; replication admission's
exact re-encoding check rejects trailing bytes.
`DecodeUsercmd` rejects trailing extensions, including those whose outer length was
adjusted to include the extra bytes. Replication protocol 1 and complete LREC1 layout 3
remain unchanged; Hello v4 and diagnostic LREC1 suffix version 4 follow the version
rules above. Hello versions 1, 2 and 3 are rejected. Older optional joiners cannot
admit through commands; new joiners discard older hosts' snapshots until
acknowledgement timeout.

The command-length compatibility audit found one production command encoder,
`EncodeUsercmd`, writing exactly `u64 tick + u32 player_id + 3 * i16 + u8 = 19` bytes,
with no extension path. `ReplicationClient::SendUsercmd` sends those bytes unchanged;
`ReplicationServer::PumpInbound` is the production replication decoder. TCP replication
uses these same endpoints. TCP lockstep instead encodes `InputMsg` through
`EncodeInput`/`DecodeInput` with a separately length-prefixed opaque blob. Desync dumps
write those merged blobs through `ReplayWriter::RecordInput`; replay streams use
`RecordInput`/`ReadReplay`, never `DecodeUsercmd`. Ordinary headless recordings use
empty input blobs. The body fixture encodes each confirmed set with `EncodeBodyTick`.
Legacy replay regression fixtures generate empty or arbitrary opaque blobs with those
replay APIs. Smoke artifact fixtures contain options and result/hash metadata, not encoded
replication commands. No checked-in binary replay/command stream or alternate command
encoder was found. Thus no existing valid command stream requires trailing bytes; opaque
lockstep/replay blobs keep their existing independent length contracts.

Admission regressions run in `common_tests` with both SDKs disabled, using explicit
ticks and scripted paired transports that preserve delivery flags and can suppress a
reliable acknowledgement. Ordinary `NetworkSim` packet loss does not drop reliable
frames and cannot exercise that timeout. The GNS compile probe builds both
`luminumbra_common` and `luminumbra_server_app`, and checks the shared sockets and GNS
mode objects. No CI job enables Steam; its guarded modes still require an SDK-equipped
Windows preview build. SDK declarations and mode implementations remain guarded when
their CMake options are off.

Saves carry no simulation identity. Loading applies the loading process's gates and
tuning; an active-region ledger also persists its own scheduler configuration and cadence
state. With no explicit scheduler override, a loaded ledger's settings become effective.

For v0.3.0-era artifacts, replay headers that recorded a preset-only content hash
are refused before playback when the runtime resolves species records, just like
the earlier expansion from JSON-only to biome/structure dependencies. This is
symmetric: older engines also refuse the expanded hash. Versions 1/2 remain
unsupported. A dependency-free installation with no species directory has no
additional records and retains its former identity. Unbound v0.3.0-format saves
adopt the loading installation's species definitions after roster validation.
Bound saves retain the separate creature identity in the regional ledger.
The optional historical `presetIdentity` metadata check remains a distinct frozen
preset JSON check and is unchanged. No save migration or container-version change
is introduced; pre-v0.3.0 format refusals remain unchanged.

Identity coverage regressions define the expected five simulation gates and every
applied tuning parameter from the configuration/application contract, independently
of the encoder. Tuning-only flag changes at default values are neutral by contract.
Every expected variant and public-setter mutation is returned and asserted to
change identity; the helper never discards an unchanged result. An omitted input
therefore fails coverage, handshake and replay regressions instead of disappearing.

An explicit `SetRegionSchedulerConfig` override (including an explicit default, or
`--sim-budget-profile` scheduler settings) must match all three persisted fields; a
conflict refuses world loading with `Incompatible configuration: persisted region
scheduler differs from explicit override.` It does not install the conflicting ledger or write
the save. A matching override restores the ledger intact. Refusal preserves the saved
cadence/hold history rather than reinterpreting that state under different rules.

When the ledger file is absent, loading starts an empty ledger at the restored clock
with the currently configured scheduler, never compiled defaults substituted for an
override. Every session ledger replacement synchronizes the retained configuration;
creating another persistent or transient world clears region state while keeping those
effective settings. Identity always reads the live ledger after boot/load, so admission
and replay reject differing effective schedulers before advancing a tick. Existing
clock/configuration checks retain their behavior; save and replay layouts are unchanged.

The per-tick world hash, replay start/checkpoint comparisons and simulation-state goldens
remain unchanged. Replay wire bytes change only through the versioned header. Native
verification must exercise TCP lockstep, replay and effective setter tests, existing
save/open regressions, and the established determinism gates.

Both runtime executables accept `--systems-config <path>` for an explicit SystemConfig
JSON override and `--preset-json <path>` for a validated new-world terrain preset.
Paths are relative to the working directory. Missing or invalid overrides fail before
world creation. Server smoke, recording, replay, and lockstep share the resolved
configuration; the client networked smoke also supplies it to its host authority.
Replay and Hello configuration identities come from `GameSession::SystemConfigIdentity()`;
their content identities come from `GameSession::PresetContentHash()`, including species.
Record and replay must receive the same overrides.

Historical determinism pins use `test/fixtures/historical-defaults-off.json` together
with `worlds/atlas/presets-rev6/default.json`. The fixture explicitly disables every
simulation flag and retains the historical render settings. The ladder is render-only
and excluded from the world hash. The frozen preset also preserves the disabled island
mask; disabling simulation flags alone would not restore historical terrain. Shipping
defaults remain exercised by the unpinned headless, moving, and water trace workloads.
Capturing shipping-default absolute hashes still requires native runs.


## Water scheduling and peer refusal

Authority rules revision 24 retains the current configuration identity encoding and
its existing raw global water-scheduler cursor binding. Nonzero cursors contribute
the existing water-cursor suffix to streamed world and water hashes; regional
chunk captures also include the raw cursor in their established regional
projection. Zero retains the existing bytes. Frozen region digests and per-chunk
content projections do not acquire another cursor envelope. Both load entries
restore the saved cursor before subsequent captures or water updates.
Missing cursor metadata in legacy saves still means zero. An absent or replaced
live scheduler refuses capture, save and state adoption.

Callers supply ordered region keys and digests. Capture alone constructs
`authoritative_chunks:v2:` using the same raw cursor as the streamed and named
water hashes, before any reduction by the number of awake chunks. An empty
regional list still carries the cursor. A cursor-only mismatch between valid
water fields reports `water/cursor`. Unknown shapes report `water`.

### Persisted scheduler audit

- The active-region ecology projection includes the world clock, regional ledger,
  field pages and pending ground notifications. The ledger binds cadence, holds,
  completed work, energy ages, water debt and each region's separate water cursor.
  Its empty, initial-allocator projection omits the local anchor until a record
  exists or the allocator advances. That anchor can affect the next proximity pass.
- Scheduled weather hashes the schedule, tick and horizontal anchor. Legacy
  weather hashes its tick, storms and lightning schedule. The water resize
  cursor is transient and deterministic authority starts resize work at zero.
- Opt-in owner continuation persists `stream_tick` for moving anchors. The heavy
  continuation comparison checks this field separately. Ordinary world and
  checkpoint hashes have no independent contribution from that counter.
  Revision 24 keeps both the owner comparison and empty-ledger conventions intact.
- The [isolated biped save](@ref player-controller-save) calls
  `ComputeBodyIdentity` with the effective simulation values. The encoder
  appends the domain `body-controller:`, precision-tagged controller version,
  policy epoch and the SHA-256 hex digests for profile, rig, items and
  modules in that order. The module digest includes the motion parameters,
  standing shapes and sorted frozen collision and traversal inputs of the
  isolated host. Production identity omits this suffix. Regional
  revision 24 and nonregional revision 20 cover both controllers.

A mismatched Hello is terminal before simulation, input admission, checkpoint
comparison or replay publication. Pending connected handshakes and transient send
refusals remain retryable without duplicate Hello transmission. This changes no
Hello, checkpoint, replay or configuration layout.
