# Deterministic work budgets

Issue #396 gates work items on the existing standard CI lanes. The reviewed
ceilings are in `test/fixtures/deterministic-work-budgets.json`. Native fixtures
compare every named counter with its ceiling and report observed and limit
values. Missing or extra measurements fail. No duration, timestamp query, frame
rate or GPU timing enters the comparison. Changing a ceiling requires reviewing
that data file; the tests do not learn or rewrite limits.

`DeterministicWorkBudget` is registered through `common_tests` in
`test/CMakeLists.txt`. The foliage workload and stale-result regression are in
the existing `FoliageRebuildTest` fixture in `pass_context_test`. Both targets
already participate in standard CTest discovery on Linux, MSVC and UCRT64.
The hidden-window fixture uses the existing software GL setup and context lock.
There are no new runners, labels, timeouts or capacity requirements.

## Workloads and units

The foliage workload presents nine supported columns, moves the camera across
a signature cell, edits one support column, and then holds the camera still for
eight steps. It runs both CPU fallback and compute scatter. Readback and input
hash evidence are off, as in normal presentation. Nine columns require three
steps at the existing four-column admission rate. The test requires a nonempty
instance set, real upload work on movement/edit, one invalidated column on edit,
and a completely drained backlog before idle. Idle upload bytes and hash bytes
must each equal zero.

Foliage counters count dirty columns sampled, individual surface samples,
uploaded bytes, transfer operations, copied bytes, hashed bytes, deferred
columns and positive backlog growth per step. GPU input uploads count actual
nonempty buffer transfers. Combined column/slot metadata and adjacent dirty-slot
batches keep the nine-column workload within four operations per step; camera
movement with unchanged inputs transfers only the draw command, and a one-column
edit transfers its surface plus that command. A CPU mapped instance copy counts
one nonempty transfer. Scratch allocation is already a separate attribution
counter and is not an upload.
Surface samples are accumulated once per complete candidate loop, avoiding
additional per-candidate diagnostic calls. The byte ceilings cover at most
nine times 8,192 packed 36-byte records, two CPU copies plus chunk metadata,
or the compute path's packed inputs. At most four columns are sampled in one
step. `drain_steps` measures deterministic calls, including the initial call.

The live subsystem fixture uses a flat synthetic world, seed 1337, one worker,
a one-column streaming radius, one dynamic physics body, one local character,
one server avatar, and one 8-by-8 fixed-point water tile. It moves at step 8 and
edits resident terrain at step 24. Both streaming update overloads run, with
tick-keyed activation. After the script ends, the fixture requires the backlog
to reach zero and remain empty through another activation interval within the
pinned 64-step bound. The confirming scan must schedule no new work. Each step
checks work ceilings; positive assertions prevent empty workloads from passing.
The separate water tile and standalone physics scene keep their input sizes
fixed while streaming changes. Streaming terrain collision is not installed in
that physics scene.

The time-free `SimBudgetTelemetry::WorkItems()` trace extends simulation
diagnostics with these units:

| Counter | Work item |
|---|---|
| `water_cells` | Fixed-point cells stepped in the latest water update, including zero on empty/paused updates |
| `streaming_generation` | Generation submissions in the current streaming update |
| `streaming_meshing` | Meshing submissions in the current streaming update |
| `physics_bodies` | Input bodies in the latest physics scene update, including static bodies |
| `physics_characters` | Local-player and server-avatar character steps since that scene update |
| `active_region_records` | Retained scheduler records after this session tick |
| `active_region_due` | Regions due in this session tick |
| `snapshot_copies` | Pointer entries copied by streamed-chunk and renderable-chunk snapshots during the server tick |
| `activation_queries` | Surface columns enumerated by streaming activation in the current update, zero on an elided pass |

These units describe inputs/submissions, not solver iterations or all terrain
generation performed by synchronous editing/preparation APIs. Snapshot counts
cover pointer snapshots, not deep SDF captures or render mesh metadata. The
live fixture also bounds the unpublished generation/promotion/meshing items,
idle chunks and deferred candidates, and their positive backlog growth. Ready
chunks with an active mesh and pending LOD remain in that backlog until
publication, even after their workers finish. Queue telemetry and the fixture
subtract only accepted dispatches that belong to the current meshing candidate
scan. A retained descriptor outside that scan remains outstanding until admission.
An occupied promotion lane holds the sorted suffix, including ordinary remeshes
behind the refused promotion. Scheduled meshing counts actual admissions under
the shared 256 KiB snapshot allowance; deferred descriptors and promotion stage B
retain the original due tick. Work ceilings are unchanged. Generation and water
counters retain their units.

Collection adds an optional `work_items` object with schema
`luminumbra.sim_work.v1` to the enabled `sim_budget` artifact, with ordered named
counters and integer `{tick, work}` traces. Capture, proposal, comparison and
budget-check tools validate all nine counters when the extension is present:
each trace has exactly the requested ticks, ordered from one, with unsigned
64-bit tick/work values. Null, partial, duplicate, reordered and future-schema
extensions are refused. Older artifacts without the extension remain readable.
It does not change the existing
`luminumbra.sim_budget.v2` timed-stage layout. Work replay comparison includes
the new traces and excludes all clock values. Session ticks own region samples;
the server runner owns the other samples. Collection disabled produces no trace
or artifact extension. These finite-run diagnostic vectors share the existing
collector lifetime and clear/reset behavior. They never drive scheduling,
simulation ordering, configuration identity, saves or hashes. Region canonical
bytes and schedules are checked across collection settings; the existing
populated server parity regression continues checking full world/save identity.

## Multiplayer session checksum

The session check (`SessionPlayers::Hash`, run by the host every `kHashTicks`
ticks and by a guest only on the ticks where the host sent a hash to compare)
folds the authority state straight into a binary `Core::SessionDigest`. The
`session_digest` scenario in the data file pins two counters from one check of
the default two-player session fixture: `calls` (checksums computed, counted
where the world digest is finished) and `bytes_folded` (bytes written into
every digest stream, nested digests once each). Both come from the digest
itself, not from a clock, so they do not depend on threads or machine speed.
`SessionDigestSession.SessionCheckStaysInsideTheReviewedWorkBudget` in
`runtime_join_test` compares them with the ceilings; the same test requires the
canonical text counters (`serialized_terrain_elements`,
`serialized_mesh_elements`) to stay at zero. The measured fixture folds 39,289 bytes in one call; the ceiling is 40,000 bytes.
A check that returns to formatting
state as text, or that folds more of the world than reviewed, fails there.

## Refusal and progress regressions

The same comparator used by the live fixtures receives an injected limit-plus-one
value for every counter in every section, including both progress bounds. A
separate test injects exactly one upload byte and one hash byte into idle.
Equality with a limit passes; missing/extra counters fail. Native failures print
all observed/limit pairs; successful comparisons retain them as test properties.

The stale-result fixture completes an actual asynchronous foliage result, edits
its support revision before adoption, and checks that the old generation is
discarded. A subsequent current-generation result must still be adopted. A GL
completion barrier establishes readiness for this regression; no timing is read.
Production consumption validates generation and payload size before copying or
allocating instance storage. Revision resolution precedes readback adoption,
including on cache-elided frames.

## Terrain and water upload policy budgets

The existing `DeterministicWorkBudget` suite also drives the shipping terrain
and water upload policies directly, without graphics calls or a clock. Each
lane receives seventeen metadata descriptors with fixed payload costs. Queued
revisions are replaced after the first pass; subsequent adoptions require the
new revision. Six calls include an idle call after both lanes have drained.
The callback represents successful adoption; graphics allocation and driver
transfer qualification remain the responsibility of the existing renderer tests.

| Lane | Bytes per payload | Bytes per pass | Uploads per pass | Backlog / positive growth | Drain calls |
|---|---:|---:|---:|---:|---:|
| Terrain | 524288 | 4194304 | 8 | 17 / 17 | 3 |
| Water | 262144 | 1048576 | 4 | 17 / 17 | 5 |

Terrain admits eight half-MiB items under its shipping four-MiB/eight-item
policy; water admits four quarter-MiB items under its one-MiB/eight-item policy.
Integer ceiling division of seventeen by eight/four gives three/five drain
calls. All seventeen descriptors arrive together, deriving both backlog bounds.
The fixture attains every ceiling and checks all seventeen adoptions and the
total charged bytes, preventing zero work from passing. The shared negative
control injects limit-plus-one for every new field as for the existing sections.

`SimBudgetGateContract` pins the reviewed fixture values, counter names,
producers and existing native registration. It and `SimBudgetCaptureContract`
run in isolated Python mode in their existing CTest entries and standard
standalone Python lane. There are no new jobs, runners or timeouts.

## Worldgen water-seed sampling

Every chunk of a world column needs the same 256 terrain heights and 256 water
levels for its water-seed inputs, and a column holds many vertically stacked
chunks. `SHIELD_WorldSystem::ComputeHighWaterSeedColumn` keeps the result of
the last columns it computed in a fixed-size table (`WaterSeedColumnCache`,
4096 slots of 2,072 bytes, 8,486,912 bytes resident at most, allocated on first
use). A hit copies the 512 floats; a miss runs the unchanged
`ComputeWaterSeedInputs` and stores the result. The key is the column's x and
z and the terrain generation counter that `reinitialize_noise` bumps, because
the sampled heights depend on nothing else (not y, not voxel edits).

The `worldgen_sampling` section counts the work of one fixed scene: four
columns of eight stacked chunks, requested interleaved. `columns_computed`
is the number of columns that were actually sampled, `height_samples` and
`water_level_samples` are 256 per computed column, and `cache_resident_bytes`
is the table's footprint. Without the table this scene computes 32 columns and
8,192 samples of each kind, eight times the limit. The same test injects
limit-plus-one for every counter.

The table is split into 64 stripes, each guarded by its own mutex that is only
ever try-locked. A lookup that finds its stripe busy counts as a miss and a
store that finds it busy is skipped, so no thread ever waits for another and
the table is never locked while a column is computed. `water_seed_work()`
reports requests, hits and computations per call site, plus the busy counts.
In the measured server runs the busy counts were 0 to 3, so contention is not
what limits the hit rate. The hit rate measured on a 300-tick headless world
was about 20 percent of requests, well below the 56 percent ceiling given by
the number of distinct columns. Two chunks of the same column that are
generated at the same moment both miss, and the table does not make one wait
for the other.

## Regional sessions stage no water-seed payload

The payload a generation or meshing job stages on a chunk has exactly one reader:
the per-chunk initialization inside `WaterSystem::update`. Regional scheduling owns
water in every shipped session (`sim.active_regions` is on by default), and its
update returns before that initialization, so the staged payload was never taken.
Staging it cost about 4,600 columns of 512 samples per world and kept roughly
2 KiB on every chunk. `request_water_seed_inputs` now returns nothing while
regional scheduling is on; the per-chunk path, used by the worldgen preview and
by sessions that turn active regions off, behaves as before. The payload only
ever saved sampling, so no generated or simulated value depends on it.

The `regional_seed_staging` section pins requests, height samples and staged
payloads at zero for a nine-column, two-level scene with regional scheduling on.
The same test runs the scene without regional scheduling as a control and
requires it to request, sample and stage.

## Lake cache

A 768 m lake cell covers 2.25 times the area of a 512 m relief region. The
world budgets one finished neighborhood per two relief regions, up to 4,096.
It keeps a quarter as many candidate slots and an eighth as many shape slots.
Detached samplers share these tables until the world resets. Readers can hold
an evicted value until they finish. Each replacement examines at most 16 slots
in the affected table, regardless of capacity.

| World | Shapes | Candidates | Neighborhoods | Maximum noise grid data |
| --- | ---: | ---: | ---: | ---: |
| Server | 128 | 256 | 1,024 | 8,258,048 bytes |
| Client | 512 | 1,024 | 4,096 | 33,032,192 bytes |

These are calculated limits for 127 × 127 floats per dense shape. The old
4,096 shapes could hold 264,257,536 bytes of noise. Cells without a qualifying
peak allocate no grid. Finished lists can retain lake fields after candidate
eviction, so grid sizes alone do not describe the full cache.

Run the Release `terrain_report --lake-cache` diagnostic to measure retained
payloads on the default preset (`worlds/atlas/presets/default.json`) with seed
424242. One invocation runs both passes for both budgets:

```sh
cmake --build <build> --config Release --target terrain_report
# Single-config generators (Ninja / Unix Makefiles):
<build>/bin/terrain_report --lake-cache
# Multi-config generators (Visual Studio / Ninja Multi-Config):
<build>/bin/Release/terrain_report --lake-cache
```

It visits one column per cell in row order in the square around the origin,
twice per world. The server uses the 768 m prefetch radius (3 × 3 cells) and
the client uses the 16,384 m far radius (44 × 44). The search can reach three
cells beyond each edge. Seven rows including this margin span at most 63 server
or 350 client shape cells. Both budgets leave room for that window. The second
pass should reuse all 9 or 1,936 finished lists with no increases in any of the
three build counts.

`payload_bytes` is the sum of `shape_bytes` (retained `Shape` entries and their
noise and contour vector capacities), `lake_bytes` (unique candidate and
retained `Lake` entries and their `field` vector capacities, including lakes
kept alive by neighborhood lists after candidate eviction), and
`neighborhood_bytes` (retained `Lakes` reference lists and their vector
capacities). It excludes table storage, ownership bookkeeping, allocator
overhead and temporary values held only by workers or readers. The diagnostic
walks the tables after sampling and leaves eviction order intact.

### Measured retained sizes (not measured yet)

Status: **not measured yet** — populate the empty cells from the output of
`terrain_report --lake-cache` after the joint Release build.

| World | Pass | Radius (m) | Status | `payload_bytes` | `shape_bytes` | `lake_bytes` | `neighborhood_bytes` | Shapes (entries / built) | Candidates (entries / built) | Neighborhoods (entries / built) |
| --- | ---: | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Server | 1 | 768 | not measured yet | | | | | | | |
| Server | 2 | 768 | not measured yet | | | | | | | |
| Client | 1 | 16,384 | not measured yet | | | | | | | |
| Client | 2 | 16,384 | not measured yet | | | | | | | |
