# Regional water continuation

Enabled `sim.active_regions` configurations select elapsed foliage consumers,
fixed-tick regional water and shared simulation-host integration in production.
Clients, servers and replays use the same profile under authority revision 27 with active regions and 22 otherwise.
Native qualification remains pending for v0.3.2 (in preparation).

## Planning and execution

The planner consumes a bounded participation snapshot selected from simulation
anchors, physical sources and generated waterfall crests. Residency does not define
that simulation horizon.
Only funded columns may read committed payloads or generate terrain. Missing or
frozen owners are sealed, and parking pressure can defer the entire opportunity.
Planning leaves chunks, debt and cursors unchanged.

The shared pure waterfall detector surveys the default 768 m half-extent lattice
at 4 m spacing. Its full site vector supplies sorted, unique packed Y=0 crest
columns, cached once per generated seed and terrain parameters, independent of edits.
Admission appends anchor rings in input order (each row-major), explicit sources
in input order, then crest columns in ascending packed-id order. Every column
requires a present, non-Frozen ledger owner. Invalid crest columns are skipped.
After that gate, crest entries consume the remaining `256 - sources.size()` slots;
explicit sources retain priority, and duplicates consume slots before the final
sort and unique. Boot projection and simulation ticks use this same crest list.
A fresh regional boot settles every selected column as far as its funded windows reach,
but readiness requires initialization only of columns that the anchor rings, explicit
sources or executed work selected. A column selected solely through the crest list can
leave the active set during boot, so it is counted separately and never fails readiness.

Each admitted owner has a canonical candidate order. Budgeted preparation can
initialize or resize a selected grid; kernels and seams consume the same bounded
cell budget. Source input is captured before execution, checked for representable
integer conversion and sorted canonically. Physical sources use
`FlowingWaterSourceComponent`; irrigation uses the distinct u16
`WaterSourceComponent`. A physical source component does not acquire a new plant
serialization or hash binding through this integration.

Shared faces retain canonical positive-X or positive-Z orientation. Both owners'
persisted cadence phases must admit a cross-owner face. Reservations fund both
endpoints together and seal unfunded faces. Same-owner pairs consume funded owner
windows. The planner rotates eligible pairs and cross-owner faces under its
existing conditional service rules. Changing eligibility or available funding
provides no unconditional starvation bound.

Grant accounting is separate from completed work. Unselected grants retain their
Q32 debt under the current allocator policy. Completed work counts only actual
preparation, kernel and face work, including both endpoints of a same-owner face.
A larger grant never repeats rain, source injection, damping or sleep advancement
on a selected interior in the same opportunity.

Both water paths capture depth before the first accepted spring injection.
After the last seam they compare the final depths to that baseline, so a
spring filling a depression counts as activity even without redistribution.
A change greater than one millimetre advances the mesh counter once. The
fifteenth such tick invalidates the mesh. A fully cancelled injection leaves
the counter unchanged and advances calm time once. Regional changes to the
mesh and sleep state publish with the staged water and ledger, or roll back
together. Interiors without a spring retain their existing calm calculation.

The approved allocation policy credits proportional awake candidate demand in
Q32 units, distributes fractional remainders by remainder descending and region
key ascending, then services post-credit debt in a fixed descending order with
region-key ties. Scheduler priority does not replace this ranking. Serviceable
demand caps new credit; unused grants retain debt, and zero-candidate, sleeping
or frozen owners retain their existing registers when no work is admitted.

The `RegionalWaterCadence` regressions qualify the existing policy with this
bounded matrix; native execution remains pending:

| Coverage | Inputs | Checked result |
| --- | --- | --- |
| Budget and preparation | Resolutions 8/16/32; zero, subwindow and whole-window budgets; initialized, uninitialized, resized and unready grids | Independently counted preparation, interiors and both seam endpoints stay within the global cap; unready owners defer |
| Paired seams and sealing | Same-owner pairs; cross-owner awake/sleeping endpoints; all sleeping, frozen, off-phase and absent-due controls | Both endpoints are funded together; sealed owners retain volume, water state, debt and cursor |
| Ranking and continuation | Unequal candidate demand, carried and fractional debt, key ties, maximal cursor, zero and excess funding; resident, source and due permutations | Independent integer credit/service oracle and canonical plans agree before and after existing ledger encode/decode |

## Validation and publication

The checked kernels reject malformed depth, bed, momentum and mirror shapes
before live mutation. Source, interior and seam additions check representability.
A transaction stages only participating water and sparse ledger patches; it
validates the whole plan before publishing chunks, revisions, mesh invalidations,
cursors, debt and completed work. A failed plan preserves prior published state.
Repeated or backward transaction ticks refuse. The host profile executes this
work at a fixed simulation boundary and restores saved continuation without
elapsed-time catch-up.

Durable indexed reads use the current strict validation and retain the distinction
between absent authority and a read error. An error cannot fall back to generation
or the permissive legacy missing-flux repair. Existing snapshot transactions commit
the current chunk, plant, field, ledger and metadata members together. Current
metadata, manifest, journal, plant and ledger versions remain unchanged.

## Fresh legacy river boots

With active regions disabled, the first uncapped water pass seeds basins and
channels and builds the spring masks. Once initialization finishes, the presence
of a positive river source selects 216 more passes. Finite hydrology, rain,
evaporation, explicit sources and incomplete initialization retain the 240-pass
budget. The 120-pass sleep interval, seam transfers and live cadence are unchanged.
Loaded water skips this work. Regional water keeps its funded windows.

During legacy boot with perpetual hydrology and no rain, dry land with a
complete zero spring mask and zero momentum can skip the interior flux solve.
Every donor has zero depth. These cells still count towards the work budget,
refresh their surface heights, participate in seam transfers and advance sleep
counters. The next pass checks depth and momentum again.

The controlled legacy server smoke uses seed 1337, the default preset, surface
and collision radii of 1 and 30 ticks. At the old cutoff, springs added 389,904
millimetres of summed cell depth and sinks removed 340,039 in the last pass.
Depth still changed in 748 awake chunks without springs. A global volume
threshold can obscure local changes, and ignoring spring chunks alone would
still leave active neighbours.

| Headless workload | Passes including initialization | Awake at exit | Cells stepped |
| --- | ---: | ---: | ---: |
| Seeded rivers, revision 15 | 241 | 1,801 | 61,998,400 |
| Seeded rivers, revision 16 | 217 | 1,782 | 57,321,024 |
| Rivers disabled, both revisions | 241 | 200 | 39,603,904 |

The smaller `WaterDeterminism.BootRiverPresetMatchesForcedFullPreparation`
fixture caps streaming at radius 6. It first meets its 107-awake ceiling on
pass 215. At pass 217 it has stepped 4,135,232 cells. Continuing the same
world for 24 passes must reproduce the revision-15 water snapshot exactly,
with the volume difference accounted for by sources and sinks.

## Foliage and compatibility

Existing foliage pages store soil and irrigation in exact one-metre integer legacy
units, with 16-by-16 cells per page and bounded page counts. Existing field-page
sections 5 and 6, persistent plant identities and owner stamps are retained.
Due growth and bounded resume acknowledgement use the current staged consumer
implementation and its replay limits. Soil, irrigation and decomposition keep
the current region admission gates. Irrigation seam exchange samples prior-state
flux and applies paired transfers limited by current donor moisture and recipient
capacity, preserving their combined quantity.

Authority revision 12 (issue #1522) covers the regional water residency changes that land
under it: the window around each simulation anchor widens from 3x3 to 5x5 columns and
detected waterfall crest columns are admitted alongside explicit flowing-water sources;
page bytes keep their format.

Revision 15 (issues #1387 and #818) lets distinct colocated infected plants contribute
disease pressure while excluding the receiving entity itself. Existing soil grids keep
regenerating toward baseline with no feeders; existing regional soil pages retain staged
publication and rollback. The page file format is unchanged. Revision-14 enabled recordings
(`458db7209241a996`) and off identities (`c9bde1ac55e9be1f`) are refused by admission.

Revision 16 (issue #1592) changes the fresh legacy river boot budget above.
Peer and replay admission reject revision-15 identities in both modes.

Revision 17 covers persistent creature ownership, regional travel and promotion,
and the full persistent ecology projection. Peer and replay admission reject
revision-16 identities (`2f9b14f07886cb10` enabled, `5fd11664db9fcaad` off).

Revision 18 adds distant creature admission for active regions and leaves water
scheduling unchanged.

Revision 19 (17 without active regions) requires the checked capture to encode
the global water cursor once per projection, even with reused region digests.
Checkpoints compare the water field independently of the composite. The cursor metadata and the byte encodings of valid world hashes stay unchanged.
The same revision removes streamed residency from idle ledger retention for active
regions. Storm centres in the active-region weather
scheduler advance in binary64 with a deterministic dither, so slow game-hour storms keep
drifting at large world coordinates. Revision-18 enabled recordings (`c77b015c7d1db61a`)
and revision-17 enabled identities (`76ed4b4f10779f45`) fail admission.

Revision 20 (issue #629) adds stable plant persistence in both region modes (revision 18
without active regions) and leaves water scheduling unchanged. Revision-19 enabled
recordings (`817f21186553d7c7`) and revision-17 off identities
(`55226f4e073e8f0c`) fail admission.

Revision 21 (18 without active regions) adds creature tier selection, coarse steps and
controller continuation, and leaves water scheduling unchanged. Revision-20 enabled
recordings (`85ad75eb0241b724`) fail admission.

Revision 22 (19 without active regions) measures water activity from before
source injection. Regional settlement also uses edited terrain. Revision-21 enabled
recordings (`150e44861315f399`) and revision-18 off identities (`da1805258fa4487b`)
fail admission.

Revision 23 adds prop container state hashing and replication with active
regions and leaves water scheduling unchanged. Revision-22 enabled recordings
(`20d5aab174fec48e`) fail admission.

Revision 24 (20 without active regions) adds layered cave contacts and leaves water
scheduling unchanged. Revision-23 enabled recordings (`0a43814eb2168d0b`) and
revision-19 off identities (`b796dfbcb733780a`) fail admission.

Revision 11 (issue #1514) replaces the regional weather producer with slow,
spatially coherent lattice noise and gates Snow on the cold season; page bytes keep their
format. Revision 10 (issue #1331) applies in both region modes. Crop births
check farming admission before allocating identity, and refused births leave the
parent unchanged; senescence completes only after child creation. Recovered plants
can cross the infection threshold again while retaining acquired resistance.
Legacy one-tick and elapsed consumers share these rules. The canonical configuration
hash retains ASCII `regional-cadence:v1:` after the calendar only for enabled
active regions. Enabled defaults identify as `bf6db63ff12b73ff`. Off defaults
identify as `9efc075f55a44727`. Earlier enabled identities `342142f30fc7d753`,
`458db7209241a996`, `d927d41f80a63381`, `8f3c209a22e1ba6c`, `b371f110a92c82ef`, `a281d995a5f63702`,
`c1cfd4e42aa58f8d`, `bf48b15682a969bd`, `45664f7615d96904` and `e036440a9367a6d2`, and off revision-8 identity
`bafe22eabc5fc385`, refuse peer and replay admission before advancement. Existing
replay envelopes, checkpoints and Hello fields carry the changed identities
without a codec change. World, water, foliage and field state projections are unchanged.

Save metadata and manifests require [authority rules revision 24](@ref simulation-authority-compatibility).
Admitted saves resume from existing owner stamps, field sections, water grids,
Q32 debt and cursors. Invalid continuation still
refuses before adoption. Water resumes at the restored clock without catch-up.
The explicitly disabled path retains the legacy consumers and water policy.
The parameterised 3,600-tick budget parity coverage retains its existing
three passes per region mode; it is not duplicated in sanitizer shards.

The following regressions cover the continuation boundary.

| Regression | Boundary pinned |
| --- | --- |
| `RegionalCadenceIntegration.ReopenPreservesNextDueWindow` | Production-profile save/reopen in Reduced and Frozen states; subsequent due sets, prior ticks, schedule digests, plant snapshots and field pages match uninterrupted execution through thaw |
| `GameSessionHeadlessWorldTest.RegionalCadencePendingReplayRefusesSaveThenReopens` | A 64-tick cadence with a plant and sparse soil page refuses saves and replacement loads while history is pending, preserves existing disk members, then matches continuation after bounded replay publication and reopen |
| `RegionalWaterCadence.ReopenPreservesCursorDebtAndSealedMass` | Four 8-by-8 grids retain integer depth, bed, momentum, mirrors, sleep state, Q32 debt and cursors through indexed save/load and subsequent funded work; the frozen neighbour stays sealed and total mass is conserved |
| `ReplayModeAdmission.RegionalCadenceRejectsIncompatibleAuthority` | Current production recordings remain readable and admissible in the existing boot envelope; historical identities and mismatched authority descriptors refuse before world boot or artifact replacement |

These cases pin existing LMR payload version 2, indexed metadata version 3,
ARL1 version 3 when debt is present, and LREC boot version 5. They do not extend
those codecs. Pending replay is an explicit refusal boundary: its staged registry,
history and publication state are not a durable queue. A request to save that
in-progress work would require a separate durable-state design and compatibility
review. Successful reopen comparisons cover completed publications with the same
sampled inputs and subsequent commands; they do not establish equivalence for
unsaved runtime-only participants or historical environmental replay.

Save encodings and disabled-water byte checks remain unchanged. Revision-pinned
identity and replay expectations require native qualification under revision 24. Broader
native correctness and representative-world telemetry remain separate evidence
requirements for issue #138.

The added diffusion regression compares measured and unmeasured solver evolution
against an independent integer-indexed reference with exact floating-point bit
comparisons. Telemetry sums repeated stage visits within one host tick while
retaining the independent work-item trace. These changes introduce no authority
state. Native replays, sanitizers, performance qualification and cross-platform
execution still require the normal native gates.
