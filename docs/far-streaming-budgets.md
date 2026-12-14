# Far streaming budget measurements

Version v0.3.2 is in preparation. The issue #133 measurement harness is implemented;
representative native captures, measured proposals, approved numbers, enforcement,
qualification, merge and release remain pending. This document describes measurement
evidence, not the versioned acceptance receipt or production budget selection.

## Matrix and dependencies

`tools/perf/qualification/far-budgets.json` defines default, mountains, cave-dense
and edited fixtures, each with Quality and Performance profiles on 3840x1600 and
3440x1440 displays. These 16 groups expand into 32 settled/traversal cells. Every
capture includes its cold/settling observations and measured window. The measured
window is either a settled view or the complete pinned traversal; cold observations
are never silently removed from the memory, work or first-fill report.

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
Mountains and cave-dense have pinned poses and scripts but still use placeholder
hashes. Verify each native hash, update the matrix, traversal header and digest
together, and clear the marker and corresponding block before measuring those
worlds. Only the default world is ready today. The existing edit traversal
records dig/fill actions without proving a committed authority snapshot and
all-tier bake. Until issue #132 supplies that evidence contract, every edited
cell remains incomplete. Bake-generation changes alone cannot qualify it.
Missing inputs or dependencies produce incomplete cells. The runner refuses
malformed inputs, paths that escape the root and identity mismatches. Missing
measurements never appear as measured zeros.

## Running the harness {#running-the-harness}

Set `EVIDENCE` to a directory outside the checkout. Run the planner without
launching a client.

```sh
python3 -B -I tools/perf/run_far_budget.py --out-dir "$EVIDENCE/far-plan"
```

Each invocation requires a new output directory.
The command writes `review.md`, then `index.json` as the final publication marker.
An incomplete evidence index, including invalid source cells, returns exit 3.
Invalid invocation, matrix or fixture input and publication failures return exit 2;
a completely measured passing matrix returns exit 0. Because dependencies
remain unavailable, the committed matrix currently produces incomplete results.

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

## Long-traversal soak (issue #1422)

The soak checks slow memory, residency and frame-time growth during high-speed
travel. `tools/perf/fixtures/soak.traversal` consumes about 60 km at 100 m/s:
a figure-eight with two tangent 1000 m radius lobes, then a roughly 48 km
straight drift. Its 600 seconds of simulation are 18000 ticks at 30 Hz, the
existing measured-frame cap. A longer soak requires a separate engine change.
`tools/perf/fixtures/soak-smoke.traversal` uses the same shape for 60 seconds
(1800 ticks), with 300 m radius lobes. Wall-clock run duration depends on achieved
frame rate; one measured frame advances one simulation tick.

On the RTX 5070 Ti qualification host, use an evidence directory outside the
checkout and the runtime configuration required for Ladder far-tier observations:

```sh
mkdir -p /evidence/soak-YYYY-MM-DD
/runtime/luminumbra_client_app --no-audio --hidden-window \
  --render-benchmark /evidence/soak-YYYY-MM-DD/capture.json \
  --render-benchmark-schema v3 \
  --traversal tools/perf/fixtures/soak.traversal \
  --capture-size 3440x1440 --perf-profile performance \
  --render-benchmark-warmup 400
python3 -I -B tools/perf/validate_render_capture.py \
  /evidence/soak-YYYY-MM-DD/capture.json \
  --traversal tools/perf/fixtures/soak.traversal \
  --qualified-renderer 'NVIDIA GeForce RTX 5070 Ti'
python3 -I -B tools/perf/check_soak_drift.py \
  /evidence/soak-YYYY-MM-DD/capture.json \
  --traversal tools/perf/fixtures/soak.traversal \
  --json-out /evidence/soak-YYYY-MM-DD/soak-report.json
```

Replace `YYYY-MM-DD` with the run date before running the commands. These v1
traversals require schema v3; schema v4 requires a scripted v2 workload. The
traversal owns the measured frame count, so do not pass a separate frame count.
Retain the runtime/build identity, configuration, command, process log, capture,
validation result and report together under `/evidence/soak-YYYY-MM-DD/`. The first
native RTX 5070 Ti run and its evidence remain pending; this slice records no
native performance claim. CI runs only the fixture-parse smoke and Python unit
tests, never a native soak.

The checker reads existing exports and never launches a client. Its default is
**report-only**, printing findings and exiting 0. `--enforce` explicitly opts into
exit 1 when findings exist (0 otherwise). Invalid or unreadable input returns 2
in either mode. Unavailable and insufficient series never affect the exit code.
The project owner approved the duration, drift distance and tolerances below.
The soak stays a native-host report, not a required CI check, and the checker
stays report-only by default until the first native soak report is reviewed:

| Setting | Value |
| --- | --- |
| Full duration / consumed distance / straight drift | 600 s / about 60 km / roughly 48 km |
| Smoke duration | 60 s |
| Frame p50 / p99 relative growth | 5% / 10%, both with 0.25 ms absolute floor |
| Far-tier and GPU memory relative growth | 5%, with 16 MiB absolute floor |
| Heap / process memory relative growth | 5%, with 64 MiB absolute floor |
| Quarantine growth | More than 8 entries, absolute only |
| Far residency relative growth | 10%, with 8-count absolute floor |
| Strictly increasing bucket-step fraction | At least 0.8 |
| Settling fraction / consecutive equal-count buckets | 0.10 / 10 |

Repeat `--tolerance NAME=VALUE` to override a setting; the report then marks
the tolerances as not approved. Names are
`frame_p50_pct`, `frame_p99_pct`, `memory_pct`, `heap_pct`, `quarantine_abs`,
`residency_pct`, `monotonic_fraction`, `settle_fraction` and `buckets`.
Unknown names are invalid input. The checker drops the first settling fraction
of each series and requires at least five usable samples per bucket. Level
series compare first/last bucket medians and require relative growth, absolute
growth and the rising-step fraction together; flat steps do not rise. Frame
series use bucket p50 and p99, with nearest-rank percentiles
(sorted sample at `ceil(p * count) - 1`, zero-based). High-water series instead
compare the end against the sample at the two-thirds index of the post-settling
series, requiring relative and absolute growth in that last third. The report
retains bucket endpoints and separately labels that high-water baseline and end.
Only measured `far_budget.frames` rows are used; `far_world.frames` is out of scope.

Engine gaps:

- `ChunkGeometryPool::retired_count()` exposes quarantine size and `storage_bytes()`
  exposes pool storage, but no artifact exports either as a time series.
- Process memory `working_set_bytes`, `peak_working_set_bytes` and `private_bytes`
  exist only in `luminumbra.memory_watermark.v1`, a single snapshot from
  `RuntimeStateRecorder::write_memory_watermark` when `--memory-watermark-mb` is
  exceeded. There is no per-frame heap series.
- GPU memory over time is available per far tier in
  `far_budget.frames[].tiers[].memory`, with no whole-process or terrain-pool figure.
- Per-frame benchmark rows carry frame times; the far budget block carries tier
  residency counts and tier memory.

Until the engine exports heap, process-memory and quarantine series, supply a
host-side sampler's sidecar with
`--samples /evidence/soak-YYYY-MM-DD/samples.json` on the drift-checker command. A
whole-process GPU sampler can also fill the missing GPU total. This slice does
not implement a sampler. Sidecar format:

```json
{"schema":"luminumbra.soak_samples.v1","series":{
  "heap_private_bytes":{"kind":"level","samples":[[0,100000000],[1,100000000]]},
  "chunk_geometry_quarantine":{"kind":"level","samples":[[0,0],[1,0]]}
}}
```

Sample pairs are nondecreasing elapsed seconds and nonnegative finite values.
Recognised metrics are `heap_private_bytes`, `heap_working_set_bytes`,
`heap_peak_working_set_bytes`, `gpu_memory_bytes` and
`chunk_geometry_quarantine`. Use `high_water` for `heap_peak_working_set_bytes`;
other metrics accept `level` or `high_water` according to sampler semantics. Unknown sidecar names are
retained as extra series using memory proposals in their supplied units; they
cannot replace capture series. Missing instrumentation is listed as unavailable,
never as measured zero. JSON reports use `luminumbra.soak_drift_report.v1` and are
published by atomic replacement after validation.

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

Candidate per-tier resident/build/upload/byte ceilings, global streaming caps and
separately measured reserve are explicit unavailable fields. No cap or reserve
number is selected or enforced here. Native baseline capture and owner review must
supply those values. Source implementation, native verification, merge and release
status must continue to be reported separately.

## Regression inventory

`FarBudgetPython` covers the complete matrix, identity and input refusals, sampled
statistics, originating-frame hitch joins, missing edit/bake evidence and Legacy
fallback. `FarBudgetRunnerPython` covers process custody, source completeness,
native-build refusal for synthetic clients, isolated invocation, deadline/spawn/exit
failures and final-index publication ordering. Both suites run without an engine.
The acceptance evidence inventory is
`tools/ci/acceptance/rows/render.far-budget-harness.json`.

`RenderSoakTraversalFixtures` covers both soak scripts' parse, frame cap, bounded
positions, drift and speed. `SoakDriftCheckerPython` covers synthetic growth,
noise, plateaus, high-water and timing drift, missing data, input refusals,
provenance, report-only/enforcing exits and atomic report publication. The Python
suite is registered in both CTest and the shared standalone Python inventory.
