# Performance measurement

To find *where* time goes (which function, system or render pass, and which steps
are slow), see [Profiling](profiling.md). This page covers measuring whether a
change is faster.

Performance is evaluated per engine layer so a regression can be localized before
whole-frame profiling. Measurements compare a candidate revision with its base
using the same scenario, preset, compiler, operating system, CPU/GPU class, driver,
and runtime settings.

## Per-pass timings for render optimizations

Use the QA executable from an optimized [perf build](development.md). Run from
the repository root on a native GPU with OpenGL timestamp queries. This hidden
window diagnostic runs separately from the [render benchmark](render-benchmark.md)
and its visible-window qualification. Use a fresh output directory. In a POSIX
shell run

```sh
cmake --build --preset perf -j4 --target luminumbra_client_qa_app &&
build/perf/bin/luminumbra_client_qa_app --scenario perf_lever_timing \
  --hidden-window --no-audio --no-ui --no-menu-backdrop \
  --save-root "$PWD/build/lever-run/saves" \
  --runtime-artifact-dir "$PWD/build/lever-run" &&
python3 -B tools/perf/report_perf_levers.py build/lever-run/perf-lever-timing.json \
  > build/lever-run/perf-lever-deltas.json
```

The QA client writes `perf-lever-timing.json` (schema
`luminumbra.perf_lever_timing.v1`) alongside `last-known-runtime.json`,
`streaming-telemetry.json` and `shutdown.json`. The Python tool writes
`perf-lever-deltas.json` (schema `luminumbra.perf_lever_deltas.v1`). Both files
and the client log identify the adapter in `gl_renderer` with `vendor`,
`renderer`, `version` and a boolean `software` flag.

Exit 0 means all levers passed. Exit 1 preserves measured deltas in `levers`
and lists `regressions` and `refused` attributions. Exit 2 means invalid input
or an ineligible adapter. For structural fixtures only, pass
`--allow-software-renderer` to both the client and the report tool to inspect
software or Mesa D3D12 runs. The tool still requires a complete adapter record
and checks that all runs in a mirrored ladder sweep use the same adapter.

The scenario creates one `flat_lands` world with seed `424242`, settles uploads,
then holds the simulation tick and material animation time. It disables far
submission, temporal upscaling and metered exposure and enables GPU sky updates
for this run. Every measured and warmup frame gives the real water pass an
empty draw list so distant water cannot mask the dry-scene optimizations.
Six views pan from −90° to 60° at the same spawn-relative eye.
Each `path` entry gives yaw, pitch and solar time. The same sun is requested
twice so the deferred path can submit and then publish.

Gameplay defaults to same-frame sky LUT readback on all adapters. Native
measurements put the extra CPU cost of deferred readback at about 0.11 ms
per frame with no consistent GPU saving. The timing scenario explicitly
enables `sky_lut_async_readback` in its baseline and disables it in the sky
comparison. Settling frames and pixel captures keep same-frame publication.

Each round starts with all switches on (`off` is empty), followed by four runs
with one switch off. The order of those four rotates between rounds. The
render thread scopes the comparison to one frame at a time, overriding any
valid `LUMIN_PERF_LEVERS_OFF` selection. The first complete round warms both
paths and is discarded. `rounds` holds the eight measured repetitions with
per-frame `cpu_ms`, `gpu_ms` and work counters for these passes.

| Switch | Pass | Evidence required in each paired sweep |
|---|---|---|
| `static_prop_spatial` | `gbuffer` | The spatial index visits cells and rejects some candidates. Off scans the same entire prop population. |
| `water_caustics_skip` | `water` | No caustics draw on the dry path, one actual generator draw per frame with the skip disabled. |
| `opaque_copy_prune` | `opaque_snapshot` | The graph skips the unused copy. Off submits a texture copy each frame. The interval includes the decision. |
| `sky_lut_async_readback` | `sky_view_refresh` | Successful deferred submission and adoption per sun change versus successful synchronous GPU readback. CPU fallback cannot qualify. |

The validator also checks that other passes' work counters match at each
pose. A wet scene, absent props, GPU fallback or missing counter can prevent
attribution even when timings differ. Inspect the raw frames for that pass.
CPU time covers submission including in-pass waits. GPU timestamps bracket
the same region. The client resolves them after each frame, outside the CPU
intervals, so these numbers describe serialized pass costs.

For each clock the tool averages the six frames in a run, subtracts the
same-round baseline from the off run and reports the median of those eight
differences as `delta` in ms/frame. Positive means enabling the optimization
saved time. The `band` spans the smallest and largest paired differences.
Pairing limits slow drift and whole sweeps keep correlated views and adjacent
sky updates together. This is observed repeatability, without a confidence
level. The tool flags a regression if the upper end of either the CPU or
GPU band is strictly negative, even if the other clock improves. A band
that touches or crosses zero passes for that clock.

## Interactive performance HUD

The developer registry's `perf.hud` is available in Release and QA clients and
shown by default. Ordinary Settings and the F1 hub edit the same persisted switch;
`widget hide perf.hud` disables it too. Observed FPS and frame milliseconds use
the unclamped wall interval between frames, so slow frames are not concealed by
the gameplay delta clamp. UI submission is explicitly labeled CPU time, and
renderer counters appear only when their service is available.

The GPU profiler widget (F3 by default) reports selected timed passes, not a
whole-frame GPU measurement. Hiding either widget removes its draw/formatting
callbacks; existing GPU timer queries still run. An explicitly enabled shader
watcher also continues while its panel is hidden. The console snapshots bounded
logs only while displaying them. Capture overrides suppress developer widgets
without changing saved preferences. See [Developer console](developer-console.md)
for bindings, commands, registration and focus behavior.

## Shader program binary cache launch evidence

The cache is on by default. `LUMINUMBRA_SHADER_CACHE=0` disables it;
`LUMINUMBRA_SHADER_CACHE_DIR` overrides the cache directory. Graphics and compute
programs share the diagnostics. An unavailable cache emits one WARN line:

```text
[shader-cache] unavailable reason=<token> formats=<n>
```

Reason tokens are `missing_entry_points`, `switch_off`, `no_gl_strings`,
`format_count_out_of_range`, `no_cache_directory`, and `exception`. Store skip
tokens are `zero_length`, `too_large`, `short_write`, `unlisted_format`,
`write_failed`, and `exception`.

Client teardown emits this INFO line after renderer shutdown, in this exact order:

```text
[shader-cache] summary state=<enabled|disabled|unprobed> reason=<token|none> formats=<n> hits=<n> misses=<n> rejects=<n> stores=<n> skip_zero_length=<n> skip_too_large=<n> skip_short_write=<n> skip_unlisted_format=<n> skip_write_failed=<n> skip_exception=<n>
```

Numbers are unsigned decimal. `formats` is the last observed driver format count,
or zero before it was read; invalid negative counts are logged as zero. A successful
probe makes the session enabled, overriding earlier unavailability. Otherwise the
first unavailable reason is retained. `reason=none` applies to enabled and unprobed
sessions. Diagnostic fallback still compiles from source.

Teardown prints that summary on refused and failed runs too, so counters alone do
not prove a run. The client also logs one INFO line, only on its successful exit
path (exit code 0), after the summary:

```text
[shader-cache] run complete exit_code=0
```

Cold/warm launch evidence is only judgeable with that summary line followed by the
completion marker. Run
`python3 -I -B tools/perf/check_shader_cache_evidence.py --cold COLD.log --warm WARM.log --json`
(or supply either log alone). The checker judges the last summary in each log.
Enabled cold evidence needs stores and zero hits; enabled warm evidence needs hits
and zero rejects. Cold hits or warm rejects fail (exit 1). Missing summaries,
missing completion markers, disabled/unprobed sessions, cold runs storing nothing,
or warm runs without hits are unevaluated (exit 3); malformed input, a malformed or
repeated completion marker, or a marker before the last summary exits 2. All supplied runs must pass for
exit 0. Store skip counters explain why a cold run may have stored nothing.

Runtime boot metrics use schema `luminumbra.runtime_boot.v3`. The top-level
`shader_cache` object in `runtime_boot.json` has the same fields, order and tokens
as the summary line: `state`, `reason`, `formats`, `hits`, `misses`, `rejects`,
`stores`, `skip_zero_length`, `skip_too_large`, `skip_short_write`,
`skip_unlisted_format`, `skip_write_failed`, and `skip_exception`. State and reason
are strings; the other fields are unsigned integers. Both encodings use the same
in-memory diagnostic source and field formatter. The JSON snapshot is taken when
the artifacts are written; stores after that point are not included. The CSV
continues to contain per-frame metrics.

Validate captures before comparing their frame times:
`python3 -I -B tools/perf/compare_runtime_boot.py --cold COLD --fill FILL --warm WARM --json`.
Each directory holds a `runtime_boot.json`; any nonempty subset of roles works.
Warm captures require an enabled cache and at least one hit. Fill captures require
at least one store. A cold capture is only a baseline and is never refused for its
cache state. Refusals name the cause, exit 1, and emit no comparison. Invalid input,
including v1 captures without cache evidence and v2 captures without renderer
evidence, exits 2. Passing captures exit 0. With both cold and warm captures,
the tool divides cold by warm for p50/p95/p99 and rounds the ratios to four
decimal places. Zero warm timings or
unrepresentable ratios produce JSON `null`. Without `--json`, the tool prints each
capture and its refusal reason or `OK`.

The manual `test/performance/run_runtime_boot_metrics.ps1` runner accepts
`-CacheRole fill` or `-CacheRole warm` to apply these checks to its capture before
budget evaluation. Its default `-CacheRole none` skips the cache check. The
runner requires hardware renderer evidence for every cache role. Each run
copies `gl_renderer` and `shader_cache` into the observed block of `runtime_boot_summary.json`.

### Program creation and first-use measurements

The render thread runs the same shader variant manifest before startup's timed sky
precompute and during the staged `PrepareHorizon` step. This also covers menu
previews and direct entry, which can render before any staged load. The GPU sky
setting gates sky view, transmittance and multiscatter. Volumetric quality gates
froxel injection and integration. Glass accumulation and resolve, lightning overlay
and luminance reduction are prepared even when no pane, storm or meter is active.
The glass targets and meter readback ring still wait for use. Foliage scatter and
prefix already load at startup. Standalone Hi-Z, authored preview draws and
developer-only capture variants are outside the normal world manifest.

On shutdown, `[shader-programs] summary mid_frame_creations=<n>` counts nonzero GL
program names created inside `render_frame` since startup. This includes binary
loads, failed links and opt-in diagnostic variants. Loads and explicit reloads
between frames are excluded. Expect zero in normal play with unchanged settings.
First bind or dispatch can still cost driver time even when this count is zero.

Run the following from the repository root on a native Linux GPU with GDB and two
unstripped, matching `perf` builds. Set `BEFORE` and `AFTER` to their absolute client
paths. Each revision gets a fresh program cache, reused on its second launch.
Keep driver caches and graphics settings consistent. The first-swap timer starts
just before GDB launches the process and ends when the first buffer swap returns,
before display scanout. Both runs include debugger overhead, which can also inflate
the first frame's wall time. Repeat the block to compare medians.

```bash
set -eu
root=$PWD
out=$(mktemp -d)
echo "$out"
for rev in before after; do
  client=$BEFORE
  if [ "$rev" = after ]; then client=$AFTER; fi
  for state in cold warm; do
    run="$out/$rev/$state"
    mkdir -p "$run"
    (
      cd "$run"
      export LUMINUMBRA_SHADER_CACHE=1 LUMINUMBRA_SHADER_CACHE_DIR="$out/$rev/cache"
      gdb -nx -batch -return-child-result \
        -ex 'set disable-randomization off' -ex 'set print thread-events off' \
        -ex 'set auto-solib-add off' -ex 'tbreak glfwSwapBuffers' \
        -ex 'shell date +%s%N > start.ns' -ex run -ex finish \
        -ex 'shell date +%s%N > present.ns' -ex continue \
        --args "$client" --runtime-root "$root" --save-root "$run/saves" \
        --no-audio --no-menu-backdrop --no-ui --frame-attribution-csv \
        --render-benchmark "$run/benchmark.json" --render-benchmark-schema v4 \
        --traversal "$root/tools/perf/fixtures/edit.traversal" > launch.log 2>&1
      echo "$rev $state"
      echo "launch_to_first_swap_ms=$(( ($(cat present.ns) - $(cat start.ns)) / 1000000 ))"
      grep -E '\[shader-(programs|cache)\] summary' logs/luminumbra.log
      python3 -B - <<'PY'
import csv
with open("logs/frame-attribution.csv", newline="") as f:
    frames = list(csv.DictReader(f))
assert frames
for key in ("shader_load_ms", "shader_first_use_ms"):
    print(key, "frames over 12 ms in phase", sum(float(r[key]) > 12 for r in frames),
          "slow frames containing phase",
          sum(float(r["frame_ms"]) > 12 and float(r[key]) > 0 for r in frames))
PY
    )
  done
  python3 -B tools/perf/check_shader_cache_evidence.py --json \
    --cold "$out/$rev/cold/logs/luminumbra.log" --warm "$out/$rev/warm/logs/luminumbra.log"
done
```

The counts use the client's 12 ms slow-frame threshold across all loop frames,
including warmup. A slow frame containing first use can have other causes.
The base build may only print the cache summary. See the
frame attribution columns under "Continuous CPU attribution" in the [render benchmark guide](render-benchmark.md).

### Cold, warm and corrupt identity

Counters do not prove the cache is safe: the same fixed capture must render the same
pixels with an empty cache, a populated cache and a cache with a damaged entry.
`tools/perf/run_shader_cache_identity.py` runs one fixed capture three times against
one cache directory. The corrupt run starts after the driver damages the largest
entry (`--corrupt-entries N|all`, and `--corrupt-mode flip|truncate|garbage`). Every
client command carries `--hidden-window` and `--no-audio`; `--dry-run` prints the
plan without starting anything.

The runs only render the same pixels if presentation time and simulation are pinned
to the same ticks. Under the default benchmark schema both follow elapsed wall time
and the foliage shaders use that time for sway, so a cold run and a warm run that
start up in different amounts of time differ even with a healthy cache. Every run
therefore uses the render benchmark v4 scripted workload (`--render-benchmark-schema
v4 --traversal`, see `docs/render-benchmark.md`): presentation time holds zero during
startup, advances one fixed tick per warmup and measured frame, and holds the final
script tick for the screenshot frame. The script owns the world preset, the camera
and the measured tick count, so the runner has no camera, preset or frame options.
`--traversal` selects the script (default `tools/perf/fixtures/edit.traversal`, a
`luminumbra.traversal.v2` workload that holds the camera still); the runner copies it
into the evidence directory and records its digest. `--client` takes a bare name (a
`PATH` lookup) or a path such as `./luminumbra_client_app`, which is made absolute.

```sh
python3 -I -B tools/perf/run_shader_cache_identity.py --client <client> --out <new-dir> --dry-run
python3 -I -B tools/perf/run_shader_cache_identity.py --client <client> --out <new-dir>
python3 -I -B tools/perf/check_shader_cache_identity.py <new-dir> --json
```

The validator requires, in order:

- Pinned workload. Each run's own `benchmark.json` must be a
  `luminumbra.render_benchmark.v4` record of the recorded script (the script text must
  hash to the manifest digest) that completed every script tick, with identical
  adapters in the three runs. A v2 or v3 record, a missing or different script or an
  unfinished script exits 1. `--qualified-renderer` requires an exact `GL_RENDERER`;
  the report always names the adapter, so a software renderer is never mistaken for
  native evidence.
- Pixel identity: the warm and corrupt captures equal the cold capture (exact pixels
  by default; `--max-channel-delta` and `--max-differing-fraction` declare a
  tolerance).
- Cache behaviour: the warm run hits the cache, and the corrupt run refuses at least
  as many entries as were damaged, stores at least as many rebuilds, and replaces
  every damaged file with an entry that decodes (magic, version, key, length and
  checksum; the driver binary format is only the driver's to judge). A deleted file,
  a file left as damaged or a replacement that does not decode exits 1, as do a pixel
  mismatch, a missing refusal and a warm run without hits.

A driver that reports no program binary formats, or a log with no cache summary,
yields exit 3 (unevaluated) for the cache claims, never exit 0, while pixel identity
is still checked. A uniform reference capture is also unevaluated, because identical
blank images prove nothing. Manifests written by the earlier runner (capture schema
v1, no pinned workload) are refused with exit 2.

## Local commands

Use the `perf` preset for comparable measurements and `profile` when collecting a
Tracy trace. Both retain debug symbols and frame pointers; only `profile` enables
instrumentation.

```sh
if [ ! -e build/perf ]; then
  python3 -I -B tools/ci/rmlui_source.py init --root build/perf || exit
fi
python3 -I -B tools/ci/rmlui_source.py preflight --root build/perf || exit
cmake --preset perf "-DPython3_EXECUTABLE=$(python3 -I -B -c 'import sys; print(sys.executable)')"
cmake --build --preset perf --target luminumbra_server_app --parallel
python tools/perf/perf.py run \
  --workload server-smoke --layer end-to-end --preset perf \
  --build-manifest build/perf/performance-build.json --mode gating \
  --parameter ticks=30 --parameter autosave_ticks=30 --parameter surface_radius=1 \
  --parameter collision_radius=1 --parameter seed=1337 \
  --parameter world_preset=default --fixture-hash "$(git rev-parse HEAD:data)" \
  --evidence-contract server-smoke --evidence build/perf/server-smoke-evidence.json \
  --warmup 1 --samples 20 --output build/perf/server-smoke.json -- \
  build/perf/bin/luminumbra_server_app --smoke --preset default --seed 1337 \
    --ticks 30 --autosave-ticks 30 --radius 1 --collision-radius 1 \
    --artifact build/perf/server-smoke-evidence.json
```

Compare results only when their generated comparability keys match:

```sh
python tools/perf/perf.py compare \
  --base build/perf/base.json --candidate build/perf/candidate.json \
  --output build/perf/comparison.json
```

`bisect-eval` accepts the same arguments and returns `0` for good, `1` for a
confirmed regression, and `125` when evidence is not comparable. The runner uses
raw samples, median, p95, p99, maximum, and median absolute deviation. Its default
relative verdict requires at least 20 ordered base/head observations, a median
change of at least 5%, a paired two-sided sign-test p-value no greater than 0.05,
and an effect larger than three pooled median absolute deviations. Smaller or
underpowered changes are reported as warnings.

For populated fixed-tick stage measurements on default, mountains and
archipelago, use the [simulation budget capture command](sim-budget-telemetry.md).
It reports deterministic work separately from wall-time distributions and
leaves the normal server smoke artifact unchanged when disabled.

## Deterministic server budgets

A [smoke budget profile](@ref smoke-budget-profiles) compares each requested
stage or work counter with its inclusive per-tick cap. Repeated work in one
tick accumulates. With a residency request, the server also scans streamed
chunks after each completed update. The artifact's `residency` rows report
final logical CPU payload bytes, peak bytes across sampled ticks, final chunk
count and the configured byte limit. Mesh bytes include terrain and water.
The paired runs must agree on the work traces and residency summaries.
Check the byte rows independently with
`python3 -B tools/perf/check_residency.py --artifact smoke.json --profile profile.json`.

Use the [headless far count gate](@ref far-headless-counts) within its measured
workload. Native production tier limits require separate review. Timing and
A/B evidence for expanded qualification belong to v0.8.0.

## Measurement layers

| Layer | Representative evidence |
|---|---|
| Algorithms | Focused microbenchmarks for hashing, serialization, field updates, meshing, and allocators |
| Simulation | Fixed-tick phase timings, work counts, queue wait, and stable state hashes |
| World streaming | Chunk generation, activation latency, mesh/upload backlog, and residency counts |
| Networking | Encode/decode cost, snapshot size, fan-out, queue depth, and loopback latency |
| Rendering CPU | Frame and pass submission time, resource churn, draw/dispatch counts, and stalls |
| Rendering GPU | Timestamped pass durations, frame-time percentiles, occupancy, bandwidth, and captures |
| End to end | Deterministic scenarios covering startup, movement, populated worlds, and sustained play |

Every result records raw samples plus median, p95, p99, and median absolute
deviation. Averages alone are insufficient for frame-time or streaming analysis.
Warm-up samples are excluded explicitly and the retained sample count is recorded.

## Result states

A measurement has one of three outcomes:

- `evaluated`: the scenario ran and all evidence required by its workload
  contract exists. A comparison is evaluated separately only when both run keys
  match.
- `unevaluated`: the platform, hardware, tool, or required evidence was unavailable.
- `failed`: the scenario attempted to run but produced invalid evidence or crossed
  an approved regression limit.

An unavailable profiler or missing GPU is never reported as a pass. The
software-OpenGL workflow enforces a deliberately generous CPU/render-path ceiling
that catches gross regressions; it is not evidence of GPU performance.

## Comparability

Machine-readable results include a schema version and a comparability key derived
from the workload and version, allow-listed scenario parameters, fixture hash,
build preset, compiler identity and version, operating system and architecture,
CPU model, GPU and driver when applicable, renderer, metric schema, and sample
policy. Base and candidate results with different keys are reported as
unevaluated rather than compared. The key is recomputed during validation rather
than trusted from the file.

Fixture references are relative to the selected data root. The shared perf
resolver follows the native preset loader's lexical rule: normalize `.` and
`..`, reject an empty normalized path, and reject any path that escapes the
root. The native loader (`TerrainPresetLoader.cpp`) uses host filesystem rules.
Perf deliberately adds stricter portable parsing for authored references:
POSIX absolute paths and Windows drive, UNC, and rooted backslash paths
are refused on every host, including drive-relative forms such as `C:table.json`.
Traversal escapes using either slash spelling are also refused on every host.
These portable checks only reject references; accepted references are normalized
using the native loader's host rules without respelling them. On POSIX,
`extra\biomes.json` names a literal backslash filename, distinct from
`extra/biomes.json`; on Windows, both spellings use a directory separator.
Each normalized native path component is also checked for symlink targets
outside the root; in-root links remain valid.

`tools/perf/fixture_hash.py` checks tree entries physically before reading them,
preserving their native names (including literal backslashes on POSIX), and validates
authored `generation_params.biomes.table` references. Empty table strings still
disable biomes. When hashing a preset directory separately, pass
`--reference-root data` to select the root used by the engine. Simulation capture
and `prepare_server_comparison.py` select this root automatically and validate
before launching or copying fixtures. Enumerated names never pass through the
portable reference parser. AOV inspection checks its manifest and every
attachment against the capture directory before opening, stat'ing or hashing.
Referenced inputs must be regular files; directories, FIFOs, sockets and devices
are refused. Before hashing any file, reads check both the path's type and the
opened descriptor's type, using nonblocking open where supported so a FIFO
substituted before open cannot stall capture or comparison preparation.

The tree receipt remains path-component ordered, case sensitive, with each
entry framed as UTF-8 name, NUL, ASCII canonical SHA-256, and newline. Referenced
dependencies already included in that tree add no bytes, preserving its hash.
Other dependencies (including transitive references) are deduplicated by their
normalized data-root-relative name and appended after the tree receipt as
`NUL fixture-dependencies:v1 NUL`, followed by a compact ASCII JSON array of
`[name, canonical_sha256]` pairs, sorted case sensitively by name. JSON escaping
frames unusual filenames unambiguously. Missing in-root dependencies use JSON
`null` instead of a digest, retaining fallback behavior while making their
appearance visible. Preset-only hashes now include their referenced biome
tables; full data and common-tree hashes without extra dependencies stay unchanged.

### Re-baselining after a deliberate fixture change

Refusing to compare across a changed key is correct: if the workload's inputs
moved, base and candidate did not measure the same thing. But a fixture
sometimes has to change for a real reason, and every comparison against the old
base is then unevaluated, so the required check can never pass on its own.

The escape hatch is a tracked declaration at
`tools/perf/baselines/rebaseline.json`:

```json
{
  "schema": "luminumbra.performance_rebaseline.v1",
  "retired_comparability_key": "<64 hex characters>",
  "replacement_comparability_key": "<64 hex characters>",
  "reason": "why the fixture had to change"
}
```

It is deliberately narrow. It waives the comparability mismatch and nothing
else: a comparison that does evaluate and finds a regression still fails, and no
environment variable, workflow input or pull-request label can trigger a waiver,
because none of those leave evidence in the repository. It is also single-use —
both keys must match the transition exactly, so once the stored base advances
past the retired key the declaration stops applying and cannot quietly disarm
the gate for some later change. A declaration that matches nothing is recorded
in the comparison document as unapplied rather than silently dropped; a
malformed one is an error, not an ignored file.

A waived comparison reports verdict `rebaseline`, carries the reason, and is
visible in the uploaded evidence artifact, so it never reads as a clean pass.

Review it as you would the fixture change itself: confirm both keys, confirm the
justification, and delete the declaration once the base has moved past it.

Thresholds are added only after at least 20 clean paired runs on the intended
runner class. The committed policy uses relative base/head comparisons so machine
speed is not mistaken for an engine regression. No check may silently manufacture
a zero baseline or treat absent evidence as success.

The reviewed stability observation used to select this policy is recorded in
[`tools/perf/baselines/relative-calibration.json`](https://github.com/d-addison/luminumbra/blob/main/tools/perf/baselines/relative-calibration.json).
It preserves the workload, runner class, summary statistics, and hashes of the
untracked raw evidence without committing machine-scale trace data.

`world_load_bounded_test` is an opt-in local latency diagnostic. It performs
twenty cold interactive loads, records each observation, and enables named
watchdog reporting, but it has no absolute pass/fail duration. It is labeled
`manual` in CTest because hosted toolchains have materially different machine
speeds; the paired comparison above is the release performance gate.

## Automation model

Before merge, `Performance observations` runs portable runner contracts and the
path-routed software-OpenGL preview measurement. The contracts test synthetic
evidence and command construction; the preview measures rendering. Neither checks
populated shipping simulation budgets or the paired water timings.

The existing `Server smoke observation / base versus head` check also runs on
ready pull requests to `devel` when their merge-base diff can affect server
measurements. Common and server sources (including world, streaming, persistence,
water and simulation), client world sources, fixtures, runtime data/configuration,
world presets, build/dependency inputs, CI scripts/workflows, `tools/perf/**`
(including baselines), persistence tooling and unknown inputs run this check.
Documentation and other client-only source changes skip it; mixed changes run it.
Classification uses the base revision's policy, counts both sides of renames and
deletions, and runs measurements on missing/invalid policy or history, fork PRs,
and uncertain classification. A base revision predating the policy runs the lane
until the policy lands. Draft PRs skip heavy measurement; marking ready reruns it.
Ready `main` PRs retain the promotion check for all paths.

That Linux job builds base and candidate together and runs the same steps before
and after merge:

- Server smoke (30 ticks) and water smoke (300 ticks), seed 1337, with ABBA
  batches and 20 measured samples per revision. Both comparisons retain the 5%
  relative policy; water compares `water_phase_p95_ms`.
- Candidate shipping-default simulation capture on default, mountains and
  archipelago, with replay, 600 ticks, seed 1337, surface/collision radii 1 and
  autosave every 30 ticks. The existing capture and proposal scripts run, then
  `check_sim_budgets.py --require-complete` enforces the committed stage work
  limits. Proposal output is evidence; it never replaces the baseline.
- Comparison and simulation evidence uploads, including failed-run evidence
  where available. Capture, validation and budget failures fail the PR check.

The check name is unchanged; branch-protection settings are not changed by the
workflow. It uses standard `ubuntu-24.04`, four build workers, the existing
90-minute job cap and 20-minute capture-step cap. Allow roughly 48 minutes for
the paired lane plus up to 20 minutes for capture; cache misses and setup can
increase elapsed time within the job cap. This is an estimate, not a newly
measured hosted-run duration. Unrelated `devel` PRs allocate no paired runner.

After merge, pushes to `main` and `devel` still run these steps for every tip
with a nonzero predecessor, comparing the previous tip against the pushed SHA.
PRs compare the PR base SHA against the head SHA. These differing revision pairs
and runner timing noise mean pre-merge success cannot guarantee post-merge
success. Scheduled runs do not run the paired comparison; manual simulation
qualification remains opt-in. Missing or incomparable evidence fails measurement,
while an underpowered relative result is an explicit warning. Historical bases
without water-smoke or the compatible perf schema retain their recorded degraded
observation behavior. Windows and macOS exercise the portable runner contract
only; engine measurement on those systems remains expansion work.

Hardware rendering requires a labeled, fixed Windows runner with a pinned driver,
power profile, display mode, and background-service policy. That lane runs nightly
and on demand, retains raw captures, and should become merge-blocking only after its
availability and baseline stability are proven.

Compiler and dependency caches may reduce setup time. Build trees, benchmark
results, and blessed baselines are not restored as caches; results are immutable CI
artifacts, while approved baselines are reviewed repository data.

## Profiling and triage

Use the lowest layer that reproduces the regression, then correlate upward:

- Tracy supplies cross-platform CPU zones and frame timelines when enabled in a
  dedicated profiling build.
- Windows Performance Recorder/Analyzer and GPUView diagnose scheduling, I/O, and
  CPU/GPU queue interaction; RenderDoc or Nsight Graphics captures OpenGL frame state.
  PIX captures D3D12 only, so the client's PIX capture leg reports unsupported on
  OpenGL and names RenderDoc and Nsight instead of reporting a capture as started.
- Linux `perf` supplies sampled call stacks and hardware counters where runner
  permissions allow it.
- macOS Instruments and `xctrace` provide time, allocation, and GPU traces.

Profiling builds and captures are diagnostic evidence, not comparable benchmark
numbers. Preserve the exact scenario metadata and raw trace with the associated
measurement so a change can be traced from end-to-end symptoms to a subsystem and
then to code.

## Render capture state

Native client timings need a GPU running OpenGL directly, even with a hidden
window. On WSLg, use `DISPLAY=:0`, `WAYLAND_DISPLAY=wayland-0` and
`XDG_RUNTIME_DIR=/mnt/wslg/runtime-dir`. Check the startup `LUMINUMBRA:` line
for the GL vendor, renderer and version. A renderer such as
`D3D12 (NVIDIA GeForce RTX 5070 Ti)` identifies Mesa's D3D12 translation layer.
Benchmarks, boot metrics, profiling and timing scenarios refuse this layer
and software renderers before warmup. The
[`--allow-software-renderer` flag](render-benchmark.md)
permits diagnostics only. Timing validators reject both kinds of results
and captures with missing renderer evidence.

When sampling OpenGL with `perf.py run`, supply `--renderer opengl --evidence PATH`
and have the workload write its native JSON there on every iteration. The runner
includes `gl_renderer` in the comparability key and refuses device changes.

For Windows OpenGL GPU evidence with RenderDoc or Nsight Graphics, follow the
[GPU capture recipe](gpu-capture-recipe.md), including the separate timestamp run
and CPU-side PIX comparison.

The default `--render-benchmark` camera is `(8,56,8)`, yaw `35`, pitch `-6`,
with render time of day `0.04`. Streaming and rendering use that pose after
player simulation. Explicit `--cam-pos` or scene camera settings take precedence;
an explicit scene also overrides time of day and FOV. This ordering corrects
[#120](https://github.com/d-addison/luminumbra/issues/120): older default captures
reported a camera/time pin applied after rendering, then overwritten by the next
player and simulation update. Those captures cannot qualify the intended forest view.

Benchmark JSON includes `render_uniforms`, the linked geometry/static/lighting
shader state read while emitting the artifact, and `capture_context`, including
controller presence and the last position passed to world streaming. The readback
runs outside the measured interval. It observes the report frame; it does not prove
that every shader drew or that every measured frame used identical state.

With the real controller active, validate a default capture and separate explicit
camera/time overrides using the file-only checker:

```sh
python3 tools/perf/validate_render_capture.py forest.json \
  --position 8 56 8 --yaw 35 --pitch -6 --tod 0.04 \
  --require-controller --require-distinct-controller --require-geometry --require-settled
```

The checker reconstructs camera matrices and sun phase independently of reported
camera metadata. It rejects absent or inconsistent shader values. Use the actual
requested pose/time for override captures, and `--fov` to check an explicit FOV.
Keep hot reload, frame scans and interactive camera/settings changes disabled during
these controlled checks. Zero pending queues and camera agreement are separate
requirements; an elevated camera in empty air need not have a resident camera chunk.
Read actual framebuffer dimensions from the artifact. Short ordering regressions
are not performance measurements, and estimated resource totals are not measured VRAM.

### Matched terrain coverage attachments

For a coverage diagnosis, add `--render-benchmark-aovs <fresh-directory>` to a
render benchmark. The directory's parent must exist. This opt-in mode records
far-region readiness and camera-neighbourhood draw decisions on each warmup,
measured and capture frame. It then writes one additional, unmeasured frame's
`color.ppm`, `depth.pfm`, `position.pfm`, `normal.pfm`, `albedo.pfm` and
`material.pgm`, together with `manifest.json`. Use `--no-ui` for scene-only color.

The manifest identifies the rendered frame, view and actual G-buffer projection,
internal/output dimensions, jitter, time of day, per-region bounds, authority
revisions and draw decisions. `missing_after_eviction` and `stale_after_eviction`
separate absent tiles from resident tiles awaiting a tier/authority rebuild.
Live-chunk rows retain prepared mesh versions, uploaded versions, pool residency,
and visibility from the actual G-buffer culler. They cover prepared renderable
snapshots, not every requested world chunk; truncation beyond 8192 rows is explicit.
Readiness and submission counts do not establish per-pixel coverage.

PFM attachments contain unscaled floating-point values, bottom row first, with
endianness declared by the PFM scale sign. Position and normal are view-space;
normal is decoded from the production octahedral encoding. TAAU state and jitter
are recorded; keep TAAU disabled for spatial coverage comparisons because its
color contains history. Depth is OpenGL window
depth with the convention recorded in the manifest: current reversed-Z uses
clear value 0; historical forward-depth packets use 1. PPM and PGM use top-down
rows; PGM stores the material ID,
including clear ID 255. Ignore position/normal/material values where depth is
clear. These are the deferred attachments from the same rendered frame as color;
they do not represent all transparent-surface contributions to final color.

The historical `--render-benchmark-aovs-bypass-camera-region-guard` option now
remains only for command compatibility and has no rendering effect. Ordinary
terrain and water use the same 176 m fragment exclusion in all regions, including
the camera region, instead of suppressing that entire 512 m region. The effective
`camera_region_guard_bypassed` receipt field is false. Near exclusion still applies
when live geometry is missing; it does not authorize heightfield fill over caves
or edits. Compare separate parent/candidate ordinary captures to qualify changes,
retaining each source/binary identity.

Existing output directories are refused. Successful publication requires every
attachment and a final complete manifest; a failed capture exits nonzero and
cannot replace earlier evidence. Limits are 8191 warmup plus measured frames and
16,777,216 pixels per internal/output image. Diagnostics add CPU work during the
run, so their timing observations are labelled instrumented and must not be used
as ordinary-play performance results.

See [Terrain coverage diagnostics](terrain-coverage-diagnostics.md) for a recorded
same-camera guard/bypass pair, original images, provenance joins and reproduction
commands. Its coverage findings do not qualify a production ownership policy or
ordinary-play performance.

The paired server lane prepares an explicit common historical workload in isolated
`base/perf-common` and `head/perf-common` roots. Both checkouts compile the same
guarded fixture adapter, selected only by `.perf-controlled`, to pin legacy
simulation gates, tuning and finite hydrology. Autosave is explicitly zero. The
receipt records source hashes and the shared resolved-input identity used by
simulation-budget capture, including the preset tree, resolved transitive biome
tables, systems.json and the control marker. Generated saves do not enter that
input hash. This measures a common workload with the existing 5% limit; a fixture
transition alone is not a pass.

Native candidate simulation-budget capture runs separately without that marker and
requires effective active regions, High water, finite hydrology, weather rain/events
and allocated stateful aether. Its repeated stage traces supply the existing budget
proposal process. CI enforces the committed work ceilings with `--require-complete`;
changing them requires captured evidence and review, not automatic re-pinning.

## Regional admission measurement reports

`tools/perf/regional_admission_report.py` produces a file-only diagnostic report;
measurements on representative native worlds remain pending. Workload recipes are
inventoried in `tools/perf/fixtures/regional-admission-workloads.json`: populated
shipping rosters, mixed cadence with boundary crossings, and growing frozen history
with fixed active work. Recipes describe required evidence; they do not configure
or launch those workloads. Ordinary smoke captures alone do not establish the
mixed-cadence or frozen-history cases.

Use `capture_sim_budget.py` for captures; its command already selects both
`--planted-roster` and `--ecology-roster`. For the committed budget identity, use
seed `1337`, `--ticks 600 --radius 1 --collision-radius 1`. Retain all three preset
artifacts and `capture.json` externally. The report reuses the validated loader:
shipping simulation gates, populated work, complete timer/work traces and matching
replay hashes are required. It requires the resolved fixture hash and preset-tree
hash, and retains source revision, dirty status and executable SHA-256.

Add `regional-admission.json` inside each capture directory with schema
`luminumbra.regional_admission_evidence.v1` and these fields:

- `workload`: one recipe identifier from the workload manifest.
- `setup`: an `{ "artifact": "setup.json", "sha256": "<64 lowercase hex>" }`
  pin. Hash the actual UTF-8 file bytes, including line endings.
- `build`: nonempty strings for `compiler`, `build_type`, `cmake_options` and
  `instrumentation` (use an explicit `none` where appropriate).
- `host`: nonempty strings for `os`, `cpu`, `gpu`, `driver`, `power_profile`,
  `cpu_affinity` and `background_services`. Include relevant versions/settings.
- Optional `path_evidence`: a map from preset name to an artifact/SHA-256 pin for
  a path receipt. Missing receipts leave coverage unevaluated; invalid, stale,
  unreadable or escaping references refuse the report.

The setup document uses schema `luminumbra.regional_admission_setup.v1`, a
nonempty `preparation` procedure, an `inputs` list of artifact/SHA-256 pins for
all additional preparation inputs (empty for ordinary shipping rosters), positive
`active_regions`, nonnegative `frozen_history_records` and `boundary_transitions`,
and distinct positive integer `cadence_ticks`. Mixed workloads require at least
two cadences and a positive transition count; history workloads require positive
frozen history. These setup values describe the intended preparation; path
receipts must separately establish what ran. Hash every additional resolved input,
including initial-state data, rather than recording only a filename. References
are confined to the capture directory and use the shared portable regular-file
reader. Diagnostic bounds are three preset artifacts of at most 64 MiB each,
1 MiB per metadata/setup/receipt JSON, and sixteen additional inputs of at most
64 MiB each. These bounds do not alter simulation limits.

First run the report without path receipts to obtain `workload_sha256` and each
preset's `capture_sha256`. This hashes the canonical object containing
`artifact_sha256` and `build` from the report, binding the receipt to the source
revision, dirty flag and executable hash even if two builds emit identical artifacts.
`artifact_sha256` hashes canonical artifact JSON (sorted keys, compact separators,
ASCII escapes), rather than original artifact bytes. Attach observations
from retained native diagnostic traces in a receipt with schema
`luminumbra.regional_admission_paths.v1`, those two hashes, and `observations`:
`[{ "path": "entity_admission", "tick": 1, "count": 3 }]`. Use the path names
in the workload manifest. Each path/tick pair must be unique, ticks must be inside
the capture, and counts must be unsigned 64-bit integers. Only positive counts
establish exercise; empty or zero observations remain unevaluated. Receipts are
supplied evidence, not instrumentation generated by this tool. In particular,
nonzero `crops` or `events` stage work does not prove crop birth or event
continuation, and no stage total proves ground settlement. Preserve the source
traces and the procedure used to derive each receipt alongside the evidence.

```sh
python3 -I -B tools/perf/test_regional_admission_report.py
python3 -I -B tools/perf/regional_admission_report.py EVIDENCE_DIRECTORY > REPORT.json
python3 -I -B tools/perf/regional_admission_report.py BEFORE_DIRECTORY --compare AFTER_DIRECTORY > COMPARISON.json
python3 -B tools/perf/check_sim_budgets.py EVIDENCE_DIRECTORY tools/perf/baselines/sim-budgets.json --require-complete
```

Reports retain p50/p95/p99/maximum timings, complete deterministic stage and
available work-item traces, world/replay hashes, path coverage and workload
identity. Historical captures without work-item counters label that comparison
unevaluated. Timings are observational and never override changed work or hashes.
Comparison reuses `sim_budget_compare.py` and requires identical recipe, setup,
resolved fixture/preset hashes, seed, ticks, radii, build settings and host settings;
revision and executable hashes may differ and remain visible on both sides.
Different frozen-history sizes are separate workloads: inspect their reports
while holding active preparation fixed, rather than treating them as a matched
timing pair. Run the existing budget checker separately; a report is not a budget
pass, and committed operation ceilings remain enforced and unchanged. No speedup,
regression or native operation-bound qualification is claimed by this tooling.
