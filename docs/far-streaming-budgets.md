# Far streaming budget measurements

For v0.3.3, issue #133 gates deterministic far-tier counts in CI. Native
timing belongs to the v0.8.0 profiling tracker #2367. The separate production
qualification workflow still requires native captures and independent approval.

## Portable read scheduling {#far-read-scheduling}

The [DirectStorage guidance](https://github.com/microsoft/DirectStorage/blob/main/Docs/DeveloperGuidance.md)
groups reads by queue priority, submits many at once and budgets staging in RAM
and VRAM. [Tagged cancellation](https://learn.microsoft.com/en-us/windows/win32/dstorage/dstorage/nn-dstorage-idstoragequeue)
is best effort. GPU GDeflate is useful for data headed to GPU resources.
Our saved terrain needs CPU validation, JSON decoding and authority checks
before meshing. Keep LMR1 and LZ4 on Linux and Windows.

### Baseline costs

Previously the live controller submitted one saved window per pump to a
two-worker FIFO. LZ4 ran there during play, but loading and benchmark warmup
could read and decompress on the render thread. The synchronous session path
already used a persistence worker boundary. A window verifies the envelope
twice and reads every intersecting region, including its halo. Two overlapping
windows can validate and decode the same region twice.

Warm-cache component measurements in microseconds, median / p95 per burst,
on Linux under WSL2. The larger burst models repeated load work and the
smaller one estimates synchronous exposure during a frame.

| Work | 4 records | 512 records |
| --- | ---: | ---: |
| Open, separate reads, EOF, close | 10.4 / 49.2 | 1594 / 5267 |
| Open, one read, EOF, close | 8.3 / 9.6 | 1232 / 3907 |
| LZ4 decode alone | 3.9 / 4.2 | 492 / 2001 |
| Separate reads plus LZ4 | 14.4 / 18.0 | 2155 / 7098 |

Each row used one warmup and 201 timed bursts with Python 3.12
`perf_counter_ns`. Reopen `test/fixtures/active-regions/devel-off/r.0.0.lmr`
per record. Use `os.read` for 8, 18 and 903 bytes as in `ReadRegionFile`,
or 929 together, then probe one byte for EOF. Decode the 903-byte block with
system LZ4 1.9.4 `LZ4_decompress_safe` into a reused 2446-byte buffer.
Timings include Python and foreign call overhead and exclude path admission,
JSON, validation, worker waits and rendering. The 7.10 ms combined tail is
a component measurement on one cached file. Native cold loads and frame
hitches remain unmeasured. Compare cold fill and traversal p95/p99
`cpu_far_pump_ms` and `frame_wall_ms` on the same world, tracking
`source_read_bytes`, `source_decode_work` and peak pool bytes.

### Ranked changes

1. **Batch worker reads** (implemented in the producer, session controller
   and their tests, five files including the producer header). Submit up to four
   consecutive windows per task, clipped to remaining operations. At full
   batches 512 windows need 128 submissions. Keep one parser active per
   producer and charge controls, scratch and outputs to the shared V5 pool.
   Each receipt reduces the remaining compressed and decoded allowance.
   Cancellation skips queued work or stops after the running window. The
   owner consumes only its current serial in plan order. Loading can wait
   for a batch. Live pumps yield, including on queue saturation.
2. **Prioritize residency work** (implemented in both executor files, the
   producer and the streaming hardening tests). Blocking owners precede
   first coverage, which precedes refreshes with a serving capture. All
   share 64 waiting slots. After four bypasses the oldest task runs next.
   These are dispatch priorities. Owner publication, simulation availability
   and replay hashes remain independent of worker order.
3. **Coalesce small payload reads** (proposed in `WorldSaveService.cpp`,
   `SavedInputFile.h` and persistence tests). Batch submission currently
   preserves all physical reads. Try a bounded contiguous payload buffer
   after manifest validation, retaining per-record checks and charging
   overlap. Compare against the separate-read baseline before changing codecs.

### Windows decision and licensing

Defer an optional Windows backend until Diligent D3D12 supports staging
accounting, fence retirement and device loss. Trial GPU-ready immutable assets
behind the same submission and cancellation contract. Require repeatable
cold-fill and tail-frame gains against the portable path within the same
CPU/GPU budgets, identical decoded content and fallback on unavailable
hardware or runtime. Linux keeps the portable path. Any saved-format change
needs separate approval and a migration plan.

The [SDK package](https://www.nuget.org/packages/Microsoft.Direct3D.DirectStorage/1.4.0)
separates header and binary terms. The [Microsoft binary terms](https://www.nuget.org/packages/Microsoft.Direct3D.DirectStorage/1.4.0/License)
fall outside the [permissive allowlist](security-threat-model.md).
The [sample repository](https://github.com/microsoft/DirectStorage) is MIT,
the [CPU decoder](https://github.com/microsoft/DirectStorage/blob/main/GDeflate/GDeflate/GDeflateDecompress.cpp)
declares Apache-2.0 and the [libdeflate fork](https://github.com/NVIDIA/libdeflate/blob/master/COPYING)
has an MIT notice. These source licenses are allowed. Check every selected
file and submodule at immutable pins, retain notices and update the SBOM
before importing any code. No SDK or codec is vendored here.

## Headless count gate {#far-headless-counts}

`tools/perf/qualification/far-counts.json` records one measurement per world
for each counter and the reviewed inclusive limits. The profile is specific
to the headless test. It cannot serve as a production approval or prove edit
persistence under #132.

`BudgetWorlds/FarBudgetCounts.HeadlessMatrix` runs in the same auto-discovered
`common_tests` CTest suite as `FarBudgetWorldSpec`. Each case creates an isolated
saved world from the matrix preset and seed 424242, checks the terrain identity
and uses the session Ladder policy. The CPU path has no display or graphics
profile input, so each world supplies one sample for both profiles and displays.

* `wanted_records` is the maximum number of keys in each tier of the full
  wanted set at the settled pose and every traversal tick, including tick zero.
* To bound build work, each case replays the ordered terrain actions before
  requesting one complete tile at (0, 0) in each of V1–V5. These tiles include
  the cave opening and the edited pit and ridge. The test uses the matrix
  warmup bound, a fixed clock and one worker drained between frames.
  This samples cold fill and submission at the edit site. Only the wanted
  set is measured across the whole traversal.
* Dense geometry exceeds the development mesh ceilings of 300,000 vertices
  and 1,000,000 indices. For example, mountains V1 submits 2,161,590 indices.
  The test allows 524,288 vertices and 4,194,304 indices per mesh so it can
  observe uploads and draws. Session pools, frame allowances and production
  code are unchanged.
* `refresh` counts source assembly operations, planning operations, admission
  operations and copied live records across the five tiles. The refresh shares
  one source, so these counts stay together.
* `reservation_operations` counts nonzero reservation attempts in each tier's
  pool. `resident_bytes` is its peak combined CPU and logical GPU charge through
  the completed build and upload, including scratch. V5 also owns shared
  session controls and source storage.
* `builds`, `uploads` and `upload_bytes` sum attempts and attempted geometry
  bytes through cold fill. The renderer submits the settled tiles once through
  the headless driver. `draws` counts logical tile draws and `indices` includes
  terrain and water. Refused, incomplete or missing coverage fails the test.

Each limit is `peak + peak // 10`, where `peak` is the largest of the four
observations for that tier and counter. Rounding down allows modest growth
in work and storage while a second build, upload or draw for a single tile
still fails. The same rule applies to shared refresh counters. The existing
`FarBudgetWorldSpecsPython` test checks the canonical matrix digest, world
coverage and arithmetic. CI never updates the baseline from a candidate.

To review a change, run the following twice in a configured release build.
Compare the `far-counts` JSON rows by world, excluding test runner output.
Review any differences, retain the new rows in `measurements` and recompute
`limits` only for an intentional change.

```sh
cmake --build build/release --target common_tests --parallel 2
ctest --test-dir build/release --parallel 2 --no-tests=error -V -R 'FarBudget'
```

## Matrix and dependencies

`tools/perf/qualification/far-budgets.json` defines default, mountains, cave-dense
and edited fixtures, each with Quality and Performance profiles on 3840x1600 and
3440x1440 displays. These 16 groups expand into 32 settled/traversal cells. Every
capture includes its cold/settling observations and measured window. The measured
window is either a settled view or the complete pinned traversal. Cold observations
remain in the memory, work and first-fill reports.

Fixture identities include the preset, referenced biome document, native preset
revision/identity, native world content identity, seed, pose, traversal digest and
dependency declarations. JSON input pins use sorted compact ASCII JSON plus one
newline; traversal pins use UTF-8 text with universal newline translation. The
runner snapshots traversal text before launch or inspection. Actual benchmark workload identities
must match the fixture, and profile, dimensions, warmup and frame counts are checked.
The complete matrix and its digest accompany the evidence index.

The v2 matrix requires a boolean `content_identity_placeholder` for every
world. A verified terrain hash can be any canonical unsigned 64-bit decimal
string, including `"0"` or `"1"`. A placeholder requires a `blocked_by` reason.
All four worlds have headless terrain identity checks and pinned scripts. See
the fixture provenance in `tools/perf/fixtures/far-worlds.md` for the seed,
camera checks and edit recipe. Both edited workloads apply all 28 live edits
and require current all-tier coverage after the measured commit and bake. The settled run
keeps the scripted setup in the cold/settling phase and measures the final
240 stationary frames with settled coverage and empty queues. The traversal
measures all 1800 ticks. Each checkpoint verifies a committed edit and an
in-memory bake of every tier. Native identity recording and validation are
documented in `tools/perf/qualification/README.md`.
Missing inputs or dependencies produce incomplete cells. The runner refuses
malformed inputs, paths that escape the root and identity mismatches. Missing
measurements never appear as measured zeros.

## Headless 20 km drift {#far-world-drift}

The server and far-world checks share a route of 41 stations.
From XZ (−8104, −5304) metres, travel 4 km
along +X, then 11 km in (+300, +400) metre strides, then retrace 5 km.
At 10 km the route switches from seed 1337 to
7331 in the default preset and edits terrain at (−504, −504). The edited
chunk must be parked by the turn and live again at the finish.

### Moving residency on the server

Run the manual [#2228](https://github.com/d-addison/luminumbra/issues/2228)
qualification from the repository root with a configured release build.
On Windows append `.exe` to the server path.

```sh
cmake --build build/release --target luminumbra_server_app --parallel 2
python3 -B tools/gates/qualify_moving_residency.py --server build/release/bin/luminumbra_server_app --artifact build/release/test-artifacts/server/moving-residency-20km.json
```

The driver runs three fresh server processes with one worker and a one-chunk
streaming radius cap. Each station holds the streaming anchor at terrain
height for four fixed ticks, one production activation interval. After
draining streaming jobs the server must find the anchor chunk before it
credits the waypoint. The driver verifies all coordinates, world seeds,
tick counts and the 20,000 m sum of the measured strides.

In the `luminumbra.moving_residency.v1` artifact each run records the live
512 m regions at every station and counts transitions per seed and region.
An eviction requires the last resident chunk to leave. Re-entry requires
the same region to return after an observed absence. First arrivals and the
world swap count as neither. Region (−1, −1) in seed 7331 must show both
events. The server also follows the edited chunk itself and checks its
terrain samples while parked and after re-entry.

The FIFO run and the run with `LUMINUMBRA_JOB_THROTTLE=42` must agree on
nonempty authoritative chunk and composite world hashes before the swap
and at the finish. A third FIFO run enlarges the edit from 2 m to 3 m.
It must pass the same route and residency checks, match the pre-swap
hashes and fail both final hash comparisons. Job completion order and
per-tick Ready sets can differ. Their availability digests are diagnostic
only.

Normal CTest runs `MovingResidencyContract` on a 3 km slice of the same
driver, starting two strides before the edit and turning two strides after
it. Its seven stations cannot qualify the full route. The separate
90-tick `--smoke-moving --avail-trace` gate in
`tools/gates/validate-engine-frontier.ps1` remains unchanged.

### Far-world wanted sets

Build `common_tests` and select `ctest -L streaming -R '^FarWorldDrift[.]'`
in the build tree. The two tests in `test/rendering/FarWorldDrift_test.cpp`
qualify wanted-set drift for [#131](https://github.com/d-addison/luminumbra/issues/131).
The streamed chunk and the far producer's parked and live copies must
agree on the edit.
Its V1 tile must leave residency and regain coverage through a fresh build.

At every station an independent integer scan compares all V1–V5 keys using
the tile edges, radii and one-brick overlap for V1–V4 in
`src/luminumbra_common/world/FarTierTable.h`. Moving only the oracle camera
one V5 tile must fail the comparison even with equal counts.

Production streaming uses a one-chunk radius cap. The far producer captures
every requested window. Six batches of one job per tier use a dry test field
to exercise the build queue and CPU residency without a GPU. A span change
invalidates completed work before collection, and the world swap invalidates
queued work. Neither batch may supply coverage. FIFO and seeded job ordering
(`LUMINUMBRA_JOB_THROTTLE=42`) must service the same jobs in different orders
and produce byte-identical chunk and composite authority hashes before the
swap and at the finish. Transient availability may differ. Increasing the
edit radius from 2 m to 3 m in a third run must change both final hashes
while preserving both pre-swap hashes.

This count-based check stays inside the 32 km extent. Native visual quality,
timing and floating-origin support beyond that extent remain separate work.

## Running the harness {#running-the-harness}

Set `EVIDENCE` to a directory outside the checkout. Run the planner without
launching a client.

```sh
python3 -B -I tools/perf/run_far_budget.py measure --out-dir "$EVIDENCE/far-plan"
```

Each invocation requires a new output directory. Omitting the mode selects `measure`.
The command writes `review.md`, then `index.json` as the final publication marker.
An incomplete evidence index, including invalid source cells, returns exit 3.
Invalid invocation, matrix or fixture input and publication failures return exit 2;
a completely measured passing matrix returns exit 0. The planner stages all the
fixtures and exits 3 because it has no captures.

On the qualification host, use separate output directories for calibration
and production. Set `CLIENT` and `RUNTIME` to the executable and runtime root.

```sh
python3 -B -I tools/perf/run_far_budget.py --calibration \
  --client "$CLIENT" --runtime-root "$RUNTIME" \
  --build-manifest "$EVIDENCE/performance-build.json" --out-dir "$EVIDENCE/far-calibration"

python3 -B -I tools/perf/run_far_budget.py \
  --client "$CLIENT" --runtime-root "$RUNTIME" \
  --build-manifest "$EVIDENCE/performance-build.json" --out-dir "$EVIDENCE/far-production"
```

Calibration marks the session with `--far-ladder-diagnostics` and
declares `"cli:--far-ladder-diagnostics":"true"`. Production omits both and records the saved-world binding in
`far_world.session_binding`.
The v2 evidence index and each cell carry `run_kind` set to `calibration`
or `production`. Only production evidence can enter the acceptance receipt
or serve as its approved baseline. A complete calibration measures the
diagnostic path only. See the [binding requirements](@ref far-budget-calibration-and-production).

The runner reuses render process custody, isolated settings, sanitized environment,
explicit configuration override declarations, executable/build/configuration hashes,
retained capture hashes, process logs and deadline handling. The selected runtime's
pinned fixture documents must match before any capture starts. Blocked cells never
launch. Capture files, retained copies and receipts use the `cells/<cell-id>.json`,
`cells/<cell-id>.artifact.json` and `cells/<cell-id>.process.json` names.

To inspect retained files without launching anything, select the same mode
as the original run. The reader checks the recorded command and exact active
and declared override maps against that mode.

```sh
python3 -B -I tools/perf/run_far_budget.py --calibration \
  --evidence-root "$EVIDENCE/far-calibration" --out-dir "$EVIDENCE/calibration-review"
python3 -B -I tools/perf/run_far_budget.py \
  --evidence-root "$EVIDENCE/far-production" --out-dir "$EVIDENCE/production-review"
```

Source paths in the index are relative to its recorded evidence root. Keep original
capture paths available: custody binds the process command's output path as well
as capture and retained bytes. The reader uses bounded regular-file descriptors
with portable containment checks. Source captures, retained copies and receipts
are hashed from the bytes read for that inspection. Script clients are usable as
synthetic controls but cannot provide native build evidence.

## Proposing and enforcing limits {#proposing-and-enforcing-limits}

Both offline modes replay every retained source, check the capture command
and compare the recalculated summaries to the index. Use `--index` to select
a reinspection index while keeping `--evidence-root` at the original run.
Missing, incomplete or inconsistent evidence cannot produce limits or a verdict.

```sh
python3 -B -I tools/perf/run_far_budget.py propose \
  --evidence-root "$EVIDENCE/far-production" --profile-id far-v1 \
  --out-dir "$EVIDENCE/proposal"
```

`proposal.json` uses `luminumbra.far_budget_limits.v1`. It records
`status` as `proposed`, `profile_id`, `run_kind`, the canonical `matrix_sha256`,
the exact index byte hash `baseline_sha256`, `global_caps` and five ordered
`tiers` with numeric `tier` identifiers 1 through 5. A single profile takes the
maximum of each counter across all worlds, displays, render profiles and both
phases. All caps are inclusive, nonnegative integers.

| Cap | Per tier | Global |
| --- | --- | --- |
| `resident_bytes` | Larger of sampled total and recorded peak | Maximum same-frame sum of total bytes |
| `builds` | Build attempts per frame | Same-frame sum of attempts |
| `uploads` | Upload attempts per frame | Same-frame sum of attempts |
| `upload_bytes` | Attempted upload bytes per frame | Same-frame sum of attempted bytes |

The proposal adds no headroom. Measure reserve separately and record the
owner's design decision. A diagnostic proposal made with `--calibration`
cannot be enforced. For a reviewed production budget, retain the selected
values in a separate file with `status` set to `reviewed`. The independent
`luminumbra.far_budget_approval.v1` record must pin the exact bytes of that file,
the candidate revision, matrix, profile, baseline, executable, build manifest
and configuration. See [the receipt policy](@ref v032-far-budget-receipt-policy).
The runner never generates an approval.

```sh
python3 -B -I tools/perf/run_far_budget.py enforce \
  --evidence-root "$EVIDENCE/candidate" --budget "$EVIDENCE/reviewed.json" \
  --budget-approval "$OWNER_APPROVAL" --expected-revision "$CANDIDATE_COMMIT" \
  --out-dir "$EVIDENCE/check"
```

`verdict.json` records the evidence, approval and limits identities. Exit 0
means all counters fit. Exit 1 lists every excess with cell, phase, tier or
global scope, counter and values. Invalid or unreviewed inputs return 2
without a verdict. This offline check does not install runtime settings.
Hidden v4 cave and edit measurements still need p99 at or below 16.67 ms.
Their timing verdict remains `unqualified` for native render acceptance.

## Long-traversal soak (issue #1422) {#far-traversal-soak}

Both `luminumbra.traversal.v1` scripts follow a figure-eight and then fly
straight at 100 m/s. Each measured frame advances one 30 Hz simulation tick.
The checker compares the seed (424242), preset, revision and identities with
the default world in `tools/perf/qualification/far-budgets.json`. Straight
distance is the distance actually flown after the second crossing. The final
waypoint extends beyond the last tick.

`tools/perf/qualification/traversal-soak.json` defines two policies. CI
enforces the short smoke limits. **The full-run values below were approved by
the owner on 2026-12-15 and are enforced** (the policy records `"status":
"approved"` and `"approved": "owner 2026-12-15"`). A full capture checked with
`--full --enforce` exits 1 when a resource series exceeds a limit; without
`--enforce` its findings stay informational. A policy still marked `proposed`
is refused for enforcement. Timing evidence belongs to v0.8.0. This checker
never gates on frame time.

| Setting | Headless smoke, enforced | Native full run, approved and enforced |
| --- | --- | --- |
| Script under `tools/perf/fixtures/` | `soak-smoke.traversal` | `soak.traversal` |
| Simulation duration and frames | 60 s, 1,800 | 600 s, 18,000 (frame cap) |
| Lobe radius / total travel / straight drift | 300 m / 6 km / 2,240.8 m | 1,000 m / 60 km / 47,442.6 m |
| Heap drift | 20% and 1 MiB | 5% and 64 MiB |
| GPU and far-tier memory drift | 20% and 8 MiB | 5% and 16 MiB |
| Quarantine drift | 16 entries | 8 entries |
| Far residency drift per tier | 25% and 12 records | 10% and 8 records |
| Minimum fraction of rising steps | 100% | 80% |
| Initial samples discarded / buckets | 10% / 10 | 10% / 10 |

### Headless CI smoke

In a configured release build, run the fixture checks, the short traversal
and the synthetic detector tests together.

```sh
cmake --build build/release --target render_measurement_test traversal_soak_test --parallel 2
ctest --test-dir build/release --no-tests=error --output-on-failure \
  -R '^(RenderSoakTraversalFixtures|RenderTraversalSoakSmoke|SoakDriftCheckerPython)$'
```

`RenderTraversalSoakSmoke` drives the production camera sampler, far wanted
set, build selection and eviction policy at every tick. Builds complete
synchronously. The test records wanted and uploaded resident counts for V1–V5
and the heap capacity in bytes of the wanted and resident vectors. A headless
driver signals fences on polling. Each tick submits and retires a terrain
slice through the real `ChunkGeometryPool` and records its backing storage
and quarantined count. These are deterministic resource charges. The smoke
requires no client, graphics context or display and makes no native GPU claim.

The checker recognizes `luminumbra.traversal_soak_smoke.v1` separately from
hardware captures. It verifies the exact script, continuous frame IDs and
complete resource series. It rejects smoke overrides and sidecars. Exit 0
means the smoke passed, 1 means a growth finding, and 2 means invalid input
or incomplete observations. To retain the report, run
`python3 -B -I tools/perf/check_soak_drift.py --smoke-driver "$PROBE" --json-out "$REPORT"`
with `PROBE` set to the built `traversal_soak_test` executable.

### Native RTX 5070 Ti run

The first native run is pending. From the checkout root, use a clean release
runtime with Ladder enabled and a fresh settings profile.
Set `CLIENT`, `RUNTIME` and `EVIDENCE` to absolute paths for the executable,
runtime root and an existing evidence directory outside the checkout.
The v1 script owns the measured frame count and requires benchmark schema v3.

```sh
set -eu
RUN="$EVIDENCE/soak-$(date +%F)-$(git rev-parse --short HEAD)"
mkdir "$RUN"
mkdir "$RUN/saves"
git rev-parse HEAD > "$RUN/revision.txt"
cp tools/perf/fixtures/soak.traversal tools/perf/qualification/traversal-soak.json "$RUN/"
"$CLIENT" --no-audio --no-menu-backdrop --hidden-window \
  --runtime-root "$RUNTIME" --save-root "$RUN/saves" \
  --render-benchmark "$RUN/capture.json" --render-benchmark-schema v3 \
  --traversal tools/perf/fixtures/soak.traversal --capture-size 3440x1440 \
  --perf-profile performance --render-benchmark-warmup 400 > "$RUN/client.log" 2>&1
python3 -B -I tools/perf/validate_render_capture.py "$RUN/capture.json" \
  --traversal tools/perf/fixtures/soak.traversal \
  --qualified-renderer 'NVIDIA GeForce RTX 5070 Ti' --profile performance \
  --width 3440 --height 1440 --warmup-frames 400 --frames 18000 > "$RUN/validation.json"
python3 -B -I tools/perf/check_soak_drift.py "$RUN/capture.json" \
  --full --enforce --json-out "$RUN/soak-report.json"
```

Retain the build manifest, runtime settings, driver version and exact command
with the capture, process log, validation and report in
`$EVIDENCE/soak-YYYY-MM-DD-<revision>/`. The validator checks the native
renderer, camera path and capture contract. The checker verifies the full
script, tick count, Ladder mode and resource coverage. Missing evidence
returns 2. With `--full --enforce`, a complete native report returns 1 when
any resource series has a finding and 0 otherwise. Enforcement uses the
approved limits and embedded observations only: it refuses `--tolerance`
overrides, `--samples`, a missing `--full`, and any policy whose status is
`proposed`. Without `--enforce` a complete report returns 0 even with findings.

### What the report measures

Native v1 traversal frames record allocated heap bytes once per simulation
second using the Windows default process heap or glibc `mallinfo2` where
available. Each measured render records the render resource registry's
estimated GPU bytes and `ChunkGeometryPool::retired_count()`. GPU bytes
cover tracked storage, including the terrain pool. Driver allocations
outside the registry are unobserved. The checker derives running maxima
from heap and GPU samples. It also reads measured `far_budget.frames`
for V1–V5 wanted, covering, settled, pending, building and ready counts,
plus CPU, GPU, total and peak bytes. Missing counters stay unavailable.

After settling, the checker splits each series into consecutive equal-count
buckets (at least five samples each). **Either** of two conditions produces
a resource finding.

- Bucket medians never decrease and the fraction of strictly rising steps
  reaches the configured minimum. This catches slow leaks below the floors.
- Growth exceeds both the absolute and relative limits, or just the absolute
  limit for quarantine. Levels compare first and last bucket medians.
  High-water series compare the sample two-thirds through the retained
  observations with the final sample, allowing an early plateau.

The JSON report (`luminumbra.soak_drift_report.v1`) includes bucket values,
sample counts, growth and findings. Frame wall and available GPU times use
nearest-rank p50, p95 and p99 in each bucket and are always descriptive.
Smoke wall times cover CPU work only.

For offline inspection of partial or older v3/v4 captures, omit `--full`.
`--traversal` checks identity pins only. `--tolerance NAME=VALUE` overrides
an approved resource setting for analysis; enforced runs refuse overrides.
An optional `--samples` sidecar can supplement missing series without
replacing embedded data. Use
nondecreasing elapsed seconds and nonnegative finite values.

```json
{"schema":"luminumbra.soak_samples.v1","series":{
  "heap_private_bytes":{"kind":"level","samples":[[0,100000000],[1,100000000]]},
  "heap_peak_working_set_bytes":{"kind":"high_water","samples":[[0,120000000],[1,120000000]]}
}}
```

## Review evidence

The review table lists every cell, its state, capture digest, measured p99, combined
resident peak and first-fill elapsed time. The machine-readable index retains
source identities, dependency reasons, render floor verdicts and phase-separated
V1–V5 CPU/GPU/combined resident peaks, sampled memory-accounting peaks, admission
refusals, work and draw distributions. Peaks are sampled observations; they do not
claim an independent allocator high-water measurement. Attempted/successful upload
bytes, attempts, dispatches, completions, rejections and evictions remain distinct.
Combined peaks sum tier residency on the same frame, not independent tier maxima.

Fill events retain cold, epoch, cohort, edit/bake and refill associations, per-tier
completion and elapsed time from both arming and explicit cohort acceptance.
Hitches use the existing 16.67 ms floor as a reporting boundary and join work/draw
observations using `timing_frame`, never the delayed result position or render-frame
index. The complete source capture remains the authority for these joins.

The reporter reuses existing render measurement validity and p99 floor checks.
Every measured far-mode row must request and use Ladder without submission refusal,
suppression or unavailable authority identity. Settled captures additionally retain
existing Ladder baseline, geometry, camera and queue-settling checks. Incomplete or
timed-out fills and Legacy fallback cannot produce complete measurements. Cold
render-wall distributions remain separate from the existing measured timing floor;
this harness does not issue a full performance qualification or acceptance receipt.

For a complete matrix the review also lists observed maxima by tier and
globally. Candidate and reserve fields in the measurement index stay empty.
Only the separate proposal and reviewed files carry limits.

## Regression inventory

`FarBudgetPython` covers the complete matrix, identity and input refusals, sampled
statistics, originating-frame hitch joins, missing edit/bake evidence, Legacy
fallback, offline proposals, owner approval and per-world overages.
`FarBudgetRunnerPython` covers process custody, source completeness,
native-build refusal for synthetic clients, isolated invocation, deadline/spawn/exit
failures and final-index publication ordering. Both suites run without an engine.
The acceptance evidence inventory is
`tools/ci/acceptance/rows/render.far-budget-harness.json`.

`RenderSoakTraversalFixtures` checks both scripts. `RenderTraversalSoakSmoke`
runs the short route through the enforced resource checks. `SoakDriftCheckerPython`
covers slow leaks, steps, bounded noise, high-water plateaus, informational
timing, incomplete data, provenance, exit codes and atomic report publication.
It runs in CTest and the standalone Python suite.
