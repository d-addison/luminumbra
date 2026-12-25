# Visual regression: FLIP-style golden-image harness

See the [documented visual baselines](visual-baselines.md) for real engine
captures with separate numeric findings, visible defects and approval status.
Those unapproved observations must not be promoted automatically to goldens.
The [complete visual catalog](visual-catalog.md) accounts for every original group,
required variant and added authoring/world scenario, with explicit evidence and
user approval states.

`tools/flip_diff.py` is a perceptual image-diff gate. It compares a **candidate**
render against a blessed **golden** reference and produces:

1. a scalar perceptual **error score** in `[0,1]` (`0` == identical),
2. a per-pixel **heatmap PNG** that localizes *which region* regressed, and
3. a **pass/fail** verdict against a threshold (non-zero exit on fail) for CI.

It backs two things:

- **General visual-regression gate** for any render-only change. Render-only
  changes never touch `world_hash`; the pixels are the contract, so we guard
  them with a golden image instead.
- **GL -> Vulkan parity harness.** Render the same deterministic frame on the GL
  backend, bless it as the golden, render it on Vulkan, and `flip_diff` the
  Vulkan candidate against the GL golden. The heatmap localizes the regressed
  render pass (a wrong shadow term lights up the shadowed geometry; a tone-map
  drift lights up the whole frame uniformly), so you fix the pass, not guess.

## Workflow

### 1. Capture a candidate

The engine already dumps deterministic frames to PPM/PNG. Use whichever capture
matches what you're guarding (run from the build that has the binary):

```sh
# A scripted gameplay frame / timelapse frame:
luminumbra --timelapse ...        # writes PPM/PNG frames
# A what's-in-frame deterministic headless frame:
luminumbra --frame-scan ...       # dumps an image
# A UI screen:
luminumbra --ui-screenshot world_creation   # writes a PPM
```

PPM captures convert to PNG with `tools/ppm_to_png.py` if you want a PNG golden,
but `flip_diff.py` reads **both PNG and binary P6 PPM directly** (pure-stdlib
decoder), so you can diff a `.ppm` capture against a `.ppm` golden with no
conversion step.

### 2. Bless the first golden

The very first time, promote the candidate to be the reference:

```sh
python tools/golden_update.py captures/world_creation.ppm goldens/world_creation.ppm
# (or)   python tools/flip_diff.py --update <candidate> <golden>
```

`golden_update.py` refuses to overwrite an existing golden unless you pass
`--force`, so a golden is never silently re-blessed. A regression must be
reviewed before its new look becomes the reference. `--diff` prints the
perceptual delta old-golden-vs-candidate before you overwrite.

### 3. Diff a candidate against the golden (the gate)

```sh
python tools/flip_diff.py captures/world_creation.ppm goldens/world_creation.ppm \
       --out artifacts/world_creation_heatmap.png \
       --threshold 0.05 \
       --json artifacts/world_creation_flip.json
```

- Exit `0` => PASS (mean perceptual error `<=` threshold).
- Exit `1` => FAIL (over threshold). The heatmap localizes the regressed region.
- Exit `2` => usage / I/O error (e.g. size mismatch, missing file).

The `--out` heatmap uses a blue -> cyan -> green -> yellow -> red ramp:
deep blue = no error, red = maximum error. Open it next to the candidate to see
**which render pass** moved.

### 4. Re-bless after an intentional render change

When a render change is *intended* (e.g. a deliberate lighting overhaul), the
gate will FAIL — that's correct. Review the heatmap, confirm the new look is
the desired one, then re-bless:

```sh
python tools/golden_update.py captures/scene.ppm goldens/scene.ppm --force --diff
```

## Backends (auto-detect + graceful degrade)

`flip_diff.py` picks the strongest metric available and **prints + records which
backend judged the frame** (so a regression is never silently scored by a weaker
metric than you assume). Force one with `--backend {flip,ssim,luma,stdlib}`.

| Tier | Backend | How to get it | Notes |
|------|---------|---------------|-------|
| 1 | **NVIDIA FLIP** | `pip install flip-evaluator` | The real perceptual metric; the GL->Vulkan parity standard. |
| 2 | **SSIM** | `pip install scikit-image` | Structural similarity; error = `1 - SSIM`. Solid approximation. |
| 3 | **luma+gradient** | numpy only (already present) | Blends absolute-luma error, Sobel-gradient (edge/structure) error, and per-channel color error. No SciPy. |
| 4 | **stdlib** | nothing | Mean absolute RGB error. Always runnable, even with no numpy. |

Recommendation: `pip install flip-evaluator` on CI so the gate uses the true
FLIP metric for GL->Vulkan parity. The fallbacks keep the gate **runnable
anywhere** (dev boxes without the optional deps) rather than hard-failing on a
missing dependency.

Thresholds are per-backend in spirit (FLIP/SSIM/luma are not the same scale).
Pin a threshold against a known-good vs known-bad pair when you add a new golden;
`0.05` is a reasonable starting point for FLIP/luma.

## Planned temporal audits

[Visual diagnostics](development/visual-diagnostics.md), section "E: temporal audits and all-features captures"
inventories current capture feature gaps and designs fixed-camera day/night,
clear–storm–clear and multi-day sequences, temporal metrics and an all-features
profile with non-vacuous presence evidence. These are planned capabilities;
current still gates and `tools/timelapse.py` do not establish this coverage or
visual approval.

The shared feature policy has GL-free setting-level tests in the registered
`capture_feature_profile_test` target, including time-lapse, scan, general scenario,
TOD/weather and both hidden-window leg labels. Complete supported snapshots restore
ordinary-play ambient animals, weather, particles and cave-flourish settings while
preserving UI restrictions and deterministic fixtures. Shipping adapters and their
resolved identities remain unsupported; selecting `--capture-feature-profile=all_features`
currently retains legacy capture behavior. These tests do not prove runtime entry-point
execution, visible features, temporal continuity or all-features capture success.

For offline assembly of an E1c file-transport sequence, select its manifest explicitly:

```sh
python3 -I -B tools/timelapse.py CAPTURES --manifest CAPTURES/sequence.capture -o review.gif --mp4 review.mp4
```

The `--manifest PATH` option (Python entry point: `build(..., manifest=PATH)`)
selects a JSON document with schema `luminumbra.temporal_audit_sequence`, version 1.
The manifest may have any filename and live inside or outside `CAPTURES`; an
in-directory manifest is excluded from extra-frame checks by file identity.
Missing, unreadable, nonregular, oversized or invalid explicit manifests refuse
without falling back to legacy assembly. It requires `status: complete`,
verifies `plan_sha256`, and joins capture records to the planned frame indices
and ticks, retaining final-tick hold order. Each planned frame must have exactly
one image selected by `--pattern` (default `*.ppm`). All listed payloads, including
sidecars, must match their exact byte counts and SHA-256 hashes. Missing, extra
or duplicate frames/payloads, invalid paths and incomplete sequences refuse;
there is no partial-output mode. The same verified descriptors supply the bytes
copied into private staging for decoding, so input paths are never reopened for
encoding after hashing.

Manifest assembly caps frames at 4,096, payloads at 12 per frame and 128 MiB each,
and total payload bytes at 512 MiB before decoding or invoking ffmpeg. The selected
manifest is capped at 16 MiB; the flat frame-directory scan permits 100,000 entries
and does not read unrelated JSON documents.
Decoded RGB buffers have a separate 512 MiB aggregate reservation, with at most
16,777,216 pixels per image and dimensions at most 16,384 before and after scaling.
GIF still uses Pillow. Requested MP4 requires ffmpeg; a missing encoder, failed
exit or empty output refuses. Both outputs are staged until encoding succeeds;
an encoder failure leaves existing destinations untouched and removes temporary
video files. Without `--manifest`, the original natural-sort/Pillow path and
optional-MP4 fallback are retained, ignoring unrelated entries without manifest
discovery even when a sequence manifest is present. Stdlib-only registered Python
regressions use image doubles and a child encoder; native temporal capture, temporal metrics
and all-features qualification remain pending.

## World-sweep review sheets

For offline PNG diagnostics, run `python3 -I -B tools/gates/visual_lint.py CAPTURES > report.json` (Pillow and NumPy). JSON goes to stdout and the human summary to stderr; exit 0 means no candidates, 1 means candidates, and 2 means incomplete or invalid input. The centralized threshold table bounds input sizes and analysis resolution. Checks cover sentinel-color clusters, sky below a measured or estimated horizon, repeated gradient steps, flat opaque rectangles, unchanged frames or bottom-30% ground approximations in matched weather sweeps, and histogram drift with `--baseline DIRECTORY` (matching names and dimensions required). Optional `--sidecars DIRECTORY` selects per-image `<stem>.json` or `<name>.png.json` objects with `horizon_row_from_top` (also under `pixels`), `camera.pitch`/`camera.fov` or `pitch_degrees`/`fov_degrees` in degrees; positive pitch looks up and absent FOV uses 70 degrees. Explicit `comparison_group`/`variant` strings pair other captures expected to differ. Known clear/storm sweep and weather-baseline/weather-visual names pair automatically; identical duplicate sweep exports share a variant. Reports label horizon estimates and unresolved horizons; findings are heuristic candidates for review, not pixel attribution or visual approval. Inputs remain unchanged and the checker runs only when invoked.

For a completed or failed `world_visual_sweep` capture directory, run:

```sh
python tools/gates/build-visual-sweep-montages.py /your/capture-directory
python tools/gates/test_visual_sweep_montages.py
```

The tool requires Pillow and the `luminumbra.world_visual_sweep.v1` manifest.
It preserves the complete declared summer/winter matrix: camera columns and
clear/storm rows never move when a capture is missing. Missing records, duplicate
records, unproduced frames and unreadable images occupy labeled failure slots.
Image thumbnails retain their aspect ratio. Feature sheets also retain missing
slots; a completely absent declared season still has its own sheets.

Original PPM files remain unchanged. Decoded PNGs live in `sweep/png/`; contact
sheets and `review.json` live in `sweep/montages/`. The report records source
manifest/image hashes, decoded PNG hashes, dimensions, current sheet hashes,
producer failures and per-slot findings. A failed rerun removes that slot's old
derived PNG. Use fresh capture directories for distinct runs, and use the report's
sheet list instead of treating every older file in a reused directory as current.

Exit 0 means the declared evidence set was assembled completely, exit 1 means a
review was generated with failed/incomplete evidence, and exit 2 means invalid
input or an I/O failure prevented assembly. A source producer failure remains a
failure. Running the tool directly on a failed directory provides diagnostic
sheets even when an upstream native gate has already stopped.

Assembly does not establish rendered fidelity, performance or visual approval.
Each scenario's concrete screenshots and supporting test/performance evidence
require the owner's review before it is presented as visually accepted in the
README or docs. The tool always labels visual approval as pending.

## Self-test

The frontier gate imports `tools/gates/capture-artifact-validation.ps1` for
file-only P6 and runtime capture-size checks. Its adversarial fixtures run in a
clean shell, without launching the engine or removing any gate output:

```powershell
powershell -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File tools/gates/test-capture-artifact-validation.ps1
```

CTest registers `CaptureArtifactValidationContract` when PowerShell is available.
The helper accepts bounded binary P6 RGB images with maxval 255, header comments,
and LF/CRLF separators. It requires the complete raster with no extra bytes and
preserves whitespace and `#` pixel values at the start of the raster. Structural
limits are 16,384 pixels per dimension and 128 megapixels; these are parser bounds,
not supported render-resolution claims.

`Assert-CapturePinned` validates typed `luminumbra.runtime_state.v1` metadata against
the source-owned `runtime_scenario_v1` profile (3840 by 1600). The test checks for
drift from `RuntimeScenarioConfig.h`. New resolution profiles require an explicit
trusted source declaration; producer metadata cannot declare its own expected
size. Every frontier pin call supplies its exact screenshot paths, validates their
dimensions, and refuses files outside that run's artifact directory or reached
through links. The positional `Assert-PpmArtifact <Path>` and metadata-only
`Assert-CapturePinned -ArtifactDir <dir> -Name <scenario>` interfaces remain usable;
the latter alone does not join any screenshot.

These checks establish file structure, dimensions, and the latest recorded pin
state. They do not establish capture-frame identity, acquisition provenance,
camera or lighting fidelity, performance acceptance, or visual approval. Missing
receipts are not synthesized and no golden is updated by this validation.

`flip_diff.py --selftest` synthesizes an image, diffs it **against itself on
every available backend** (must score `0`), confirms a deliberately perturbed
copy scores `> 0`, and round-trips a heatmap. Run it in CI to prove the harness
itself is healthy before trusting its verdicts:

```sh
python tools/flip_diff.py --selftest
```

## UI layout sidecars

Each successful `--ui-screenshot <screen>` capture also writes
`ui-<screen>.layout.json` beside `ui-<screen>.ppm`, including each screen in a
comma-separated batch. Existing screenshot bytes and other capture formats are
unchanged. Collection runs only at the CLI screenshot capture site, after the
RmlUi render and before the existing ImGui composite. It inspects the current
RmlUi context and passes no ImGui context, so the sidecar describes only the
RmlUi layer present in the paired PPM. ImGui windows are excluded even when an
ImGui context exists; the PPM still captures the same pre-composite image as before.

Schema 1 is UTF-8 JSON with a final LF. Keys have the order below; arrays retain
their collection order. Every geometry number has exactly three decimal places,
using the classic locale. Integer fields and booleans retain their JSON types.
Strings use JSON escaping; absent ids and empty direct text are empty strings.

| Key | Source and meaning |
| --- | --- |
| `schema` | Integer `1`. |
| `screen` | Requested CLI screen name. |
| `width`, `height` | Framebuffer size from GLFW at screenshot readback. |
| `rml_elements` | Visible documents in `Context::GetDocument(index)` order, then depth-first child order, including Rml non-DOM children such as controls and scrollbars. |
| `imgui_windows` | Empty for CLI UI screenshots, which read back before ImGui is drawn. The collector API can include windows when explicitly supplied an ImGui context, as described below. |

Each Rml record has keys `id`, `tag`, `text`, `rect`, `clip`, `clip_masked`, `z`,
`depth`, `parent`, in that order:

- `id` and `tag` come from `Element::GetId()` and `GetTagName()`.
- `text` concatenates only visible immediate `ElementText` children in child order,
  including non-DOM text nodes used by text inputs;
  text elements themselves contain their own `GetText()`. Nested element text is
  excluded, as are immediate text nodes with `visibility: hidden` or `display: none`.
  Leading and trailing ASCII whitespace is trimmed; interior
  whitespace and decoded Unicode remain intact.
- `rect` has keys `x`, `y`, `w`, `h`: `GetAbsoluteOffset(BoxArea::Border)` and
  `GetBox().GetSize(BoxArea::Border)` for the primary layout box. Origin is the
  framebuffer's top left. The GL3 UI renderer projects directly in framebuffer
  pixels, so Rml offsets receive no additional DPI scale. CSS transforms,
  auxiliary inline boxes, shadows and filter extents are outside this layout box.
- `clip` is the effective rectangular scissor region returned by
  `ElementUtilities::GetClippingRegion`, with the same `x`, `y`, `w`, `h` keys,
  or `null` when no rectangular scissor is active. Collection requests the clip
  mask list just as Rml's render path does. `clip_masked` reports a nonempty list:
  rounded or transformed masks cannot be represented fully by a rectangle. In a
  mask-only case `clip` is `null` and `clip_masked` is `true`; that means the
  rectangular field is unavailable, rather than wholly unclipped.
- `z` is always `null` in the pinned RmlUi 6.1. Its effective paint stack and
  stacking-context flags are private. Public `GetZIndex()` supplies a local CSS
  value, which cannot rank nested contexts, floats, positioned elements and flex
  items in paint order. No global order is guessed from that value or DOM order.
- `depth` starts at zero for each document; `parent` is its parent's index in
  `rml_elements`, or `null` for a document root. Hidden subtrees are omitted using
  `Element::IsVisible()`, matching RmlUi 6.1 `Element::AddToStackingContext`, which
  returns before visiting children. Both `visibility: hidden` and `display: none`
  prune the subtree, including descendants styled `visibility: visible`.
  RmlUi registers visibility as non-inherited: a child's local `IsVisible()` may
  be true while `IsVisible(true)` is false because of a hidden ancestor. Hidden
  documents use the same visibility rule; included descendants retain their
  actual parent indices and depths without skipped ancestors. Visibility here
  describes layout/render eligibility, not occlusion, opacity or pixel coverage;
  zero-size, opacity-zero, partially clipped and offscreen boxes retain their full
  coordinates. RmlUi 6.1 initializes a loaded document as hidden when its `<head>` is processed;
  fixture documents must include that header before testing visibility before
  `Show()`. Unstyled elements default to inline display, so clipping fixtures
  must also establish block layout and a font family before rendering.

For callers that supply an ImGui context, each ImGui record has keys `title`,
`rect`, `collapsed`, `visible`, in that order. CLI UI screenshots do not supply one.
`title` is `ImGuiWindow::Name`, including any ImGui identity suffix. `rect` uses
window `Pos` minus the main viewport origin, and current `Size`, multiplied by
`IO.DisplayFramebufferScale`. `collapsed` is `Collapsed`; `visible` is `!Hidden`,
independent of `Active`. Ordering mirrors pinned ImGui 1.92.1 `EndFrame` and
`Render`: root display order, parents before children, children ordered by popup
flag, tooltip flag and `BeginOrderWithinParent`, navigation target/list roots last
in their layer, and tooltip roots in the final layer. Inactive windows retain
their corresponding place in that ordering even though they submit no draw
commands. The collector reads current state without ending the ImGui frame;
windows created later in the frame are outside the snapshot.

`CollectUiLayout` returns an owned plain snapshot on the UI thread;
`SerializeUiLayout` can run without a GL context. Collection and serialization
refuse invalid framebuffer dimensions and excessive data instead of truncating:
65,536 visited Rml nodes/documents (including hidden roots, but not their pruned
descendants), tree/ImGui ancestry depth 256, 4,096 ImGui windows, and 16 MiB of
aggregate source string bytes. Direct-text accounting includes text-node and
parent copies before trimming. Serialization also refuses non-finite geometry,
negative sizes, invalid UTF-8 and inconsistent parent/depth links. Rml clipping
queries walk ancestors, so Rml capture work is bounded by node count times depth.
ImGui ordering is bounded by window count times log(window count) times depth;
normal frames perform no layout collection or serialization.

The snapshot is serialized before opening either capture output. The screenshot
payload is written first and the sidecar last, using the shared checked capture
writer. Any serialization or write failure fails the capture without advancing
the batch. A successful PPM can remain after a sidecar I/O failure, and an I/O
failure can leave a partial sidecar; use only captures whose producer succeeded.
No atomic pairing or screenshot-content hash is claimed by this schema.

`UiLayoutSerializer.*` provides GL-free exact-byte, locale, escaping, empty-set
and refusal regressions. `UiLayoutCollection.*` checks null contexts and ImGui
enumeration without creating a GL context. `UiSmokeTest` checks authored fixture
screens plus visible direct text, clips, nested visibility overrides, hidden
documents, opacity-zero and offscreen boxes, visited-node budgets, document order
and parent indices with its existing hidden-window setup and existing context-unavailable behavior.
Native execution and rendered qualification remain required separately from the
source wiring contract `UiLayoutSourceContract`.

## Capture provenance manifests (schema 1)

CLI frame-scan, SceneSurvey and timelapse captures write
`<capture-stem>.manifest.json` beside the capture. Scene-config still captures use
the same protocol. A survey or frame-scan image and its scan JSON share a stem
and one manifest; completion covers both required outputs. Existing image, scan,
health and survey-index formats are unchanged. A player screenshot is a
plain image without a manifest.

The manifest is published with `status: "incomplete"` before readback, then
atomically replaced with `complete` or `failed` after required payload writers
return and close their files. `reason` is respectively `capture_in_progress`,
`capture_finished` or `capture_failed`. An interrupted capture retains incomplete
evidence. If metadata cannot be published, capture success is refused; a failed
final replacement leaves the incomplete manifest. Temporary files are created
exclusively, closed before rename, and retained on failure. An occupied `.tmp`
refuses the capture; use a fresh output directory after an interrupted write.
Atomic replacement covers process interruption, without claiming power-loss
durability or coordinating multiple processes writing the same capture stem.

| Field | Encoding and source |
|---|---|
| `schema` | Integer `1`; independent of existing scan schemas. |
| `build_id` | Existing `GetEngineVersionString()` identity, including its configured commit suffix when available. Empty identity becomes null with `build_id_unavailable`. |
| `asset_hash`, `asset_hash_scope` | Session `PresetContentHash()`: existing FNV-1a-64 canonical terrain-preset and resolved-dependency content identity. This scope does not cover every texture, mesh or UI asset. Empty identity becomes null with `asset_hash_unavailable`. |
| `shader_hash` | Currently null, with `shader_hash_unavailable`: compiled expanded/define-injected source bytes are not retained, and embedded compute/bake programs are outside the shader roster. Re-reading disk after compilation or failed hot reload would not identify the active programs. No substitute hash is emitted. |
| `simulation_tick`, `world_seed` | Read-only `GameSession::GetSimulationTickCount()` and metadata seed string. Integer ticks preserve all 64 bits. |
| `world_hash` | Currently null, with `world_hash_unavailable`: the client has no cached authoritative composite hash. Its existing chunk-snapshot hash requires a whole-world scan and differs from the server composite. Capture does neither a scan nor a streaming fence to manufacture this value. |
| `camera` | Pipeline's retained prepared-frame view, unjittered projection, vertical FOV in degrees, near and selected far planes. Position and forward derive from that rigid view, even if the live camera has already moved. Matrices are flat column-major arrays: index = column × 4 + row. Projection is right-handed reversed-Z with zero-to-one depth; TAAU jitter is recorded separately in render settings. JSON numeric precision round-trips float32. |
| `resolution` | Back-buffer `width` and `height` from GLFW at the capture site. |
| `render_settings` | Resolved graphics preset/revision/custom state and its presentation values, with live public pipeline diagnostics for render scale, internal extent, grass, shadow resolution, volumetrics, AO/cloud quality, TAAU/history/jitter, sky LUT and exposure metering. Also records time of day, season, moon, weather/wind/cloud state, atmosphere, wireframe and UI-overlay selection. Resolved fields without a public runtime diagnostic describe configured values, rather than inferred GL state. |
| `started_utc`, `finished_utc` | UTC strings `YYYY-MM-DDTHH:MM:SS.sssZ` from an injectable clock. Finish is null while incomplete. The live clock is system UTC; fixed test clocks make serialization byte-identical. Wall-clock adjustments can affect timestamp order. |
| `status`, `reason` | Explicit capture lifecycle verdict and reason described above. |

In `render_settings`, `live_menu_preview_preference` is the saved menu-preview
preference, not live state. `live_menu_preview` is a deprecated alias with the
same value, kept for schema-1 readers until the next schema bump.

Absent identities always have a sibling `<field>_unavailable` reason; a known
identity omits that reason. Object keys are lexicographically ordered, arrays have
fixed order, and documents end with one newline. The builder refuses nonfinite
camera/settings values, invalid dimensions/planes/FOV, missing identity reasons,
invalid UTF-8 and oversized metadata before writing. Metadata is bounded to 128
scalar settings, 64-byte setting names and 256-byte text fields, except the world
seed which retains the existing 4 KiB saved-input compatibility limit. Capture
dimensions use the shared 64-megapixel pixel-buffer bound. Frame-scan observations
precede its next-frame camera and lighting setters, including with zero settle.

The GL-free `capture_manifest_test` exercises fixed-clock determinism, matrix
precision, null reasons, lifecycle ordering, exclusive temporary-file refusal and
failed publication. Existing Python capture-wiring contracts check all four CLI
paths. Manifest observations run only when those paths capture a frame, with no
new simulation writes or normal-play provenance work. Null shader/world identities
mean these sidecars are partial provenance, not proof of identical render inputs
or visual approval. Compare timestamps separately when diffing independent runs.

## Lighting visual baseline and night-readability metrics

The machine-readable lighting baseline manifest lives at
`tools/rendering/acceptance/lighting_baseline_scenes.json` (schema
`luminumbra.lighting_visual_baseline.v1`, documented in
`docs/schemas/lighting-visual-baseline.v1.schema.json`) and is driven by
`tools/rendering/acceptance/lighting_baseline.py`.

It defines ten lighting scenes covering the primary daylight, twilight,
moonless night, storm, subterranean, foliage, water, snow, and interior
emissive regimes: `dawn`, `noon`, `dusk`, `night`, `overcast_storm`,
`cave_mouth`, `forest_canopy`, `water_edge`, `snow`, and `interior_lamp`.
Each scene specifies its verified world preset, deterministic `--scene-config`
camera and atmosphere inputs, per-backend (`flip`, `ssim`, `luma`, `stdlib`)
perceptual diff thresholds for both `software_gl` and `native` capture
profiles, tint-regression bounds, and moonless night-readability floors.

### Hidden-window capture plans (software-GL and native)

Emit per-scene `--scene-config` files and reproducible command recipes with
`--hidden-window` and `--no-audio` for either profile:

```sh
python3 tools/rendering/acceptance/lighting_baseline.py emit-plan --profile software_gl --out out/lighting-swgl --build-dir build/rel
python3 tools/rendering/acceptance/lighting_baseline.py emit-plan --profile native --out out/lighting-native --build-dir build/rel
```

The `software_gl` profile pins Mesa llvmpipe (`LIBGL_ALWAYS_SOFTWARE=1`,
`GALLIUM_DRIVER=llvmpipe`, `MESA_LOADER_DRIVER_OVERRIDE=swrast`,
`__GLX_VENDOR_LIBRARY_NAME=mesa`, `LP_NUM_THREADS=2`, `MESA_GLTHREAD=false`,
`LUMINUMBRA_SHADER_CACHE=0`) under `xvfb-run` at `1280x720`; the `native`
profile captures at `1920x1080`. Both profiles require `--hidden-window` and
`--no-audio`.

### Deterministic lighting detectors

Two deterministic detectors gate every lighting baseline run and are also
wired into `tools/visual_critique.py scene`:

- **Tint-regression detector (`TINT_REGRESSION`):** measures luminance-decoupled
  RGB chromaticity shift `(R - L, G - L, B - L)` between candidate and baseline
  over lit pixels (`L >= 16.0`), asserting `global_tint_delta`,
  `mean_chroma_delta`, and `p95_chroma_delta` bounds on every scene outside
  explicitly approved tint-change scenes (`--approved-tint-scenes`).
- **Night-readability metric (`NIGHT_READABILITY_FLOOR`):** enforces luminance
  and authored-emission floors on moonless night scenes (`moon <= 0.05` with
  `authored_emission: true`, such as `night` and `interior_lamp`): mean display
  luma floor, p90 luma floor, p99.5 emissive peak floor, minimum emissive pixel
  coverage, and maximum crushed-black pixel fraction (`luma <= 6.0`).

### Evaluating and updating baselines

Evaluate candidate captures against blessed baselines:

```sh
python3 tools/rendering/acceptance/lighting_baseline.py evaluate \
  --candidates captures/lighting --baselines goldens/lighting \
  --profile software_gl --heatmaps artifacts/lighting-heatmaps \
  --json artifacts/lighting-report.json --markdown artifacts/lighting-report.md
```

Promote reviewed candidates through the explicit approval workflow (which wraps
`tools/flip_diff.py` / `tools/golden_update.py`, refuses overwriting existing
baselines without `--force`, refuses blessing any moonless-night capture that
fails `NIGHT_READABILITY_FLOOR`, and pins exact SHA-256 hashes into the updated
manifest):

```sh
python3 tools/rendering/acceptance/lighting_baseline.py update-baseline \
  --candidates captures/lighting --baselines goldens/lighting \
  --profile software_gl --approved-by maintainers --diff --force \
  --out-manifest artifacts/lighting_baseline_scenes.approved.json
```

Checked-in scenes remain `pending_capture` until host captures are produced and
reviewed; failing evaluations never auto-rebless baselines.

## Determinism note

This harness is **render-only tooling** — it touches no sim/worldgen code and
therefore does not affect `world_hash`. The legacy default preset stays
byte-identical (`--smoke == 6f008a9f637c40b7`). The golden images live under a
`goldens/` tree you choose; they are not part of the deterministic sim contract,
they are the *visual* contract that sits alongside it.

For controlled foliage stills, receipt semantics and the remaining full-gate
requirements, see [Foliage control and capture validation](foliage-visual-validation.md).
