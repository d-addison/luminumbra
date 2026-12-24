# Active-region ledger and scheduler

The host ledger implements the persistent-active scheduling foundation in
[distant-world.md](distant-world.md). It is gated by the existing
`sim.active_regions` switch, enabled in compiled and packaged defaults for
v0.3.0. Explicitly disabling it retains the legacy simulation periods and hash
behavior. Budgets remain unlimited in shipped configuration. Landed consumers
include ground objects, regional fields/weather/scent/energy and regional
foliage/water; the active-region gate selects fixed-tick water and scheduling based on
simulation ownership.

Indexed authority durability and rehydration are implemented, with native qualification pending.
Durable completed work and ground-object continuation, durable regional fields/weather/scent/energy
and regional foliage/water continuation (issue #242) are implemented for v0.3.2
(in preparation), with native qualification pending.
In v0.3.3, active regions select idle eviction independent of streamed
chunks and fixed-tick regional water by default, with profiling deferred to
v0.8.0 under [issue #610](https://github.com/d-addison/luminumbra/issues/610).
Disabling active regions also disables regional water. The dedicated server autosaves
every five minutes; this does not qualify those continuation consumers.

## Shared simulation identity

The ledger owns a shared allocator for plants, creatures and ground objects under issue #629. Plants use it even when `sim.active_regions` is disabled.
IDs occupy `[1, 2^63)` with next cursor `[1, 2^63]`, zero invalid and `2^63` exhausted. Allocation and reservation take O(1) work and extinction never resets the cursor.
A mandatory `luminumbra.plants.v2` envelope persists that cursor even for zero plants and replaces the v1 payload and sidecar. Pre-v2 saves are refused while an absent world bootstraps normally.
The envelope cursor and saved ledger allocator TLV must agree, while in-session adoption retains the greater live/saved cursor and checks incoming IDs against preserved authoritative residents before mutation.
For issue #137, authority revision 16 persists admitted kinematic creatures
and their references across reloads. Runtime-only spawns still receive new
incarnations. See [Creature entities](creature-entities.md) for the supported roster.
The plant field inventory in [the distant-world guide](distant-world.md) defines the codec and hash inputs. The same inventory applies in both region modes.
Plant seeds, ordering, hashes and session persistence change together under `kAuthorityRulesRevision` 19. Replay admission checks the resulting configuration identity before advancement.

## Activation and ordering

Keys are signed persistence region coordinates: floor(world X / 512),
floor(world Z / 512), bounded to [-32768, 32768) by the existing packed chunk
identity. The fixed 512 metre XZ disc intersects the region's closed square;
edge tangencies count, corner squares outside the circle do not. Vertical
position and adaptive streaming radii do not affect membership. Regions survive departure until the 108,000-tick idle retention check evicts an
unowned, unedited, unpinned, unpopulated record with no water cursor or durable
extension state. The host's last walking feet position is stored
as an optional anchor and restored before ticking. Camera movement and noclip
updates cannot replace it. Replicated server avatar positions are supplied at
the host tick boundary; avatar persistence remains outside this slice. An absent
replicated list selects the single-player fallback; an explicitly empty server
list visits no regions, even when the ledger holds a local anchor.

Voxel edits notify each modified chunk's region. The game has explicit
`NotifyGroundObjectEdit` and `PinActiveRegion` entry points; ground-object
records and simulation are not introduced here. Edit and pin requests set a
persisted pending-wake bit, consumed on the next host tick. Proximity or a pending
wake directly selects full active cadence, including a thaw from frozen; that
is one transition, with no intermediate simulated step.

Priority order is pinned, edited, then visited, followed by ascending ticks since
last proximity, then signed X and Z. Budget reduction selects the lowest
priority eligible region, recovery selects the highest. At most one budget
transition is selected per tick; forced wakes and that transition are applied
in forward priority order. Work entries sum region ticks, entity updates, water
cells and page updates before any decisions, saturating unsigned 64-bit sums
rather than wrapping. Duplicate entries are additive and order-independent.
An unknown region in work input is an error. Work is supplied by the host, never
by timers or streaming telemetry. No consumer counters are invented here.
The telemetry v2 `events` timer ends after the ordered event drain, before
region scheduling. The server's physics timer ends before anchor submission.
Scheduler measurement remains part of the later diagnostics work; it does not
change the existing telemetry stage identities or units.

Pressure greater than the configured limit increments consecutive over-hold;
otherwise (including equality) it increments under-hold. The opposite counter
resets. Counters saturate at the configured hold. Near regions and pending wakes
reset both. After the hold, active becomes reduced, then reduced becomes frozen
if later pressure persists; recovery reverses those steps after the under-hold.
Queued work makes a host tick incomplete for snapshot purposes: metadata and
world saves refuse until the next simulation tick consumes it. The queue is not
persisted. Every state change resets both counters. Reduced cadence is 2^shift,
with shift in [1, 16]. Phase is the low `shift` bits of FNV-1a-64 over LE i32 X and Z.
A region is due when `(absoluteTick & (divisor - 1)) == phase`; active is always
due, frozen never is. All stamps use WorldClock, with no load-time restart.
Repeated/backward scheduler ticks refuse. Frozen scheduling metadata can change;
its simulation cursor, last-ticked stamp and frozen content digest do not advance.

The session synchronizes the populated flag with admitted creature owners
before scheduling, after movement and births, and at save/load boundaries.
Creatures sharing a region hold it until the final departure. Releasing the
flag leaves every other eviction condition in force, including ambient pages
and completed work. Live runtime-only creatures also protect their current
region through the ownership probe. The optional
[regional wildlife history](creature-entities.md#regional-wildlife-activation)
records first population separately and survives record eviction.

Idle retention probes ownership only for otherwise evictable records. On the first ownership probe that needs it each tick,
the host collects region keys for pending work, plants and live creatures.
Edits protect scheduling history through the ledger even after a chunk is parked,
while pristine or `Loading` chunks alone cannot retain it. Consumed work stops owning
records on the next tick.

Invalid host input never throws out of the session. Non-finite or out-of-range
(outside -2^24 <= x,z < 2^24) walking anchors and ground-object edit positions are
ignored and counted once per refused call, as are pin requests outside
-32768 <= x,z < 32768, while unpinning an unknown region is an uncounted no-op
(observational, never hashed or saved). Invalid replicated anchors, work for
regions the ledger does not know, and visit-time ledger exhaustion are skipped inside the scheduler
and counted in the schedule's `rejected` triple; the schedule digest appends that triple only when
it is non-zero, so valid input keeps its digest.
A scheduler exception, or an edit/pin that cannot be recorded because the ledger is full, is a
fail-stop fault: the failed schedule never mutates the ledger, the simulation clock is rewound to
the faulting tick (whose systems ran), pending region work is dropped, the validation ceiling is raised
to that tick, and every later tick returns zero. The server saves and exits with status 3, even when
the fault comes after its last tick, or with status 1 when only that save failed, the client saves
and quits, and replay recording aborts without a schedule trace. A faulted session can
be saved and the save loads cleanly. A failed `load_active_regions` clears the world and restores the
previous ambient anchor.

`BoundedRegionResumeHook` defines an opt-in interface receiving region key,
freeze tick, resume tick and bounded elapsed ticks. `resume_window` clamps elapsed
ticks to both the system's explicit cap and one WorldClock calendar day; it
refuses a resume before freeze. New calendars cap at 162,000 ticks (90 minutes),
while imported calendars retain their recorded day, including 36,000 or 216,000
ticks. The daylight fraction changes solar phase without changing this elapsed
cap. ARL1 bytes and timestamps are unchanged; no callback consumer or catch-up
is installed.

## File and compatibility

The record is `<save>/chunks/region/active-regions.arl`, following the accepted
contract's placement in the region integrity scan. This resolves the slice
brief's conflicting save-root wording in favour of that contract. ARL1 does
not alter LMR1 v2, the world manifest, EFS1, plant payloads, FSD2 v3, or canonical
chunk serialization. Presets now use revision 8 with revision-6 omission
compatibility and frozen packaged-preset fallback. An anchor-only ledger is not a chunk
snapshot: with active regions enabled, the first save with dirty chunks writes all
resident chunks, including clean chunks in other regions. The disabled path keeps
the legacy existing-save query: a plant-only save makes later saves incremental.
Indexed saves use one compound transaction across chunk, plant, energy, ledger and metadata writers, including flag-off sessions writing an already indexed destination.
Ordinary unindexed flag-off saves retain their LMR1 bytes and partial-progress failure behavior.

Indexed metadata uses `container_version: 3` and `snapshotFormat: 1`; every indexed save includes a `luminumbra.persistence.world_manifest.v2` manifest, even without chunks or metadata.
Either envelope witness requires the snapshot index; malformed, unreadable, oversized or future control files refuse admission.
Both indexed and unindexed saves require [terrain generation revision 1](@ref terrain-generation-compatibility) and [authority rules revision 24](@ref simulation-authority-compatibility).
With both markers, metadata v2 and manifest v1 saves, including clock/ledger pairs, load read-only and upgrade on their first indexed save.
LMR1 payload version 2 and the snapshot index schema remain unchanged; older readers refuse the new envelope.
Previously stripped draft saves cannot be distinguished retroactively from valid legacy saves, and fingerprints do not authenticate history.

Journal v6 binds undo, publication and quarantine identities before either POSIX move, retains historical v4 and v5 decoding, and records identity-bound receipts discoverable as `<save>/journal.receipts.<txn_id>.<volume>.<file_id_high>.<file_id_low>` after control-file cleanup; the snapshot index publishes last as the durable commit point.
Before that point, successful rollback restores the complete previous committed member tree and leaves dirty and revision acknowledgements pending.
After that point, cleanup failure preserves the new commit and leaves recovery work.
Failed rollback of any transaction with a previous commit retains the recovery journal and refuses further admission until recovery succeeds.
Initial creation completes admitted snapshot files through the v6 journal before clearing registry identities, while remaining artifact rollback may follow journal retirement because no previous commit exists and the registry retains failed-cleanup evidence.
Rollback and journal retirement refuse foreign occupants and unknown contents; Windows checks the bound handle at deletion and POSIX verifies a quarantined entry before unlinking it.
Journal control records are limited to 16 MiB and snapshot membership to 1,048,576 entries, with overflow-safe admission before allocation.
Receipt phases record namespace completion, a later successful same-volume NTFS file flush qualified by equal known stable identities for artifact and journal, and separate receipt retirement while POSIX repeats directory fsync, with immutable per-path generations starting at zero and advancing only after retirement or explicit reset.
On ReFS, FAT/exFAT, network and unknown volumes, receipts remain retained and durability remains unqualified, including missing artifact or journal identities and serial-only Windows v5 receipts even with recorded flush completion until superseded by a new v6 transaction.
Recovery verifies identities again, refuses removal of foreign and unknown artifacts, and re-deletes resurrected owned names before completing their receipts.
Receipt streams write journal v6 with stable_volume as two unsigned 64-bit words encoding exact Windows volume GUID bits from the verified open handle independent of drive-letter remounts and filename aliases, or POSIX {st_dev, 1}, reserve {0, 0} for unavailable identity, retain v5 decoding, preserve immutable receipt identities across phase records, retain the 16 MiB journal limit, reserve completion capacity before forward publication, and bound save-root discovery by the existing member ceiling.
NTFS abrupt VM reset qualification remains pending in a later native slice.
World-owned v6 removal, publication retirement and recorded staging cleanup use explicit namespace completion, with empty never-committed save-root, chunks and chunks/region directories excluded because they hold no committed state and non-world removals plus ledger staging cleanup excluded and unqualified on Windows under issue #1324.

Removals outside world saves, chiefly deleting a user graphics preset (`user_<slug>.json` through `remove_file_and_staging`), are not covered by the recovery journal or its receipts.
On Windows the directory barrier after such a removal does nothing, so their crash durability is unqualified: after a crash or power loss a deleted preset, or its staging file, can reappear.
Version 0.3.x adds no standalone receipt inventory for these artifacts and keeps the existing removal behaviour; adding one would be a journal format change that needs owner approval.
Client periodic and pressure saves use the same entry, digest and capture-content refusal gate as exit saves.
Region digest operations copy only each region's inputs and admit the index once per operation, invalidating that admission on publication while checking actual region bytes on every read, and water authority synchronization visits only queued dirty chunks.

Clock/ledger pair saves are synchronous and serialize with all persistence writers in
the process. The client calls them during world creation, its main-thread pause-menu
quit callback, and shutdown after the main loop returns. Its explicit persistence
scenario also runs on that thread. The server calls them synchronously from
`RunFixedTicks` autosave, `SaveFullSnapshot` between runs, and `Shutdown` after the tick
loop. Job workers do not call the pair writer. Public persistence APIs permit
overlapping calls with stable caller-owned inputs. A process-wide recursive mutex guards
region read/merge/write, metadata pairs, shared durable writes and empty-record cleanup.
It serializes writers through reclamation and replacement; nested calls retain ownership
until the outer call returns. Independently launched processes sharing one save
directory are outside this ownership contract.

Incoming pairs are validated before either replacement. Forward saves replace metadata
first; rewinds replace the ledger first, preserving ledger tick <= clock tick at every
boundary. Ledger bytes are staged as unique
`<save>/active-regions.arl.tmp.<pid>.<sequence>.<instance>` files with separate durable
`.owner` sidecars, outside the strict `chunks/` and `chunks/region/` scans on the save
filesystem, then atomically renamed into place. A separately mounted region directory
causes replacement to fail across devices; no copy fallback compromises atomicity.
Termination can leave staging debris in the save root; loading ignores it, and every
later ledger save, including an empty-ledger save, attempts to reclaim only staging with
a valid durable ownership record binding its filename, save-instance ID, file and record
identities and world directory. Reclamation holds the shared mutex through cleanup and
replacement, so existing staging cannot belong to another active in-process writer. It
is best effort: unknown or unprovable occupants (including legacy files, invalid
records, substitutions, symlinks and directories) remain untouched and never block the
save, which reserves fresh unique names. Unknown files inside the region directory are
still refused. The POSIX subprocess regression exits after staging and ownership bytes
and directory entries are durably flushed, verifies recovery while both files remain,
and then verifies the next successful save removes the proven pair.

An accepted partial pair can contain an older ledger than its saved clock. The
ledger therefore carries two tick values. The canonical scheduler tick advances
only when the scheduler runs and is part of the hash projection. The validation
ceiling is the latest world time the ledger knows about, bounds every persisted
record stamp, and is observational bookkeeping excluded from the hash.

Session load raises only the ceiling to the restored clock. The canonical tick,
every region record, hold counter, pressure, simulation cursor, frozen digest,
configuration and anchor are preserved, and no scheduler tick or catch-up runs.
Recovery therefore cannot move the hash projection of a state nobody simulated.
Immediate save and edit stamps fit under the ceiling, scheduling refuses any tick
at or below it because those ticks have already elapsed, and the next actual host
tick uses the restored absolute clock. Saving does not raise the ceiling: a save
whose clock runs ahead of everything the ledger knows about stamps a last-save
value above the ceiling and fails its own decode check, which is how an
inconsistent metadata and ledger pair is refused rather than written. The raw persistence reader still exposes the
durable older header for validation and inspection. Recovery tests reload rewind
metadata failures, forward ledger failures and terminated ledger writes into
fresh sessions and save immediately, both unchanged and after an edit.

Absent means an empty ledger, with unlimited scheduling defaults and no saved
local anchor; the host supplies its spawn feet position for a legacy save. Its
ceiling starts at the restored WorldClock tick without executing a tick, so
an immediate edit or pin can be saved before simulation advances.
No old-world migration occurs. Corrupt, truncated, oversized, duplicate,
misordered or inconsistent records refuse with `Corrupt active-region ledger.`
A valid magic followed by a version greater than 4 refuses distinctly with
`Unsupported future active-region ledger version.` Version zero is corrupt.
A save containing the ledger requires `sim.active_regions`; opening or writing
with it off refuses as incompatible configuration. Older engine builds refuse
this file as an unknown region file. Decode failure never changes the destination
ledger. Unknown extension types cannot be skipped and are corrupt.
Version 1 ledgers load with or without frozen history. Their historical digest
values, freeze stamps and canonical bytes are preserved without recomputation.
Without other extensions they retain the version 1 envelope until every legacy
historical digest has been refreshed at a later freeze or its record evicted;
waking alone does not refresh a digest. This avoids declaring legacy digests as
projection 2.
Flag-off legacy saves without a ledger retain their existing load, save and hash
behaviour, with no new files, bytes or hash terms.

All integers are little endian, signed integers use two's complement, floats
are IEEE binary32 (finite, with positive zero as the sole zero encoding),
and the version field identifies the extension set.
The header is exactly 56 bytes:

| Offset | Bytes | Value |
|---|---:|---|
| 0 | 4 | ASCII ARL1 |
| 4 | 2 | version = 1 through 4 |
| 6 | 2 | reserved zero |
| 8 | 8 | canonical scheduler tick; advances only when scheduling runs |
| 16 | 8 | validation ceiling; observational restored clock bound |
| 24 | 8 | work limit; UINT64_MAX is unlimited |
| 32 | 4 | nonzero hold ticks |
| 36 | 1 | reduced cadence shift, 1 through 16 |
| 37 | 1 | local anchor present, 0 or 1 |
| 38 | 2 | reserved zero |
| 40 | 12 | local walking feet X, Y, Z; all zero if absent |
| 52 | 4 | record count, at most 1,048,576 |

Each record is exactly 104 bytes, sorted uniquely by signed X then Z:

| Offset | Bytes | Value |
|---|---:|---|
| 0 | 8 | i32 region X, i32 region Z |
| 8 | 1 | flags: visited bit 0, edited 1, pinned 2, populated 3; others zero |
| 9 | 1 | state: active 0, reduced 1, frozen 2 |
| 10 | 1 | cadence shift: zero when active, configured shift otherwise |
| 11 | 1 | pending wake, 0 or 1 |
| 12 | 4 | derived cadence phase |
| 16 | 40 | u64 first active, last proximity, last edit, last ticked, frozen at |
| 56 | 8 | u64 last save (observational) |
| 64 | 8 | u64 last decision tick |
| 72 | 8 | u64 per-region pressure |
| 80 | 8 | u32 over-hold, u32 under-hold |
| 88 | 8 | u64 water cursor |
| 96 | 8 | u64 frozen simulation content digest |

Version 1 has no extensions. Versions 2 through 4 use the same header and records, then
a LE u32 `ext_len` followed by exactly that many extension bytes. Each extension
is a TLV: LE u16 type, LE u32 value length, then the value bytes. Types must be
strictly ascending, with no duplicates; unknown types, truncated values and
`ext_len == 0` are corrupt. The historical v2-only contract declares type 2,
`digest_projection`, with a one-byte value of 2. A value greater than 2 refuses
with `Unsupported frozen digest projection.`; a lower value is corrupt.
The encoder includes this declaration whenever a record is frozen
or retains a nonzero freeze stamp or frozen digest, including after waking,
provided no legacy historical digest remains. A version 1 reload conservatively
treats all historical digests as legacy, including any refreshed before saving.
The encoder emits version 1 when the extension set is empty, version 2 when
type 2 is the only extension, and version 3 whenever any of types 1 (persistent
id allocator), 4 (energy ages), 5 (water debts), 6 (completed work) or 7
(foliage completion) is present without a creature binding. A type 3 creature
binding selects version 4, which also permits type 8 population history.
Readers retain historical extended-v2 compatibility and refuse envelope
versions above 4 as future formats.
The frozen projection declaration belongs only to the persistence envelope
and adds no canonical hash term.

The footer is one LE u64 FNV-1a-64 checksum over every preceding byte, including
the extension length and TLVs (offset basis 14695981039346656037, multiplier
1099511628211). Total length must be exactly 56 + count * 104 + 8 for version 1,
or 56 + count * 104 + 4 + ext_len + 8 for versions 2 through 4. Files are capped at
109,051,979 bytes before allocation. No trailing bytes, padding, native structs,
section omission or alternate encodings are accepted. Stamps cannot exceed the
validation ceiling, counters cannot exceed the hold or both be nonzero, phases
must match the region key, and a frozen region's last
ticked stamp precedes its freeze stamp. The ledger tick cannot exceed the saved
WorldClock tick, and the canonical tick cannot exceed its validation ceiling.
Configuration is stored and hashed with the ledger rather than
read from an unrecorded machine-local budget.

Frozen content is supplied at the transition by merging authoritative lod-0
chunks by id, with live chunks taking precedence over parked chunks, then durable
region records carrying the sticky edited flag. Live and parked inputs must have
`LoadedOrEdited` provenance and must not be in `Loading` state; exclusions apply
before merging, so these inputs cannot shadow authoritative content. Durable
edited records contribute in every serialized lifecycle state, including
`Loading`. Durable pristine records are regenerable caches and never contribute.
Residency and save history cannot change the result. The provider uses a dedicated
`region_content_v2` projection in chunk-id order: identity,
authoritative terrain (SDF, heightmap and materials, distinguished from generated
terrain by the persisted `terrain_authoritative` boolean in indexed `water_state`),
integer water depth/bed/flux, water initialization,
resolution and solver sleep/threshold state. Lifecycle state/state_value,
collider flags, render meshes/bookkeeping, transient dirtiness, far render
records, compression and container envelopes are excluded. Legacy hashing and
serialization are unchanged. Later durable per-region systems must extend that provider
with a declared canonical projection before consuming the scheduler.

## Hash and replay

An empty ledger contributes no hash section. Otherwise ASCII
`active_regions:v1:` precedes the header bytes starting at offset 8 and ordered
record bytes, omitting the validation ceiling u64 at header offset 16 and each
last-save u64. The file magic, version envelope and footer are absent. This
contribution follows the existing clock bytes within
the existing ecology fold. The outer composition remains
`chunk|wind|weather|aether|scents|ecology|plants`. Storage paths and transaction
generations are not ledger fields and never enter this projection.

The per-tick digest is FNV-1a-64 of ASCII `region_schedule:v1:`, LE u64 absolute
tick and summed work, LE u32 region count, then priority-ordered records of LE
i32 X/Z, u8 resulting state and u8 due, followed by LE u32 transition count and
ordered transitions of LE i32 X/Z and u8 previous/resulting state.
The enabled replay trace carries the digest outside unchanged LREC1 checkpoint
and container bytes. No trace file or artifact key is emitted with the switch
off. Schedule trace validation refuses missing, corrupt or future traces on an
enabled replay; details are specified alongside its implementation below.

The replay companion is `<recording>.regions.json`, with exact keys `schema`,
`ticks`, `checksum`. Schema is `luminumbra.region_schedule_trace.v1`. Ticks is an
array of exact `{tick, digest}` objects, consecutive unsigned ticks starting at
1, with a 16-character lowercase hexadecimal schedule digest. Checksum is the
existing StableChecksum of the compact sorted-key JSON object containing schema
and ticks alone. Writers append one LF and use binary streams. Readers limit the
file to 96 MiB and the roster to 1,000,000 ticks, require the exact replay tick
count, and reject unknown keys, invalid digests and checksum mismatches as
`Corrupt region schedule trace.` Absence is `Missing region schedule trace.`;
a higher numeric schema suffix is `Unsupported future region schedule trace
version.` An off replay with a companion refuses incompatible configuration.
Finalizing a disabled recording removes any previous companion at that path;
a filesystem removal error makes recording fail and reports the path and cause.
The sidecar is diagnostic replay evidence, never a save member or world-hash
input. Recording and playback emit and verify one digest after each host tick;
LREC1 payloads and checkpoint fields are unchanged.

## Verification fixtures

`test/fixtures/active-regions/devel-off/r.0.0.lmr` and its adjacent
`world-manifest.json` are exact bytes captured from origin/devel at
f2895388cd14fda8591ed571f87c0ffe026db15d. The fixture is a default-off seed-1337
session after seven ticks, with one adopted idle chunk at (0,0,0), height samples
8, 8.5 and 9, and a dirty voxel flag. The test compares its composed world hash
against an independently assembled session in the same build, without the disabled
region calls or the save operation under test. The metadata byte-layout oracle is
`ExplicitlyDisabledKeepsLegacyMetadataBytesAndTickZeroLoad`. Creation timestamps
come from the session under test. Missing or changed fixture bytes
fail the exact-byte test; these fixtures are never installed as runtime data.
Each indexed manifest includes the terrain generation revision and the authority rules revision, and uses the v2 manifest schema.
The historical files remain unchanged and each fixture stores its new plant, manifest and index bytes in the `v2/` subdirectory.
See [world format compatibility](engine-guide.md).

`test/fixtures/active-regions/devel-off-plant-edit/` is a second exact-byte
oracle captured from the same origin/devel commit in this worktree. A seed-1337
session first saves only a plant roster, then retains idle chunks at (0,0,0)
and (32,0,0), dirties only the former, and saves again without advancing a tick.
`DisabledPlantRosterThenMultiRegionEditMatchesDevelHashAndExactSaveBytes` checks
the plant roster, `r.0.0.lmr`, manifest and snapshot index against the fixture,
with no `r.1.0.lmr`. Independent expected sessions contain the plant roster and
respectively two live chunks or just the dirty saved chunk, without executing the
save/load sequence under test. Their hashes are computed in the same build.
`hashes.json` retains the historical capture values; it is not a save member or a
portable hash oracle. Missing or changed fixture bytes still fail the tests.

### Moving-anchor field diagnostics

`regional_field_evidence --diagnostic-pressure --out <packet.json>` writes a
seed-1337 axial 20,000 m packet with scheduler work limit 10, hold 2 and reduced
shift 1, recording four ticks at each 128 m stop through the production session activation path using the
local walking anchor and no replicated roster with ambient page updates supplying
completed work and pressure, with the JSON packet written separately from
production logs.
`regional_field_evidence --shipped-settings --out <packet.json>` retains the
shipped scheduler limits for separate simulation-only tick and save/load timing
observations with field capture outside the tick timer and unrelated water, rain, event and energy work
disabled in this empty-world fixture.
The packet records walking anchors, schedule and authority digests, due owners,
completed work, owner states, physical page masks, exact frozen-owner byte checks
and exact field/ledger equality on reopen and two continuation ticks.
`python3 -I -B tools/perf/field_page_evidence.py <packet.json>` validates per-owner
mask counts and consecutive over-limit holds for pressure proof and
`--measurement` also accepts shipped-settings observations without requiring
freezing.
`RegionalFieldEvidence.ShortRouteRecordsActivationFreezeAndReopen` covers a
2,048 m route in the existing common test target and `FieldPageEvidenceContract`
checks synthetic refusals, while the full-route executable is outside CTest.
Native route qualification, representative-world performance, paired oracle
artifacts and client quit/reload evidence for issue #136 remain pending.

### Historical ambient hash portability investigation

The historical world-hash literals encode the ambient fields' selected FastNoise
instruction set. At the time of the terrain-consumer investigation, terrain used `NewWorldNoise`
with an AVX2 cap; wind, weather and aether used automatic CPU dispatch. With identical GCC ASan objects,
changing only the diagnostic dispatch from native AVX-512 to AVX2 reproduces every
reported CI value:

| State | AVX-512 | AVX2 |
| --- | --- | --- |
| Seven ticks | `a088c112ee5c428f` | `95c493661166ef9a` |
| Plant edit, live | `f4caef7e08157d8b` | `8570c9cd10372b20` |
| Plant edit, loaded | `993b7f0b151dc6c3` | `f3b4b51bad5cbbf8` |

Only `wind`, `weather` and `aether` move. `chunk`, `scents`, `ecology` and `plants`
were identical. The investigated ambient implementations, their headers and vendored FastNoise
were byte-identical to the fixture's devel commit. A standalone probe compiled from
that commit's ambient sources reproduces the same component hashes for both
instruction sets. This is a pre-existing cross-CPU determinism gap in ambient
fields, outside terrain's pinned dispatch, rather than an ASan-induced region
regression. An identical runner image does not guarantee identical CPU features.
The dispatch-only reproduction establishes the cause of these failures without
relying on uninitialized memory or pointer ordering.

That terrain-consumer change left ambient runtime behavior unchanged and did not resolve
cross-CPU ambient hash equality. These persistence tests use expected sessions computed in
the same build, retain the exact devel save bytes, and print all seven actual and
expected component hashes on mismatch. Diagnostic sources, component values,
compiler commands and predecessor source identities accompany the campaign receipt
under `ci-investigation/`.

The subsequent ambient dispatch repair
caps both FBm and Simplex nodes in all three ambient systems at terrain's x86
AVX2 ceiling, preserving lower-ISA fallback and native non-x86 selection. Its
Debug/Release controls and native qualification retain their own source identities;
the historical table above is not relabelled as post-repair evidence. Integrated
and native acceptance remain tracked by [issue #163](https://github.com/d-addison/luminumbra/issues/163).
The wind input-padding defect tracked by [issue #173](https://github.com/d-addison/luminumbra/issues/173) was fixed afterwards on devel (df8a6716, e9b122e5); the evidence above is unchanged and pre-dates that fix.
Here “afterwards” refers to the investigation: both fixes were included in the ledger merge.

`RegionRecordingOverwrite` runs the shipping recorder/player with
`--test-streaming-radius-cap 1` on every invocation. This diagnostic option applies
the existing streaming cap before boot; zero is the default. It is not serialized
in LREC1, so capped diagnostic recordings must be replayed with the same option.
The ordinary `--radius 1` only bounds the initial horizon: subsequent streaming
previously expanded the test to 4,459 chunks, exceeding even its explicit
600-second CI timeout. The cap bounds the ongoing wanted set while retaining both
tick-30 checkpoint roundtrips, all 30 enabled schedule entries, disabled companion
removal and the failed-removal assertion. Each subprocess has a 45-second limit;
the test registration allows 240 seconds for all five subprocesses and cleanup.

The campaign receipt is a local build artifact at
`build/campaign-archives-20260907/slice-C2/receipt.json`, containing branch, head
commit, changed files, added tests, both ctest totals, before/after fixture hashes,
and deviations. Its absence means the slice has not supplied completion evidence;
malformed or unknown receipt fields do not authorize acceptance. It is not read
by the engine and does not change save or performance artifact schemas.

For an enabled saved session that has scheduled ticks, client player construction
also restores the ledger's walking feet before accepting another walking update.
This prevents a saved noclip camera/spawn position from replacing the restored
simulation anchor on the first frame. Initial player construction and all
feature-off calls retain the existing spawn convention. Replay divergence uses
the existing artifact's `divergence_section` value `region_schedule` when a
companion digest differs; this adds no field or off-path bytes. The heavy oracle
compares canonical ledger bytes as part of its enabled authoritative equality.

If shared Git metadata is read-only, the receipt retains the actual assigned
branch's `head_commit`, separately identifies `prepared_commit`, and records
that the branch was not advanced. In that case `slice-C2.bundle` and
`slice-C2.patch` beside the receipt carry the prepared commit (one parent at the
recorded base, with a plain imperative message). These are standard Git bundle
and format-patch artifacts, not engine inputs. Absence supplies no commit;
corruption or an unsupported bundle version is refused by Git's bundle verifier,
and a patch with invalid context is refused by Git's patch application. Neither
artifact grants permission to alter another checkout.


## Snapshot decoding and peer admission

Plain JSON terrain snapshots stream SDF and heightmap samples into native float arrays while retaining the existing snapshot schema, record encoding and serialization bytes.
Duplicate terrain keys and noncanonical containers use the legacy decoder with its last-key-wins semantics, and both paths reject boolean samples consistently across all four float arrays.
Snapshot publication follows complete record validation, preserves serialized insertion order and leaves no partial world on refusal.

A terminal Hello refusal prevents later inputs, checkpoints, replay output and simulation ticks while draining received frames under the existing receive budgets.
A connected peer with no Hello yet or a transient send refusal can retry, and a successfully sent Hello is not transmitted twice.

Authority rules revision 24 (20 without active regions) rejects older peers and replays in both region modes and preserves the raw water-scheduler cursor binding.
Both world load entries restore that cursor, including empty and below-budget worlds whose later continuation can depend on its unnormalized value.

## Regional continuation compatibility

The [regional continuation implementation](regional-water-continuation.md) retains bounded foliage pages, persistent plant identities, due growth, capped resume acknowledgement and conserving irrigation seam transfers.
Enabled active regions select fixed-tick regional water in clients, servers and replays.
The current transaction planner validates immutable inputs, funds preparation and seam reservations, and publishes only completed work without elapsed-time catch-up on restore.
Revision 24 requires an authority marker in save metadata and manifests and retains existing hash bindings, payloads, replay, checkpoint, Hello and configuration layouts.
