# Recording the native qualification fixtures

Use the reference Windows host with the RTX 5070 Ti and a release client built
from the candidate revision. Start in the checkout root. The runtime root
must contain the candidate's shaders, audio bank, systems configuration,
biomes and presets. Keep the output outside the checkout, in a new directory
on each attempt. Use the same paths, executable and manifest through ingestion.

The following PowerShell commands print all 68 exact argument vectors without
starting the client. The plan includes the staged script name, source digest,
edit coordinates, edit frame, commit frame and tier set where applicable.
The two matrices share a single evidence directory and use distinct cell IDs.

```powershell
$tool = 'tools/perf/validate_qualification.py'
$exe = (Resolve-Path 'build/release/bin/luminumbra_client_app.exe').Path
$runtime = (Get-Location).Path
$revision = (git rev-parse HEAD).Trim()
$out = Join-Path (Split-Path $runtime -Parent) "qualification-$revision"
$manifest = "$out.build.json"
$build = Get-Content -Raw build/release/performance-build.json | ConvertFrom-Json
$hash = (Get-FileHash -Algorithm SHA256 $exe).Hash.ToLowerInvariant()
$build | Add-Member -NotePropertyName client -NotePropertyValue @{sha256=$hash} -Force
$build | Add-Member -NotePropertyName revision -NotePropertyValue $revision -Force
$build | ConvertTo-Json -Depth 8 | Set-Content -Encoding ascii $manifest
$options = @('--client', $exe, '--runtime-root', $runtime, '--out-dir', $out,
             '--build-manifest', $manifest, '--expected-revision', $revision)
python3 -B -I $tool plan @options > "$out.plan.json"
if ($LASTEXITCODE -notin 0,3) { throw 'Invalid fixture plan' }
Get-Content -Raw "$out.plan.json"
```

Every client command includes `--hidden-window --no-audio`. For example,
the edited tour uses these arguments for the first display. The recorder
stages the verified script, declaration and isolated High settings before
running this command from the cell work directory. Use the recorder below
to retain process evidence.

```powershell
<# Example only. The recorder stages and executes this request.
$id = 'edited-world-tour.quality.3840x1600'
$work = Join-Path $out "work/$id"
& $exe --hidden-window --no-audio --no-menu-backdrop `
  --render-benchmark "$out/cells/$id.json" --render-benchmark-schema v4 `
  --capture-size 3840x1600 --perf-profile quality --render-benchmark-warmup 400 `
  --traversal "$work/workload.traversal" --systems-config "$runtime/data/common/systems.json" `
  --runtime-root $runtime --save-root "$work/storage" `
  --declare-render-overrides "$work/render-overrides.json"
#>
```

## Record on the native host

Run the following once for the whole matrix. Only `record` starts the client.
It keeps each cell's original report, retained copy, process receipt and log
under `cells`. Fixed views also emit a binary PPM on the excluded report frame.
A successful recording still needs review and ingestion.

```powershell
python3 -B -I $tool record @options
if ($LASTEXITCODE -ne 0) { throw 'Incomplete capture' }
Get-ChildItem "$out/cells" -Filter '*.ppm'
```

Review the 24 PPMs for the intended views before confirming them. Ground,
high altitude and cave air must match their authored scenes. The three entries
in `tools/perf/qualification/recording-poses.json` are **unverified starting
positions** for forest, shoreline and mountain vista. If the scenes need
adjustment, revise those positions and repeat planning and recording with
a fresh output directory. Camera checks alone cannot establish scene content.

## Ingest and verify

After visual confirmation, run these commands in the original checkout.
Ingestion checks all 68 captures before updating the six poses and provenance
in `tools/perf/qualification/matrix.json` and the pending measurements in
`tools/perf/qualification/native-identities.json`. Keep the evidence directory
and manifest with the candidate. The checked-in summary contains hashes and
measurements without machine paths.

```powershell
python3 -B -I $tool ingest @options
if ($LASTEXITCODE -ne 0) { throw 'Native evidence refused' }
python3 -B -I $tool check --expected-revision $revision
if ($LASTEXITCODE -ne 0) { throw 'Fixtures still pending or invalid' }
```

For a headless checkout check, run `python3 -B -I tools/perf/validate_qualification.py`.
Checks and plans return 3 for `pending_native`, 1 for `invalid` and 0 for
`complete`. The validator checks executable recipes before reporting pending
measurements. The pre-edit terrain hashes in `tools/perf/qualification/far-budgets.json`
are deterministic launch requirements. Each world's eight native captures must
agree with them. A changed terrain hash needs a reviewed fixture update.

The cave paths finish their tunnel at measured tick 120 and commit and bake
at tick 180. The edited tour ends its 28 edits at tick 1360 and commits and
bakes at 1380. Both edited far cells replay the whole script. The settled
cell also checks the stationary final 240 frames. Each checkpoint reads the
new committed generation, verifies the final edit, and encodes affected
tiles for V1 through V5 in memory within that frame. The checkpoint's `edit`
object must match the script's final action in name, tick, position and radius.
Each tier must contain tiles and at least one brick per tile. The complete
five-tier bake is bounded by 128 tiles and 8,192 bricks in total. The validator
also checks the generation and digest fields. Record fresh evidence if older
reports omit the edit. No overlay is installed or timing verdict assigned.
