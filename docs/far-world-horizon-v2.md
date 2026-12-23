# Far world horizon v2 (FW slice D)

The default requested far-world mode is **Ladder**, both in compiled configuration
and packaged `data/common/systems.json`. To opt out, set
`render.far_world_ladder.enabled` to `false` in that file before starting the client:

```json
{"render":{"far_world_ladder":{"enabled":false}}}
```

Merge this entry into the existing document. Missing configuration or an absent
flag requests Ladder. The per-user `settings.json` overlay reads only `user.*`,
so it cannot override this render flag. Use `--systems-config <path>` to load
a systems document containing the render flag. There is no dedicated far-mode
CLI flag or environment override. Restart the client after changing the setting.

## Selection and fallback

A Ladder request installs the saved-world host. At a simulation boundary with
settled streaming and no pending publication, the controller attaches the
committed source and copies published live and parked changes. The renderer
keeps Legacy until it has admitted an immutable target for the camera's wanted
tiles. A world swap retires that binding. Coverage and submission are separate
checks, so selecting Ladder alone cannot qualify a baseline.

The log, GPU profiler and measured `far_world.frames` report requested mode,
effective mode and the selection refusal. Check transitions after startup.
A Ladder request can select Legacy for any of these reasons.

| Selection refusal | Cause |
| --- | --- |
| `ImmutableAuthorityUnavailable` | Waiting for a saved session, publication boundary or first immutable target, or a missing, retired, stale or invalid source. Preview, paused, paired and submission-disabled passes do not drive capture. |
| `HostAttachFailed` | The session could not enable the producer or return a current binding. See the binding error for detail. |
| `MissingLimits`, `AdmissionFailed` | Incomplete finite limits, exhausted memory, work, source or deadline allowance, or a refused capture or handoff. |
| `InvalidRequests`, `SpanRejected`, `SpanHistoryExhausted` | Invalid epoch, numeric profile, tile or coverage request, unsupported vertical extent or no remaining span history. |
| `InvalidCavePolicy`, `CavePolicyMismatch` | Absent or unsupported cave field, or one different from the bound authority. |
| `WaterUnavailable`, `WaterSpanRefused` | Missing water authority or a water extent outside the permitted span. |
| `BackendUnavailable`, `ShaderProgramUnavailable` | Missing backend or current context, or an unlinked Ladder geometry, instanced static mesh or skinned mesh G-buffer program. |
| `PreviewOverride`, `OffscreenSuppressed` | Preview forces Legacy. Offscreen preview also disables advance and submission. |

A preparation refusal can switch to Legacy in the same frame. A suppressed
draw or `submission_refusal` alone leaves the selected mode intact.

## Reference admission and coverage test

`DefaultPresetAdmitsLadderWithinQualificationWarmup` reads the default preset,
seed, camera position and warmup from the far-budget matrix. The standard test
checks full-set capacity and builds one tile per tier plus V2 at `(-3, -1)`
from the saved world. A temporary pool reservation simulates the last two V2
workers sharing scratch after 22 uploads. The test requires one rejection
and a successful retry within the space left after 23 uploads. It drains the
job system, uploads to a fake GPU backend and checks all-tier coverage. The
extended release test exercises all 116 wanted tiles without a client. It
times the first accepted target from the initial request, including source
reads and planning, against the 90-second cold deadline. Run this test on an
idle host. The short and extended tests also check deterministic sample counts.

```sh
cmake --build --preset release --target common_tests --parallel 2
LUMINUMBRA_TEST_FULL_FAR_CAPTURE=1 ctest --preset release --no-tests=error -V \
  -R '^FarWorldSessionController.DefaultPresetAdmitsLadderWithinQualificationWarmup$'
```

At the reference pose, the V1 tile at `(-1, -3)` requires 358,959 vertices
and 2,067,522 indices including water. The V3 tile at the same coordinates
uses 982,296 terrain indices and 1,002,852 combined indices. Session tiers
V1 through V3 allow up to 524,288 vertices and 2,621,440 indices per combined
mesh, within the existing 16 MiB conversion and upload limits.

The headless reference took one source frame, four planning frames and 221
admission frames. The frozen set retained approximately 502, 278, 175, 124 and 112 MiB
in tiers V1 through V5. The session limits allow serving and target sets to
coexist during a refresh and reserve space for tile builds. These figures
describe a headless CPU capture. Native GPU coverage and performance still
require separate measurement.

### Cold sampling

During initial planning the producer can retain the 131 by 131 height and
water columns, including the normal halo. Coverage still uses only the inner
129 by 129 heights. Scratch is charged to the source pool and released as
each tile is consumed or the transaction ends. Reuse requires a complete
tile, the same accepted source, world, terrain generation and field identity.
If scratch is unavailable the producer samples the columns again.

After validating all terrain contributors, a tile with no terrain overrides
needs one density sample per lattice node. The producer evaluates short rows
under the world sampling scope and preserves both pristine and composed
records. The box filter reuses the four horizontal tap heights and cave caps
down each column while evaluating all eight 3D taps in the original order.
Each node and fingerprint record still consumes a pump operation. Tiles with
terrain authority retain the live, parked and committed point resolvers.

The saved reference reports 74,341,452 density samples, 7,902,384 height
samples and 9,953,380 water samples. These counters include resolver calls.
Published edits can change them. The scalar comparison test covers all five
tiers and both cave policies across partial pumps.

## Rejected session requests

The scheduler checks for 64 MiB of free space before dispatch. Growing a
buffer requires room for both buffers, sibling scratch and resident data.
In the native capture the V2 pool peaked at 797,564,692 of 805,306,368 bytes.
The headless overlap test reproduced a 29,360,128-byte vertex allocation
with 787,995,898 bytes in use. The capture recorded only the peak and refusal
count, so the worker's exact figures on that run are unknown.

After a pool refusal or interrupted dispatch, the scheduler returns the tile
to `Wanted` for one retry. It drains that tier's workers and retained results,
then runs the retry alone through upload. Frame attempt and byte limits still
apply. Benchmark warmup stays active while the retry is outstanding.

Each rejection produces one `Far ladder request rejected` warning with the
tier, key, publication serial, requested and resolved spans, reason, limits,
attempt number and retry decision. For `PoolAdmission`, `requested_bytes`
and `used_bytes` come from the failing worker's reservation check. An
invalid request, a hard limit or an exhausted retry leaves the tile in
`RequestRejected` and ends the refresh with `AdmissionFailed`. The failed
tile cannot qualify as covering. A new publication can retry it.

The refresh receipt reports `Complete` only after all target pairs cover
with complete water. Cancelling a session while it waits for a tile records
`Cancelled` even if the source and preparation stages finished successfully.
The cold fill clock starts before preparation, independently of this receipt.
When the first accepted publication advances the bake generation from zero,
the measurement starts an `edit_bake` event. A successful bake leaves any
earlier cold timeout in the report.

## Live refreshes

The owner compares a live water publication with the integer grid in the
current capture. A depth change below 10 mm in every cell can wait when the
bed, resolution and wet cells are unchanged. Five successive 2 mm rises
therefore request a refresh. A shoreline crossing requests one immediately.
Missing or ambiguous ownership, an invalid grid and notifications from other
threads take the ordinary dirty path. Every capture still copies exact depths,
including smaller changes. Simulation, saves and near-water mesh invalidation
keep their own cadence.

During play, source assembly, coverage planning and admission share a 2 ms
yield point per prepared frame. The 32,768 operation ceiling and the source
and transaction deadlines still apply. The owner takes the bounded live
snapshot at one publication boundary. The I/O executor handles one
[batch of saved windows](@ref far-read-scheduling) at a time. A busy queue
costs a retry on a later frame. The owner checks each result and merges it
in canonical order. A slice can finish its
current operation, including the snapshot or a short sampling batch.
Explicit save and retirement fences drain a running read.

To confirm on a native run, keep regional water ticking after all tiers
settle. Hold the camera and committed generation fixed. First exercise
1000 to 1002 mm with no shoreline change, then cross the threshold. Join
`frame_samples[]` to `far_world.frames[]` on `frame`. Record `cpu_submit_ms`,
`frame_wall_ms` and, on builds with the preparation timer,
`cpu_far_session_ms`. Check the maximum as well as the distribution by
stage. Use changes in `refresh_work.source_copied_bytes`, `source_read_bytes`,
`source_decode_work`, `source_ms`, `capture_work`, `admission_work` and
`admission_height_observations`. These counters accumulate within a refresh
and reset when the next one starts. Source time measures owner work.
The log receipt's `elapsed_ticks` includes waiting for I/O.

Small oscillations should leave the serials and counters unchanged.
For a completed refresh compare `world_epoch`, `committed_generation`,
`serving_committed_generation`, `serving_serial`, `target_serial` and
`manifest_fingerprint` with a reference at the same publication.
Check `effective_mode`, `latest_target_ready`, `coverage_settled`,
`tiers[].settled`, `refusal`, `source_error`, `capture_error`,
`submission_refusal` and `suppressed`. Require the refresh receipt to finish
with `outcome=Complete`.

## Native diagnostics measurement

`--far-ladder-diagnostics` labels a calibration run. Production and calibration
share the same authority path. An explicit Legacy request skips attachment in
both cases. Only benchmark warmup gets a larger bounded slice of planning and
admission work. Warmup reads saved windows synchronously under the same
read limits and deadlines.

The client logs one `Far ladder refresh request` when it starts a transaction.
`reason` identifies `initial`, `wanted_set`, `retry` or a source change
(`terrain`, `water`, `membership`, `saved_source`, `all_dirty`, `overflow`
or `capture_request`). `source_frame` is the first controller pump that saw
the pending source change, or zero for a camera-only or initial request.
`start_frame` and `warmup` describe when the request actually started.
These are renderer frame IDs, which include loading and extra warmup renders.
The terminal receipt repeats `reason` and `start_frame`. A change can wait
behind an active build until the pump after completion.

Check `far_world.frames[].refresh_work` across the measured window. Its
counters accumulate within a refresh and retain the completed values while
idle. A new source read and reset of `capture_work` and `admission_work`
can precede a change in the reported serials. Live water can change within
one committed generation. The old tiles can still cover while a new target
is in admission, when `latest_target_ready` and `coverage_settled` are false.
This starts on the pump that finishes planning, even before the first
admission operation. Compare per-frame `frame_samples[].cpu_far_session_ms`
with changes in the work counters to identify costly pumps.
For a settled fixed-view v3 run, expect unchanged counters, both flags true
and no further refresh receipt at shutdown.

Benchmark JSON records the normal Ladder binding in `far_world.session_binding`
and leaves `far_world.diagnostics_binding` inactive. Calibration uses
`diagnostics_binding` alone. Both records use the same fields. The booleans
`enabled`, `attempted`, `attached` and `refused` describe the binding lifecycle.
`refusal` names the reason, `error` retains at most 255 bytes of host error text,
and `epoch` is the uint64 world epoch passed to configuration.
`enabled:false` means that binding is inactive. When systems.json
suppresses the flag, `error` names the disabled setting. A failed host
attachment records `HostAttachFailed`. Older captures can report `refusal:"None"`
after a failed attachment, so inspect `refused`, `attached` and `error` together.
Missing cave policy records `InvalidCavePolicy`.
The validator requires an enabled binding for an attempt. Both attachment
and refusal require an attempt and are mutually exclusive.

The capture validator treats a capture as a diagnostics request when
`cli:--far-ladder-diagnostics` is in `debug_overrides.active` (v3 and later) or
when `far_world.diagnostics_binding`, which every schema records, shows any
of `enabled`, `attempted`, `attached` or `refused` true or a non-empty `error`.
A v2 capture has no `debug_overrides`, so its binding alone carries the request;
a default binding (all false, empty `error`) is not a request. A request whose
measured frames never have `effective_mode:"ladder"` is rejected, even without
`--ladder-baseline`. The error
includes the measured frame count, effective-mode and selection-refusal counts,
and binding refusal name/text, or says the binding outcome was not recorded.

For the native reference pair, merge `render.far_world_ladder.enabled:false`
into a systems document for the Legacy run. Pass it with
`--systems-config legacy-systems.json`; omitting the diagnostics flag alone
still requests Ladder because systems.json defaults to Ladder. For example,
add these arguments to the otherwise identical capture commands:

```sh
# Legacy reference: legacy-systems.json contains the disabled render setting.
--systems-config legacy-systems.json --declare-render-overrides legacy-overrides.json
# Ladder measurement: ladder-systems.json leaves enabled true or absent.
--systems-config ladder-systems.json --far-ladder-diagnostics --declare-render-overrides ladder-overrides.json
```

`--systems-config` is outside the benchmark's known option list and must be
declared as `"cli:--systems-config":"legacy-systems.json"` (or the Ladder path).
The Ladder declaration also includes `"cli:--far-ladder-diagnostics":"true"`.
Use v3 for `--declare-render-overrides`, whose object must exactly match all
observed render overrides. When supplying `--runtime-artifact-dir`, declare
`cli:--runtime-artifact-dir` with the same argument in the override file.
The Ladder run must show effective Ladder on settled
measured frames; use `--ladder-baseline` to require every measured frame to meet
the full Ladder coverage and authority checks. Keep profile, capture size,
warmup and measured frame count identical within each reference pair.

### Far-budget calibration and production {#far-budget-calibration-and-production}

Use `tools/perf/run_far_budget.py --calibration` for the session-authority
measurement. The runner requests `--far-ladder-diagnostics` and declares
`"cli:--far-ladder-diagnostics":"true"` alongside the systems configuration.
The binding must be enabled, attempted and attached at a nonzero epoch, with
no refusal or error. Every measured frame must serve the current session
target at that epoch. Each accepted budget observation must also belong to
that epoch and carry a nonzero target serial. Session frames leave the fixture
identity at `"0"` and identify authority through the manifest, serials and
committed generation.

Capture production evidence in a fresh directory without `--calibration`.
Production requires inactive diagnostics. For a saved world, the attached
session epoch, manifest fingerprint and current serving target must validate
just as in calibration. Explicit fixture captures still require a nonzero far
fixture identity. Both runs reject any measured Legacy fallback, selection or
submission refusal, or suppressed submission. A diagnostic run cannot
qualify production even if it passes every timing check. If the normal
preset falls back to Legacy, production qualification stays blocked.
See the [paired runner commands](@ref running-the-harness).

## Legacy refusal fallback

Effective Legacy advances and submits terrain and its water sheets after a
Ladder refusal. If preparation changes the selection from Ladder to Legacy,
the same frame advances Legacy once; successful Ladder preparation does not
advance Legacy. Initial suppression and suppression published by preparation
prevent that fallback update. This transition uses the existing bounded Legacy
build and upload queues; it does not wait for cold terrain to become resident.

Legacy upload freshness is region-scoped, so unrelated authority updates do not
starve completed terrain and water builds. Local and halo authority changes,
parameter changes and invalid immutable payloads still reject stale builds.
Tree impostors require resident terrain support: submitted or resident live
terrain, or confirmed resident terrain from the selected far renderer. Unknown
far coverage refuses the impostor and retains the available mesh LOD fallback.

Registered CPU selection and source-contract regressions cover preparation
refusal, suppression and successful Ladder preparation. Existing terrain/water
and impostor regressions cover residency and ownership. Native re-capture of
the preview and archipelago horizon remains pending for issue #867; these
checks do not establish native visual qualification or close that issue.

`farlod-horizon-analysis.json` keeps the historical
`luminumbra.farlod_horizon.v1` keys and thresholds. Its most-converged legacy
aggregate is historical evidence; it cannot qualify ladder coverage.

The adjacent `farlod-horizon-ladder-oracle.json` uses
`luminumbra.farlod_horizon.v2`. It retains the historical legacy compatibility keys and
adds `expected_stations`, `stations`, `complete`, `ladder_checked` and
`ladder_water: "absent_S13_out_of_scope"`. V2 qualification checks every station.
Legacy evidence always has `mode: "legacy"` and `ladder_checked: false`.

Each station contains its name, camera world XYZ/yaw/pitch, elapsed settle time,
readiness, paired capture preservation, independent-oracle input (`ladder`),
legacy counts, and a retained post-submission `snapshot`. The snapshot records:

- requested/effective mode, selection and submission refusals, suppression;
- world epoch, frame, content/bake identity, actual plane, numeric policy;
- separate `requested_cave_policy` and `bound_cave_policy` values (0 for
  BandLimited, 1 for BoxFiltered), with JSON `null` for an invalid request or
  absent immutable fixture; Ladder qualification requires both to match;
- whether advancement and successful submission occurred, actual draws/indices;
- five tier rows: wanted/pending/building/ready/settled, Uploaded/Empty pairs,
  current covering, rejected/budget latches, cumulative range/budget eviction
  and stale rebuild transitions, retained subtotals and pool observations,
  actual draw/index/refusal counts;
- frame upload attempts, debited bytes, successful bytes and horizon refusal;
- value-only desired and retained built identities, requested extensions,
  built spans, eligibility, current/span flags and Uploaded/Empty states.

GPU bytes are **logical buffer stores**, including the ownership reservation.
Pool values are asynchronously sampled diagnostics, never an atomic admission
snapshot. Retained pair counts can remain positive after stale rebuilds or failed
draws; they do not establish current coverage or actual GL submission. Cumulative
stale rebuilds count accepted identity changes with a retained Uploaded/Empty
pair. Range eviction counts removal from the current wanted manifest, once per
transition (retained ledger history does not increment it repeatedly).

`FarWorldDiagnosticSnapshot` owns fixed storage for 512 tiles and five tier rows.
The renderer's integration byte charge includes it. Per-frame capture has no heap
allocation, borrowed resource pointer, string or callback. JSON serialization is
performed only when a recorder or scenario requests output.

Paired OFF renders replay the retained prepared frame through the selected
submission seam. They keep selection, plane, live snapshot, camera, residency,
jitter, previous transforms and wall-clock inputs. Previous transform/time inputs
are retained before the ON epilogue and restored after the OFF dispatch. They freeze scheduling and do
not publish a second far diagnostic or consume another frame allowance. GPU
queries and exposure readback submission are suppressed during replay. The
TAAU adapter snapshots the ON history read identity/index and reset flag before
dispatch. OFF resolves from that input into a dedicated scratch texture/FBO;
it never writes or swaps history or advances jitter. The ON resolve path is
unchanged. Changed view/projection, zoom, near/far planes, target dimensions or
temporal identities refuse replay. RAII restores entry GL bindings/render state,
submission cursors, stage trace and CPU telemetry on success and exceptions.
The injected accessor also journals each touched VAO (element buffer, vertex
buffers/offsets/strides/divisors, attribute formats/enables), FBO (attachments,
levels/layers and draw/read selectors), and program's default-block uniforms
before its first mutation. Repeated cascades retain the original snapshot. The
same RAII guard restores object configurations on success, stage exceptions and
begin exceptions; context bindings are restored after the objects. This work is
confined to the diagnostic replay; normal ON frames only check an inactive hook.
Texture/sampler parameters and buffer-store allocation are established outside
dispatch or suppressed during replay. OFF image/intermediate and submission
payload writes are render outputs, rather than object configuration snapshots.
`FarWorldReplay.h` provides the same transaction and resolve plan to GL-free fakes.

Required station poses come from the rendered camera: eye yaw 0/90/180/270,
pitch 0, and elevated yaw 45/pitch -20 degrees. All stations share XZ; eye
stations share Y, and elevated Y must be eye Y + 78.2 m (80 m versus 1.8 m
above the same terrain). Orientation and position comparisons allow 0.05
degrees/metres of serialization tolerance.

Qualification requires every named station to settle within 90 seconds. Each
station's expected tile set and tier counts must exactly agree with the independent
coverage oracle. Its current coverage must contain every expected tile and no extras,
match binding/bake/span generations, span its requested extension, and have zero
rejected tiles and draw refusals. Every Uploaded pair must establish successful
indexed submission. Each nonzero draw tier must have triangle-aligned indices
and at least three indices per draw; aggregate Ladder draws/indices must equal
the tier sums. Legacy aggregates retain their separate historical submission
counts and do not claim ladder tier submissions. Entirely Empty fixtures can cover with zero draws and zero
retained GPU stores. Missing stations/tiles/tiers, stale cameras/frames/bindings,
wrong mode/plane, incomplete records, malformed or truncated JSON, and duplicate
keys fail. V2 never selects the most-converged station for qualification.

The independent arithmetic formerly in `tools/gates/far-ladder-oracle.ps1` now
lives in `tools/gates/far_ladder_oracle.py`. The PowerShell facade and stdlib tests
share that one implementation, which reads no engine code. Historical aggregate
assertions run on the retained legacy aggregate in addition to the complete
per-station validator. Null aggregate camera data, empty expected vectors/tier
counts and nonzero aggregate stale tiles fail through the combined gate path. File-only verification:

```sh
python3 -B -m unittest discover -s tools/gates -p test_far_ladder_oracle.py
python3 -B tools/gates/far_ladder_oracle.py validate ARTIFACT --renderer ladder
```

The Python validator and PowerShell gate default to Ladder. Explicit Legacy
evidence requires `--renderer legacy` (Python) or `-FarWorldRenderer Legacy`
(native gate). The native gate also requires the config opt-out above; its
renderer selector validates evidence and does not override the client setting.

Native default gate command (requires immutable authority; not executed here):

```powershell
pwsh tools/gates/validate-engine-frontier.ps1 -Mode FarLodHorizon
```

The gate allows at least 680 seconds for the existing phase-A baseline plus five
90-second station deadlines and capture slack. A Legacy fallback cannot qualify
Ladder. Synthetic fixtures can exercise the complete Ladder validator without graphics; they do not establish
native acceptance or calibrated budgets.

S8 saved/edited authority and S9–S13 cave selection, fog/reconstruction, retirement,
shadow reception and ladder water are outside this slice. Legacy water is not
used as evidence of ladder water. Native GPU seams, caves, elevated views, Empty
fixtures, memory calibration, fog/water and edited saves remain **NEEDS-NATIVE-RUN**.

## Discovered Ladder stations {#far-horizon-discovered-stations}

The frontier gate uses `tools/gates/far_horizon_manifest.py` and
`luminumbra_station_discovery` at seed 424242. Each preset keeps the five fixed
views and adds a deep interior and a level +X control 80 m above terrain.
Default and `cave_dense` add a mouth. The latter also adds an arch.
The interior eye sits at least 24 m below terrain with 8 m of sampled solid
roof. The gate requires a 256 m clear sightline sampled every metre.

Keep `stations.json` and `stations.discovery.json` with each capture. The QA
smoke reads the first file via `--station-manifest`. Its
`luminumbra.farlod_stations.v1` document binds `world_preset` and `seed` to
ordered extra stations with `name`, `kind` and absolute `pose` (x, y, z in metres,
yaw and pitch in degrees). Pass that same file to the v2 validator via
`--manifest`. The 16 km control requires V5 draw coverage through 16,384 m,
the 17,408 m plane and the sky, seam and paired edge checks. Native capture
evidence remains pending.
