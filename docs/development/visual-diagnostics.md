# Visual diagnostics

This design addresses the native screenshot audit's unconfirmed pixel causes:
missing live/far coverage, absent water, ineffective weather, material discontinuities,
foliage/post artifacts and frame-edge garbage. A screenshot and shader-health boolean
cannot identify a draw. Diagnostics must connect the same captured pixel to its inputs
and producer without changing simulation, saves, hashes or authority revisions.

Acceptance slices edit their own feature row in
`tools/ci/acceptance/rows/`, using
`render.visual-diagnostic-*` IDs. A slice never appends prose to another
feature's row. Preserve pending qualification and feature-specific evidence.

## Implementation inventory

| Capability | State | Evidence / remaining work |
| --- | --- | --- |
| AOV serialization, integer ID encoding and point-probe JSON | Implemented as independent, GL-free codecs | `DiagnosticCapture.h/.cpp`; registered `DiagnosticCapture.*` regressions in `capture_manifest_test`; native execution pending |
| Lazy integer target with attachment leases | Implemented as a standalone helper | `DiagnosticTargets.h`; registered `DiagnosticTargetDriver.*` regressions in `capture_manifest_test`; native execution pending |
| Capture-local draw registry | Implemented with separate asset and generated-geometry identities | `DiagnosticDrawTable.h`; registered `DiagnosticDrawTable.*` regressions in `capture_manifest_test` and generated-key `DiagnosticAttribution.*` regressions in `render_smoke_test`; native execution pending |
| Deferred attribution producers | Implemented inside a leased deferred scope | `GBufferTargets.h/.cpp` and `GBufferPass.cpp` add a render-thread producer scope, capture-local draw identities and explicit unsupported records; `g_buffer.frag`, `static_asset.frag`, `foliage.frag`, `plant_procgen.frag` and `scent_decal.frag` have guarded `LUMIN_DIAG_IDS` outputs; registered `DiagnosticAttribution.*` source-contract and `DiagnosticAttributionGl.*` hidden-GL regressions in `render_smoke_test`; native execution pending |
| G-buffer ID attachment | Implemented for explicit deferred captures | `GBufferPass` holds an `AttachmentLease` during deferred submission; detachment and lease release precede completion, including rollback, recreation, retirement and exceptional exits; registered `GBufferLeaseGl.*` and `DiagnosticAttributionGl.*` regressions; native execution pending |
| Exact producer coverage | Partial | Inside an explicit producer scope, file-backed and procedural static instances, authored surfaces and skinned draws upload capture-local identities at submission. Legacy far terrain/water upload the actual tier and bounded generated-geometry keys, retaining unknown provenance where exact SDF provenance is unavailable. Live terrain MDI produces one identity per original command in pool-bucket order, using resident upload LOD and mesh version. The ladder backend records its original submission identity; tree impostors explicitly invalidate coverage. Uploaded plant/marker batches resume deferred attribution, and additive scent decals use separate contributor storage. Missing contributor storage retains exact Forward records labeled `:contributor_only` and refuses completion. Water surfaces, glass panes and waterfall sheet/pool slots use the separate contributor plane at their original submissions through guarded `water.frag`, `glass_oit.frag` and `waterfall.frag` outputs. Foliage has a guarded shader output but no instrumented forward submission. The original particle batch writes the contributor plane through a guarded `magical_particles.frag` output; the separate weather overlay writes it at its original fullscreen draw through an opt-in `weather_system.frag` diagnostic variant (`weather-overlay/fullscreen-quad`) and refuses when that storage or variant is missing |
| Forward presence evidence | Partial, capture-scope collector | Optional frame/tick-bound `DiagnosticForwardPresence` joins original submissions to integer contributor samples at forward-stage boundaries; registered counter-join and shipping-fragment hidden-GL fixtures await native execution. River-site and spray identities remain separately unsupported |
| Bundle transactions and opt-in admission | Implemented for the admitted capture paths | `DiagnosticCapture.h/.cpp` resolves options, streams normalized planes, joins draw records, enforces staging budgets and publishes completion last using identity-checked ownership. `diagnostic_bundle_test` covers public transports and filesystem refusal/rollback; native execution pending. Runtime admission accepts enabled diagnostics only for `world_visual_sweep`, `--frame-scan`, or `--render-benchmark` with `--render-benchmark-screenshot`; every other scenario and the parity redispatches refuse them before save-root output |
| Shadow projection and receiver filtering (issue #873) | Projection and surface filtering corrected; native re-capture pending | Signed light-view Z bounds become negative-Z plane distances; surface PCF interpolates comparisons with 25 taps. Registered `DiagnosticContributions.LightBoundsContainEveryCornerAndOrderDepthTowardTheLight` and `DiagnosticContributionsGl.ProductionShadowFiltersInterpolateComparisonsAtEveryResolutionAndCascade` regressions; canopy hue and the captured dusk wedge remain unqualified |
| Sky layer corrections (issue #874) | Code corrections and registered regressions present; native re-capture pending | Ambient dust rejects sky depth; radial stars fade at the horizon; aurora precedes cloud compositing; CPU/GPU atmosphere inputs use bilinear filtering. Numeric source regressions cover celestial attenuation and bounded sharpening. Keep the issue open until native re-capture |
| Terrain coverage lighting/fog evidence (issue #1107) | Existing capture contract retained; regression expanded; native execution pending | `TerrainCoverageCaptureGl.SyntheticPlanesAndCallerStateSurviveReadback` checks source file headers and payload sizes for every captured layer, lighting/fog uniform values and explicit unavailable volume records; `TerrainCaptureResourceWiring` guards manifest publication |
| ID views and single-pixel inspector | Implemented as explicit render-thread snapshots | `DebugViewPass`; developer-console debug-view panel; registered `DiagnosticInspector.*` and `DiagnosticInspectorGl.*` regressions in `pass_context_test`; native execution pending. Other B views remain planned |
| Deferred shader contribution views | Implemented as opt-in live overlays | `DebugViewPass` and `LightingPass`; registered `DiagnosticContributions.*` and `DiagnosticContributionsGl.*` regressions in `pass_context_test`; native execution pending. Fog and separate forward/sky/shadow planes explicitly unsupported |
| Linux shader compilation and software-GL reference scenes | Partial | Fast Linux steps and material, cutout, night, terrain, normal decode and both depth-convention fixtures registered; bounded sky/terrain shader replays checked under llvmpipe; native scene target execution pending; dusk continuity diagnostic pending issue #918; no required-check or ruleset changes |
| Bundle validity and image checks | Implemented for schema 1 and reader-only schemas 2/3/4 | `check-diagnostic-capture.py` and registered `DiagnosticCapturePython` synthetic regressions validate bundles without a renderer. ROI coverage, validity, weather, edge and masked defect measurements plus worst-pixel SVG crops are implemented; schema 4 adds optional temporal linear-light evidence. Synthetic detection is covered, while production thresholds remain advisory/unqualified |
| Capture feature profile and capability manifest | GL-free setup and shared app policy boundary implemented; adapter admission pending | `CaptureFeatureProfile.h/.cpp`; strict `--capture-feature-profile=none\|all_features` runtime selection; registered `CaptureFeatureProfile.*` and `CaptureFeaturePolicy.*` regressions; native execution pending |
| Temporal audit plans and admission | Fixed-site runtime scheduling and A4 transport wired; native-pending | `TemporalAudit.h/.cpp`, `RuntimeScenarioConfig.h/.cpp`, `ScenarioRunnerDrive.cpp`, `ScenarioRunnerCapture.cpp` and `main_client.cpp`; registered `TemporalAudit.*` and `TemporalAuditSequence.*` regressions in `capture_manifest_test`; canonical fresh-world spawn/full-frame admission precedes startup writes. Existing A4 contributor refusals remain enforced; native fixed-site capture and visual qualification are native-pending |
| Temporal sequences and non-vacuous evidence (E1–E3) | Partial; fixed-site runtime wired, offline assembly and advisory temporal measurements implemented; runtime evidence and qualification pending | Fixed-site exact-tick execution is wired but native-pending. `tools/timelapse.py`, `check-temporal-capture.py` and registered `TemporalAssemblyPython` / `TemporalCapturePython` fixtures cover manifest-verified assembly and all five measurements. Shipping producer adapters and non-vacuous native feature evidence remain pending; existing captures do not establish that coverage |

For issue #873, `world_visual_sweep` fixes the land eye at
`(168, 10.0505952835083, -40)`. The dusk pin is `0.25`, horizon pitch is 0°
and vertical FOV is 75°; yaw000 and yaw240 retain the sweep's summer/winter and
clear/storm weather pins and cloud offsets. The last settled frame writes
`sweep/<season>__dusk__<yaw>__<weather>.attribution/` before present. The scenario
flag enables coverage diagnostics for this run and restores the caller's mode
on exit. An attribution failure fails that cell and the sweep. The main manifest
links each directory and records the weather phase; each immutable directory
publishes `manifest.json` last, after all image writes succeed.

The paired `color.ppm` and raw `depth.pfm` share a rendered frame. Existing
position, normal, material and albedo planes remain available. `lighting_sources`
adds the lit/opaque composites, sky-view and transmittance LUTs, SSAO, all shadow
depth/tint cascade layers, and available integrated froxel RGB/transmittance
slices. Sources with no allocated texture are explicitly unavailable. These are
raw inputs and composites, not additive lighting terms. A private replay of the
unchanged aerial program and uploaded uniforms produces `aerial-inscatter-0.pfm`
and `aerial-opacity-0.pfm`; it does not advance or rerender the scene. The receipt
records lighting/fog uniforms, ambient color, volumetric quality, weather, cloud
offset, camera matrices and jitter. Canopy visibility has no standalone target;
its controls are in the lighting uniforms. Each texture read is bounded to 16M
pixels and 64 layers, staged one plane at a time; float planes are bottom-up.

The `luminumbra.terrain_coverage_capture.v1` contract retains these source planes
and uniform snapshots. The synthetic coverage regression checks all nine
available source kinds and their layer files, plus both unavailable integrated
volume records with volumetrics disabled. It compares captured lighting ambient
and camera uniforms with the receipt and fixture, and checks the fog camera,
mode and density snapshots. Source-contract regressions guard all three manifest
records before completion. Native execution of the expanded checks is pending.

The analytic aerial shader does not read shadow cascades. Its distance/height
falloffs are continuous; cleared depth bypasses fog, so a terrain coverage edge
can look like a haze edge. Deferred lighting selects cascades by view depth, and
optional froxel injection samples their depth/tint; those paths can project a
view-dependent shadow boundary. The production-shader GL fixture isolates aerial
fog at both audited yaws, legacy/ladder distances and aerosol/valley height
boundaries, with nonzero opacity and nonconstant filtered sky input. Native
execution of that aerial-only regression remains pending. The shadow projection
now converts signed light-view bounds to plane distances along negative Z before
constructing the conventional orthographic matrix. Previously passing the signed
bounds directly displaced the depth interval whenever its endpoints were asymmetric,
which could clip casters and falsely shadow receivers. Surface PCF now interpolates
comparison results across fractional texel positions using a four by four box and
25 nearest-depth taps, removing whole-texel visibility steps without increasing
the sample budget. Depth and tint return identity outside all six light planes, including froxel
tint before the light near plane. The complete froxel compute shader is exercised
by `DiagnosticContributionsGl.FroxelTintIsIdentityOutsideEveryLightPlane`; its
source pin is in the scene inventory’s separate `regression_inputs` map because
the image fixtures do not consume it.
The registered bounds regression covers positive, negative and mixed Z intervals,
corner inclusion, culling and depth ordering. The registered production-filter GL
regression covers sub-texel motion on both axes, every cascade, small and shipping
shadow sizes, open/blocked regions, border taps and out-of-frustum receivers.
These code defects do not establish the producer of the audit pixels. Froxel
injection skips shadow evaluation where the sun in-scatter is below 1e-5 per metre;
otherwise it averages five depth comparisons over neighbouring froxels and floors
sun visibility at 25%, with centre-tap tint. The fetch budget is pinned structurally;
its appearance still requires attribution with volumetrics active.

Low internal resolution can put the first upward sky-visibility sample back
on the receiver's own G-buffer texel. Above the horizon its apparent depth gap
can pass the ceiling test. Refining a crossing with foreground foliage can
hit the same texel too. Both paths now treat an exact repeat of the decoded
receiver as open. The smoke probe checks both position backends and a distinct
overhead surface that must still occlude. This isolates a source of false
ambient shade. The orange-brown hue in the audit still needs native attribution.
A native review must locate the wedge in paired final/depth first, then compare
fog opacity/color, cascade layers and matrices, sky LUT, SSAO and canopy controls.
A clear-depth edge implicates coverage; a continuous fog term over discontinuous
lit terrain implicates lighting; a froxel edge requires volumetrics to be active.
A sky/terrain seam needs comparison with the sky source at the same sightline.
Retain both yaws, both weather states and the exact pose receipts before assigning
a producer or approving a correction.

The high-view live-to-distant material seam is classified as aerial haze and
detail continuity, not a material defect. In matched native captures the
central and outer soil means went from 138/111/107 and 150/126/123 to 123/91/87
and 123/91/88 with aerial perspective disabled, and raw albedo matched. Live and
distant terrain share the `g_buffer.frag` material path: the same material LUT,
triplanar albedo, detail layer and macro variation. Distant-only code covers
ownership discards, the depth ray bias and the signed AO tag. Tagged surfaces
skip the local shadow cascades. Ladder can use distant sun visibility beyond the
last split. A shadowed slope can therefore step at a change in coverage. Fine
normal detail still falls off outside the live ring.

Surface and cave residency are finite. [Ladder](../distant-world.md) extends to
16 km with band-limited caves and saved terrain edits. Edits smaller than a tier's
sample spacing can disappear. Legacy fallback draws surface heightfields to about
3 km, omits cave interiors and only sees edit overlays from resident chunks.
Haze tuning and detail continuity remain authored work, and
`RenderSmokeTest.AerialHazeContinuesAcrossDistantTerrainAndLeavesOnlySkyClear`
keeps the haze term continuous across distant terrain. Individual cool pixels do
not establish a defect.

The GL-free bundle writer can publish supplied immutable completed-frame planes.
Runtime scenario capture does not yet supply those planes or enable diagnostics.
The capture test target uses modeled GL entry points for target lifecycle tests;
rendering submits attribution only inside an explicitly constructed
`GBufferDiagnosticCapture`. The developer-console identity snapshot constructs that scope only on explicit refresh; scenario bundle integration remains separate.
Diagnostic options are admitted once
in `ParseRuntimePathOptions`, before save-root creation: malformed input is refused,
and enabled diagnostics receive an explicit unavailable-adapter error. The pure
resolver accepts valid CLI/environment options for the pending adapter. The client
source manifest includes the codecs.

`DiagnosticTargets` owns a lazy RGBA32UI texture and standalone framebuffer, capped
at 16,777,216 pixels (256 MiB; transactional resize peaks at 512 MiB). Capabilities,
dimensions and framebuffer completeness are checked before replacing existing
storage; failed allocation retains the previous handles and restores caller bindings.
Before attaching `texture()` to any caller framebuffer, acquire an
`AttachmentLease` with `acquire_attachment_lease()` and retain it until all protected
attachments have been detached, including attachments on unbound framebuffers.
Leases are move-only; `reset()` and destruction release once, and repeated release
is harmless. The owner must outlive every lease, on the creating context's thread.
An empty target returns an empty lease. `ensure()` returns false before replacing
storage while leased; same-extent reuse succeeds. Owner `reset()` and disabling
`ensure(false, ...)` return false without deleting or changing storage while leased.
Releasing the last lease permits replacement; existing bound texture/image-unit
and owned-framebuffer refusal checks still apply to resize. Destroying the owner
with live leases asserts in debug builds and terminates in every build before GL
deletion. Callers must detach before releasing or move-assigning over a live lease.
The acceptance matrix records this partial state. No new runtime asset is added.
Shader files and this development document are outside the roots classified by
`public-asset-inventory.json`; regenerating it retains the existing classified assets.

An explicitly constructed `GBufferDiagnosticCapture` accepts a fresh draw table and
optional caller-owned `DiagnosticTargets` and distinct forward target storage; all
owners outlive the scope on its
creating GL context thread. Construction alone performs no GL work. A table-only
scope cannot attach or complete. `GBufferPass` attaches location six after the
ordinary clear and holds a move-only `AttachmentLease` through deferred submission.
Detachment restores all saved draw buffers and the integer color mask before
releasing storage, including rollback, recreation, registry retirement and exception
unwinding. Resize, reset and disable refuse while leased, even on an unbound FBO.
Capability, extent and occupied-attachment refusals preserve caller state and record
unsupported coverage. Scope nesting and nonempty-table reuse are refused.

`complete()` requires a successful attachment, subsequent detachment, lease release,
complete deferred coverage and no sticky failure or registry refusal. Shader variants
and pixel identity writes only operate while attached; detached Forward submissions
retain contributor-only table entries. Missing or invalid base programs
invalidate coverage, including an unavailable skinned program with an empty view.
An isolation mask that filters the terrain or skinned layer invalidates coverage,
whether or not the filtered layer has scene content.
Queued tree impostors invalidate coverage before checking their program, so an
invalid impostor program cannot bypass the unsupported record. Empty terrain and
impostor queues add no unsupported record. Uninstrumented forward producers remain
outside this coverage; this predicate alone cannot authorize a final bundle.

The contributor API can attach a distinct forward target after deferred detachment.
It leases the selected storage through the same rollback and release path, preserves
the forward framebuffer's original draw buffers, and enables only the additional
identity output. The caller keeps that framebuffer alive through detachment. Missing
or aliased storage, nested attachments, invalid extents and mismatched
contributor passes refuse coverage. Current-program writes use the attached
variant; a pass mismatch uploads zero IDs without throwing. Additive scent decals
use this API, preserving the deferred surface owner. Empty, sky, outside-field and
negligible decal fragments discard before writing contributor IDs. Without forward
storage or an instrumented current program, exact per-draw Forward records append
`:contributor_only` and invalidate completion. Invalid labels and identities refuse
coverage without throwing; sticky registry refusal stops further table work.

Plant batches resume the deferred plane without clearing earlier IDs. Forward
continuations likewise retain earlier contributors, and both preserve original
color routing. Continuations refuse extent changes with
`diagnostic_continuation_extent_mismatch` before resizing storage or acquiring a
lease. The contributor plane identifies the last contributing submission at a
pixel; table entries retain all instrumented submissions, not every blended layer.

The explicit debug snapshot keeps attribution active through `plant_procgen` and
`ground_decals`, finalizing after the decal stage and before SSAO, lighting and post.
It owns distinct lazy contributor storage for decals, so blended albedo retains
the underlying deferred surface identity. Refresh resets both identity planes and
the draw table; inactive producers add no submissions. Registered hidden-GL
`DiagnosticInspectorContributorsGl.*` regressions exercise uploaded plant and scent
submissions, separate surface/contributor readback and refresh with inactive
producers. Native execution remains pending. Scenario bundle admission remains
separately gated; this snapshot does not claim completed-frame forward coverage.

Water surfaces resume the contributor plane after offscreen caustics generation;
dry-ground discards preserve earlier IDs. Generated water keys identify the
submitted chunk translation and index count, with Live ownership, Forward pass and
LOD zero. Non-translation models, nonfinite/fractional/out-of-range chunk coordinates
and float origins that can alias adjacent chunks explicitly refuse attribution.
Glass accumulation records each original unit-pane draw on its OIT framebuffer;
its fixed nonzero coverage always contributes after depth testing. An unavailable
resolve shader or fullscreen quad explicitly refuses capture completion. The resolve
keeps those pane IDs and does not substitute a fullscreen identity. Waterfall draws
record the immutable uploaded sheet/pool slot only after the live-water skip; zero
alpha fragments preserve earlier IDs. Glass and waterfalls use Live ownership,
Forward pass and LOD zero; their generated geometry is not chunk-owned.
The particle pass records its original four-vertex instanced billboard batch with
Live ownership, Forward pass and LOD zero, using the generated mesh key
`particles/instanced-billboards`. Magical particles, ambient motes, rain, snow,
impact foam and waterfall spray share that draw; the ID identifies the batch,
not an individual particle or emitter. Existing shape and final-alpha discards
preserve earlier contributor IDs, including fully soft-faded fragments. The retained
particle geometry shader is inventory-only; the live path uses vertex and fragment
stages. The scene-compositing weather overlay writes the contributor plane at its
original fullscreen draw through an opt-in diagnostic shader variant, labelled
`weather-overlay/fullscreen-quad`. Production composition is unchanged; the
diagnostic tail discards zero-alpha output before writing IDs, so earlier identities
survive. Missing contributor storage or a missing variant still refuses.
The adapter must still account for other
uninstrumented forward passes and refuse incomplete captures before publishing a bundle.
Capture scopes cannot nest or reuse a nonempty draw table. Exception unwinding
invalidates the frame; an empty live-terrain submission adds no unsupported record.

Generated geometry can supply an exact bounded key instead of an asset path. The
registry separates the two namespaces and emits a `generated` mesh member while
retaining unknown provenance; ambiguous or invalid keys refuse without mutation.
Registered source contracts cover the contributor API and feedback-variant bounds;
hidden-GL regressions cover its leases, writers and refusals, with native execution
pending.

Only an attached scope compiles diagnostic programs, capped at six
combinations, including separate feedback signatures (at most three names of
64 bytes each). Default and ladder variants retain the existing alpha
discard and depth output. The guarded integer output uses location six.
With diagnostics disabled, removing the conditional blocks reproduces the base
fragment shader text byte for byte.

During collection, static instances are submitted once each using their existing
attributes and base-instance offset, so repeated instances get separate ordered
draw IDs without replay. Resolved mesh paths determine mesh LOD, including fallback
to the base mesh. The existing 65,536-entry registry limit refuses excessive capture
submissions. A failed submission sets the scope's sticky `refused()` flag without
appending another record or throwing. Later writes upload zero IDs and stop
registry work; `complete()` remains false. Static metadata refusals record
unsupported coverage. Unrepresentable index counts omit the draw; an unrecordable
identity path preserves geometry without claiming attribution. Every pass exit
restores caller culling, VAO and separate read/draw framebuffer bindings, including exceptional
producer exits. Registered hidden-GL regressions cover the exact entry bound,
repeated refusal, zero IDs, double-sided foliage, detached writers, completion only
after lease release, unavailable base/skinned/impostor programs and exceptional
state restoration; native execution remains pending. Normal rendering keeps its batched draws and
original attachments.

Remaining unsupported records cover missing/invalid producer metadata, attachment and
capability refusal, shader variant failures and registry bounds. Without contributor
storage, scent decal, water, glass, waterfall, particle and weather-overlay records preserve the original
identity, Forward pass and LOD zero, append `:contributor_only` to the producer label, and invalidate
completion. Invalid contributor labels or identities explicitly refuse. The former
`foliage_forward_contributor_target_unavailable` placeholder is no longer emitted.
Completed-frame readback and scenario bundle integration remain pending. Completing exact coverage still requires
forward submission instrumentation in `FoliagePass` and guarded outputs in
`tree_impostor.frag`. A foliage identity belongs to a separate forward contributor
plane because its color blends with the already lit scene. None of these gaps is represented as a guessed mesh or successful background coverage.

## A: capture bundle and pixel identity

Planned opt-in: `--capture-diagnostics`, or `LUMIN_CAPTURE_DIAGNOSTICS=1` in a
developer capture run. Unset/`0` is off; other environment values and malformed
probe coordinates are refused before creating output. Explicit CLI configuration
takes precedence. `--capture-probe=X,Y` requests one top-left integer pixel; it
requires diagnostics. All scenario capture paths use the same capture adapter,
including sweep cells, standalone benchmark captures and headless captures.
Production play does not enable this facility. Off means no extra attachments,
shader variants, allocations, replay draws, readback, environment reads per frame,
or change to the default render's bytes. Resolve opt-in once at capture setup.

For `view.png` (also for `.ppm`), append suffixes to the complete capture filename:

| File next to capture | Content |
| --- | --- |
| `view.png.albedo.pfm` | Linear unlit RGB, before exposure, tonemap and post |
| `view.png.normal.pfm` | Decoded signed view-space normal XYZ |
| `view.png.depth.pfm` | Raw hardware depth; camera projection and reversed-Z flag in bundle metadata |
| `view.png.material.pfm` | Exact material ID, integral float in 0..255; no palette hashing |
| `view.png.ids.bin` | Lossless RGBA32UI identity plane, never a color PNG |
| `view.png.draws.json` | Capture-local draw and mesh/asset tables, mesh path, chunk coordinate, SDF/heightfield provenance, shader variant and pass |
| `view.png.probe-X-Y.json` | Requested pixel's schema-1 sample; absent when no probe was requested |
| `view.png.diagnostics.json` | Bundle schema, frame/camera, dimensions, attachment encodings, file list, coverage and completion status |

Keep the existing capture manifest and sidecars. Bundle metadata links to that
manifest for build/content identity and to a specific completed frame. Assign draw
IDs 1..N in actual submission order and mesh IDs 1..M in first-submission order;
table entries resolve assets to generic repository-relative paths, never pointers,
GL names, private absolute paths or unordered-map iteration. Repeated instances
share a mesh entry but have different draw IDs. Cap draws and mesh entries at
65,536 each, path strings at 1,024 UTF-8 bytes each, and their combined JSON at
16 MiB; refuse overflow instead of truncating. These are capture-local identities,
not simulation identity inputs. Missing attribution is an explicit unsupported
producer entry/coverage error, never a guessed live draw or silently empty pixel.

ID channels are R=32-bit draw ID, G=32-bit mesh-table ID, B=LOD (0..255),
A=`ownership | (pass << 8)`, with bits 16..31 reserved zero. Ownership is
1=live, 2=legacy far, 3=ladder far; pass is 1=G-buffer, 2=forward, 3=shadow,
4=sky. All-zero means background; every other pixel requires nonzero draw and
mesh IDs and known enums. A pass that cannot supply meaningful LOD must record
its convention in the draw table (LOD zero for non-LOD geometry).
The current geometry AOV/identity plane describes the deferred surface; forward
water/foliage, sky, shadow and transparent contributors need separate labeled
planes or contributor probes. Never claim one ID describes a blended final pixel.

The implemented `ids.bin` wire format is `LVID`, followed by little-endian uint32
version=1, width and height (16-byte header), then four little-endian uint32 words
per pixel, top row first. Native C++ struct layout is never serialized. The PFM
codecs write `PF` for RGB or `Pf` for scalar, dimensions, scale `-1.0`, and IEEE
binary32 little-endian samples, bottom row first as PFM requires. NaN/Inf bits
survive in albedo/normal/depth for analysis; material must be finite and integral.
The adapter must normalize GL's bottom-first readback into the codecs' top-first
input contract and decode normals/materials without a display shader or filtering.
Check integer-attachment and draw-buffer capabilities before allocating; unsupported
hardware refuses diagnostics without changing the normal framebuffer configuration.

Both codecs cap dimensions at 16,384 and total pixels at 16,777,216, validate exact
span sizes before writing and use only 4 KiB scratch storage. Material/ID refusal
validates the entire bounded plane before writing. Work is O(pixels), at most two
plane traversals; probes are O(1). The caller owns stable completed-frame buffers
until serialization finishes. The bundle core streams one plane at a time and
caps aggregate CPU/GPU staging
at 512 MiB before image allocation. Callers must account for all retained GPU and
source/output CPU staging, including the draw registry; the core additionally
reserves one largest plane, 4 KiB codec scratch and 64 MiB bounded serialization
workspace. It preflights each source plane before reservation, then reads each
again during serialization; the completed-frame source must remain immutable.
No full multi-plane frame is allocated. The GL adapter must check capabilities
and this budget before allocating diagnostic GPU storage.

`BuildDiagnosticProbe` emits the following schema (numeric enums match the ID):

```json
{"schema":1,"origin":"top_left","width":3840,"height":1600,"x":100,"y":900,
 "background":false,"id":[42,7,2,259],"draw":42,"mesh":7,"lod":2,
 "ownership":3,"pass":1,"albedo_linear":[0.25,0.5,1],
 "normal_view":[0,1,0],"depth_hardware":0.75,"material":17,"non_finite":false}
```

Nonfinite sample channels become JSON null with `non_finite=true`. Invalid extents,
coordinates, material IDs or encoded identities return an empty string. The caller
must join draw/mesh IDs to the bundle's tables; unresolved entries are errors.
Probe values must come from the exact same pixel and frame as the serialized AOVs.

The GL-free writer implements a complete new bundle transaction: validate inputs and
budgets first, reserve a fresh destination without replacing an existing bundle,
write payloads, check stream/flush/close failures, and publish completion metadata
last. Partial bytes after I/O failure are unpublished; clean up only artifacts this
transaction owns, verifying identity on removal. Codecs take streams and perform
no path checks, opens, deletes or publication themselves. No asynchronous worker
may sample live mutable draw tables. PNG success alone cannot mark diagnostics
complete. Unsupported contributors must be declared in metadata.

The remaining scenario integration must keep one capture scope around the exact
completed frame, account for later deferred writes and forward contributors,
restore GL readback/pack state, decode the actual G-buffer attachments and link
the existing completed capture manifest. All sweep callbacks, standalone benchmark,
headless, timed-scenario and motion captures must use that adapter. No producer
coverage is inferred by the transaction core. This split keeps the GL-free changes
within the delivery file budget; no runtime capture success is claimed yet.

Validate one bundle directory, a completion JSON, or a recursive capture tree with
`python3 -I -B tools/gates/check-diagnostic-capture.py PATH`. Exit 0 means valid,
1 reports an invalid bundle, and 2 means usage or operating-system I/O failure.
The reader refuses unknown schemas, incomplete publication, mismatched file lists,
PFM/ID sizes or dimensions, unresolved identities, implicit unsupported producers
and probes that disagree with any plane at the same top-left pixel. It reports
nonfinite sample counts per plane as invalid diagnostic findings; the wire format
still preserves those values. Explicit unsupported forward records are valid for
the labeled deferred-only surface; unsupported deferred coverage is refused.

Schema 1 lists member names, without stored size fields. Binary sizes are checked
exactly against dimensions before scanning; table/probe JSON is bounded to
16 MiB, completion to 16 MiB plus 64 KiB for its envelope, and capture manifests
to 1 MiB. Plane scans
use at most 4 KiB chunks. JSON integer tokens are capped at 128 characters before
conversion, including on older Python versions. Tree discovery stops at 100,000 entries and refuses
descendant links; a selected root alias is allowed. Reads use verified regular-file
handles on both POSIX and Windows. Completion must be the final file-list member
and cannot be older than any payload. Equal timestamps are allowed for coarse
filesystems; timestamps and schema-1 names cannot prove historical write order or
content integrity after a deliberate rewrite. No checksum or size field is invented.
`diff-render-health.ps1 -CapturePath PATH` optionally invokes this reader when
`PATH.diagnostics.json` exists. Without that sidecar the existing comparison stays
unchanged. No required CI check or runtime capture adapter is added.

## B: views and inspector

Keep `DebugViewPass` mode numbers 0=off, 1=albedo, 2=normal, 3=depth,
4=material and 5=position. Add stable named modes in the console and CLI:

| Modes | Inputs and interpretation |
| --- | --- |
| LOD/chunk tint; draw/mesh ID; far/live ownership | Exact ID plane plus draw table; unsupported producers shown with a distinct hatch |
| Mesh path: SDF vs heightfield | Draw-table provenance, including unknown explicitly |
| Shadow cascade | Actual cascade selection and shadow UV/texel footprint |
| Sky visibility only; AO only; lighting only | Isolate sky visibility, SSAO/material AO, and pre-albedo light accumulation separately |
| NaN/Inf highlight | Scan diagnostic attachments before post; magenta NaN, cyan Inf, preserve raw values |
| Overdraw | Mode 37 `overdraw`: opt-in additive opaque deferred fragment-count replay after material discard, depth test OFF; 0=black, 1..15 fixed bands, >=16=cyan saturation; never inferred from final color |
| Mip/texel density; triplanar weights | Explicit instrumented shader variants, sampled mip and normalized XYZ blend weights |
| Wireframe over shaded | Existing wireframe toggle extended to a depth-tested overlay; restore polygon state |

Use the developer console's widget registry and `RenderControlWidgets` adapters for
a view selector, legend, attachment picker,
freeze-frame button and pixel inspector. Inspect by clicking the viewport while
the inspector is armed; convert window/DPI coordinates to attachment coordinates
once, label render versus output resolution, and show an unfiltered nearest texel
zoom. Show draw, mesh path, chunk, LOD, owner, pass, material, signed normal, depth,
linear albedo and any unsupported fields. Freeze retains the image, camera and
draw table together; resizing invalidates a pending selection. Copy the schema-1
JSON or request a bundle at that point. No GPU stalls/readbacks while closed;
limit inspection to one pixel per user request and one retained frozen frame.

### ID snapshot controls

In the developer console's Debug views panel, enable **Identity diagnostics**.
Named snapshot modes are draw-id (6), mesh-id (7), lod (8), chunk (9),
producer-owner (10) and mesh-path (11); modes 0 through 5 retain their existing
meaning. The lod view hashes `lod + 1`, so the common LOD 0 is never black. Refresh captures one render frame's ID plane and draw table together.
The view remains frozen until the next explicit refresh; moving the camera does
not change the retained IDs. Resizing hides an incompatible snapshot until refresh.
The same six names are accepted by `--debug-view`; selecting one explicitly
enables identity diagnostics and requests one snapshot. Existing CLI modes retain
their meaning.

Magenta hatching labels zero, unresolved and unsupported identities. Coverage
may be incomplete without discarding the snapshot: supported identities
retain their normal colours and inspector joins, while unsupported records and
pixels remain hatched. The panel explicitly reports incomplete coverage and the
inspector reports `identity_complete: false`. Aborted captures, failed attachments
and refused registry submissions remain unavailable. Capture publication still
requires complete identity; display readiness never certifies a bundle or manifest.
Producer colours are terrain brown, impostor cyan, foliage green, static/skinned yellow and
far volume blue; live ownership has full brightness, legacy far 70% and ladder far
45%. Mesh-path provenance uses hashed mesh colours, orange SDF, blue heightfield
and explicit magenta hatching for unknown provenance. Producer spellings outside
the known renderer families remain unsupported. This does not expand producer coverage.

Open **Single-pixel inspector** and enable **Arm viewport picking**. A left click
outside UI panels selects a top-left render-attachment texel; disarmed and
out-of-image clicks do nothing. One helper converts GLFW window coordinates
through framebuffer DPI and the displayed image rectangle to render coordinates.
The panel labels render attachment and output framebuffer resolutions separately.
Coordinates can also be entered directly with **Inspect selected pixel**. The panel displays schema-1
probe JSON and the exact joined draw/mesh records (including path, chunk, LOD,
owner, pass and supported status). Albedo is linear, normal is signed view-space,
depth is raw hardware depth and material is the exact normal attachment alpha ID.
The zoom displays a fixed 9 by 9 neighbourhood of linear deferred albedo with
nearest-texel sampling and edge clamping. Only its centre fragment gathers values
into the existing fixed 48-byte buffer; one buffer readback occurs per explicit
valid request while the inspector is open. No zoom image is read back.
**Copy pixel JSON** copies the schema-1 probe itself, separately from the richer
panel record. Closing the panel closes the inspector. Closed, idle, disabled,
invalid-coordinate and frozen-replay paths perform no inspector readback.

**Freeze frame** retains one deferred albedo image, normal/material and depth
textures together with that frame's IDs, camera and draw table. Frozen inspection
uses only these retained attachments and metadata, even as the live camera and
scene change, including while a contribution overlay is displayed. The panel previews
the retained albedo image. Closing the inspector clears the frozen state and the
preview, and the pass releases the retained attachments on the next frame. A failed
zoom-target allocation keeps the sample buffer, so the next frozen inspection can
recover. Unfrozen inspection
captures a new frame only on request; **Refresh snapshot / inspect selected pixel**
releases freeze and requests a new capture. Output resizing or render-scale changes
clear the selected pixel, pending request and frozen frame, with a visible status.
The three retained AOVs plus IDs require at most 448 MiB GPU storage at the existing
16,777,216-pixel target bound, plus bounded draw metadata; only one frame is retained.

Snapshot registry preparation is capped by 65,536 draws and 16 MiB schema-1 JSON;
its GPU lookup contains at most 131,074 RGBA32UI texels. No registry scan runs on
idle frames. Targets and shader variants are created only on explicit diagnostic
refresh, never on the default rendering path. A competing capture scope refuses
the snapshot request until that scope releases ownership. Frozen inspections need
no new producer scope. Extra attachment selection and runtime bundle requests remain
later work; schema-1 clipboard export is available here.

### Deferred contribution controls

Use the existing **Identity diagnostics** switch and **Identity snapshot view**
selector for the extended catalogue, or pass the exact name to `--debug-view`.
F6 visits all enabled diagnostic modes after the six legacy modes; mode numbers
0 through 11 retain their meanings. The panel status supplies the selected term's
legend, transfer function and coverage label. Contribution overlays are live and
read the current deferred surface, independently of the frozen identity snapshot.
They do not populate the single-pixel inspector or capture bundles.

| Mode | Name | Meaning |
| --- | --- | --- |
| 12 | direct-sun | Sun BRDF with actual shadow, cloud attenuation and transmission tint |
| 13 | direct-moon | Wrapped lunar diffuse and specular, softened shadow and lunar colour transform |
| 14 | sky-ambient | Ambient diffuse and integrated environment specular, applied AO and sky visibility |
| 15 | shadow-factor | Sun shadow by day, softened lunar shadow when the lunar term is active; white is lit |
| 16 | ao | Applied AO: SSAO, multiplied by material AO for authored surfaces only; studio starts at one |
| 17 | emissive | Crystal, field, marker and authored emission before exposure |
| 18 | fog-atmosphere | Unsupported: atmosphere/fog producer is not instrumented |
| 19 | specular | Sun, lunar, point and environment specular with their actual factors |
| 20 | roughness | Effective lighting roughness after clamp and snow adjustment |
| 21 | metallic | Deferred metallic channel |
| 22 | normal-view | Decoded signed view normal, displayed as XYZ times 0.5 plus 0.5 |
| 23 | normal-world | Actual transformed world normal with the same encoding |
| 24 | sky-visibility | Screen-space sky visibility; one when the feature is disabled |
| 25 | material-ao | Material AO with the signed far-surface tag decoded |
| 26 | lighting | Pre-albedo direct diffuse irradiance divided by PI from sun, moon and point lights, before BRDF and lunar colour transform |
| 27 | forward-plane | Unsupported: separate forward contributor plane |
| 28 | sky-plane | Unsupported: separate sky contributor plane |
| 29 | shadow-plane | Unsupported: separate shadow producer plane |
| 30 | actual-mip | Maximum base filtered material LOD from actual sampler queries before discard/divergence, including anisotropy and bias; black=0, white=16 (saturated) |
| 31 | texel-density | Maximum biased material footprint in texels/pixel; log2 display black=-8, grey=0 (one texel/pixel), white=8 |
| 32 | triplanar-weights | Production normalized XYZ weights in RGB; yellow if any component is outside [0,1] or sum differs from one by more than 0.001 |
| 33 | raw-finite | Black for finite raw material/G-buffer values; magenta for NaN/Inf before clamp or storage conversion |
| 34 | shadow-cascade | Production cascade index and UV; white outside every cascade, orange outside the selected cascade |
| 35 | shadow-footprint | Production shadow UV and log2 texel footprint, with the existing 5x5 PCF taps; unsupported when any derivative-quad lane lacks a valid position |
| 36 | wireframe-shaded | Depth-tested opaque G-buffer wireframe mask over the shaded frame; no production colour or depth writes |
| 37 | overdraw | Additive opaque deferred fragment count after material discard, depth test OFF; black=0, blue-to-yellow bands=1..15, cyan=saturated >=16; no production colour or depth writes |

RGB light terms use the display transfer `max(x,0)/(1+max(x,0))`; scalar material
and visibility values display directly. Storage remains linear RGBA16F before
exposure, tonemapping and post. NaN is magenta and infinity cyan. Magenta hatching
means unsupported or unavailable, including sky/background, stale mode, extent
mismatch and frozen replay. If the overlay variant itself is unavailable, the
existing unknown-mode magenta sentinel replaces the scene. The deferred ambient term is not a sky contributor
plane, and the sampled shadow factor is not a shadow producer identity.

Shadow footprints require valid positions in all four derivative-quad lanes,
including the diagonal neighbour. Reconstruction failure, cleared positions and
nonfinite positions make the footprint unsupported for valid neighbouring receivers:
RGB stays `(-2,-2,-2)` with alpha one, using the existing unsupported hatch.
Sky/background retains alpha zero. Cascade selection remains independently observable.

Only an enabled supported contribution mode compiles `LUMIN_DIAG_CONTRIBUTIONS`
and attaches one extra lighting output. It shades during the existing lighting
draw, with no geometry replay or readback. The target is bounded to 16,384 per
axis and 16,777,216 pixels (128 MiB), validated before allocation. Each active frame
clears that bounded target to unsupported before drawing; no new world traversal
is added. Attachment collisions, capability/extent/storage failures and invalid
variants leave the plane unavailable. The attachment transaction restores draw
buffers, its colour mask and indexed blending, and detaches before later passes.
Disabling diagnostics performs no contribution allocation or compilation; retained
storage is released on resize, renderer teardown or shader reset. The default
lighting source outside additive guards is byte-for-byte preserved; the G-buffer
source outside additive surface guards is also byte-for-byte preserved. Registered
source fingerprints enforce both contracts. Development prose, shaders and C++
files remain outside the public asset inventory's classified roots; regeneration
therefore leaves its classified contents unchanged.

Surface modes compile `LUMIN_DIAG_SURFACE` only for explicitly selected live views.
Terrain, instanced-static and skinned programs each have legacy and ladder siblings,
cached in six bounded slots. A frame scope adds one RGBA32F G-buffer output
at location six; capability, collision or allocation refusal leaves it unavailable.
Storage is capped at 16,777,216 pixels (256 MiB, transactional resize at most 512 MiB).
The scope restores draw buffers, indexed blending and colour mask on every exit.
Identity capture takes precedence and surface views refuse frozen replay. Unsupported
authored or impostor draws invalidate the surface plane; depth equality additionally
rejects later occlusion. Background, absent texture/weight inputs, stale modes and
extent mismatch hatch magenta. Valid surface data cannot produce the magenta
non-finite or yellow weight-violation sentinel colours. The raw checks include
sampled material values before clamp and all shared fragment outputs before storage,
plus raw stored G-buffer channels (including half-float overflow).
Mip queries include sampler anisotropy and clamps and run before discard or lane
divergence in the mip view, with at most 66 LOD queries and seven LUT fetches per fragment. Mip/density aggregate the maximum
base filtered LOD/footprint across sampled lanes,
projections and material arrays, including sand detail and slope rock substitution;
the deliberate unsharp-mask blur is excluded from that scale. Weights show the last
evaluated terrain lane (all lanes use the same geometric projection weights), while
any evaluated lane's violation remains sticky. Registered GL-free source/catalogue
and hidden-GL regressions cover these views; native execution remains pending.

Cascade views observe the production deferred shadow selector and projection.
The wireframe toggle and named view replay participating opaque deferred draws once,
using reversed-Z GEQUAL with depth writes disabled. A replay guard restores raster,
indexed blend, framebuffer and texture state on every exit. Authored and impostor
producers remain unavailable; later opaque occlusion is rejected by the overlay.
Live overlays retain the inspector's bounded storage binding even before an identity
snapshot exists. Mode 37 `overdraw` replays the same participating draws once with
filled polygons, depth testing OFF and depth writes disabled, adding one per fragment
that survives material discard into a dedicated RGBA32F replay target. Counts are
integer-exact through 2^24; the fixed display and inspector saturate at 16. Black
means zero participating fragments, blue-to-yellow bands mean 1..15, and cyan means
>=16 (saturation, never an exact count). Authored/impostor coverage refuses the view;
forward and sky remain explicitly unavailable. The live inspector reads one selected
top-left render texel on request through its fixed 48-byte record; it does not freeze
counts or infer coverage from final colour. An explicitly selected `overdraw` view takes
precedence over the global wireframe toggle, so the toggle never swaps the count replay
for a wireframe mask; a pending request is dropped when the inspector closes. The last requested count stays visible
until the next inspection or invalidation. Registered source and hidden-GL fixtures
cover 0..17 overlapping quads, saturation, unavailable producers, state restoration
and unchanged production colour/depth; native execution remains pending.
No forward, atmosphere, sky or shadow producer coverage is inferred here.

## C: Linux shader lane

Add steps to the fast Linux lane on GitHub-hosted public-repository runners with
zero extra billing. After checkout, run `tools/ci/apt_install.sh glslang-tools`.
Compile on **every PR**, including documentation-only changes. Keep this step
outside the native path gate. Do not add a required check or change rulesets,
compiler/linker flags, build types or cache keys. Missing compiler or unclassified
shader files fail the lane.

Inventory every `res/shaders` file: `.vert`→vert, `.frag`→frag, `.geom`→geom,
`.comp`→comp, `.tesc`→tesc, `.tese`→tese; `.glsl` fragments must be covered by
registered consumers in every applicable stage/variant. Fail on an orphan fragment
or unknown extension. Validate desktop OpenGL GLSL with `glslangValidator -S STAGE`
(no Vulkan rewrite). Shader manifest entries list all shipping define sets,
including default and `LUMINUMBRA_FAR_WORLD_LADDER 1` paths. Expand quoted includes
relative to the including file with the exact `Shader.cpp` recursive semantics,
cycle/malformed-include refusal and line-ending handling; inject defines after
the version using `InjectShaderDefines` semantics for both initial load and reload.
Share extraction/preparation with the engine, or enforce parity using real
prepared-source fixtures; do not substitute glslang's different include rules.
Compile every variant, then link registered stage pairs to check interfaces.
Report source/variant/stage and compiler diagnostics, not only exit status.

In the same fast lane, path-gate software-GL scenes on `res/shaders/**`,
`src/luminumbra_client/rendering/**`, relevant rendering tests, scene fixtures,
shader harness tools and workflow/classifier changes. Unknown classification or a
failed classifier is an error. Artifact upload/compare steps carry the same gate.
Use `tools/static_preview/run_software_gl.py` for Xvfb and forced llvmpipe; verify
the GL renderer. Tiny 128x128 scenes isolate one shader effect with fixed textures,
uniforms, seed, camera and no simulation, wall clock, temporal history or exposure.
Include material blend, alpha cutout, normal decode, reversed-Z, sky horizon and
post-edge fixtures, plus a compute SSBO readback fixture. No native client smoke
test is needed to compile shaders in Linux CI.

References live in `test/rendering/shader_scenes/references/` with a manifest
recording source/define/input hashes, Mesa renderer/version and color encoding.
Compare linear RGB: mean absolute error <= 0.005 and 99th-percentile absolute
channel error <= 0.02 on each fixture's explicit mask; NaN/Inf always fails.
Hard categorical/depth invariants use exact IDs or documented float epsilon,
never a loose image score. Regeneration uses the capture and fresh candidate
paths shown in the scene catalogue below. It requires review of diffs and
asset-inventory refresh; it is never an
automatic response to CI failure. Cap fixture count at 64, includes at 64 levels
and 8 MiB expanded source per translation unit; refuse budgets before compilation.

### Scene catalogue

The schema-3 scene manifest inventories seven 128x128 PPM references, an exact
compute readback fixture, all fourteen
consumed source files and the capture translation unit, including its fixed
uniforms and generated textures. Each reference records its own origin: material,
tree cutout, terrain, normal decode, depth and post edge are analytical; night is a
surfaceless llvmpipe shader replay. Native scene target execution remains pending;
surfaceless shader replays provide separate software evidence. Images store
linear RGB, bottom-first; sky samples undo
the shader's explicit gamma after the display clamp. The existing binary PPM
attribute covers every reference in this directory. The public asset inventory
classifies these test references separately from runtime assets.

| Scene | Real shader pair | Metric and tolerance |
| --- | --- | --- |
| `material` | `static_asset.vert/.frag` | Full-image linear RGB MAE <= 0.005 and channel-error p99 <= 0.02; existing exact material assertions retained |
| `tree-cutout` | `tree_impostor.vert/.frag` | Same reference thresholds; maximum RGB error against independent atlas categories <= 0.000001; the GL test checks unchanged background on all six attachments for discarded texels |
| `night-sky` | `skybox.frag` with fixed point directions | Same reference thresholds; maximum star RGB at/below horizon <= 0.000001; each of four stellar peaks >= 0.01 luma, above its eight-neighbour ring mean by >= 0.001 and every ring pixel by >= 0.00001 |
| `terrain-blend` | `g_buffer.vert/.frag` | Same reference thresholds; every row has exactly 102 pixels between 10% and 90% Sand; weight backstep <= 0.000001, adjacent weight step <= 0.008, maximum RGB error against the analytical ramp <= 0.000001 |
| `normal-decode` | Verbatim helpers from `g_buffer.frag` and `lighting_pass.frag`, with RGBA8 storage between passes | Same reference thresholds; unit-length error <= 0.000002, angular error <= 0.02 radians; preserve every nonzero component sign (magnitude > 0.006), including six axes, eight octants and both sides of the hemisphere seam |
| `reversed-z` | Production `Camera.h` reversed-Z projection, GLM conventional projection and verbatim `magical_particles.frag` lineariser | Same reference thresholds; both conventions must order 128 plane distances monotonically, map near/far to opposite endpoints within 0.000002, recover distance within relative 0.0002 and reproject hardware depth within 0.000002 |
| `post-edge` | Complete production `ssao.vert` / `taau_resolve.frag` post path | Same reference thresholds; border residual p99 <= 8/255 against two-sample local inward extrapolation; depth/ID silhouette mask leaves exactly 504 border pixels |
| `compute-ssbo` | Production `grass_compact_prefix.comp` | Integer-exact comparison of all 13 uint32 output words; explicit little-endian readback, no image reference |
| `dusk-sky` (diagnostic only) | `skybox.frag`, production atmospheric compute kernels | Maximum adjacent column-mean luminance step across all 128 azimuth columns, including wrap; proposed <= 0.005 remains pending issue #918; no reference or passing expectation |

The tree fixture selects one tile from a generated 2x2 atlas. Its 4x4 tile repeats
alpha 0, 0.499, 0.5 and 1, giving exactly 50% discarded pixels. Other tiles are
opaque red to expose incorrect tile selection. Surviving albedo is checked after
coverage division. This isolates the shader's alpha cutoff; it does not qualify
the production atlas bake, binding or distant-tree submission.

Night fixes time at zero and sun direction at (0,-1,0). Atmospheric radiance,
moon and aurora are zero; stars remain enabled. Rows 0..63 cover the complete
azimuth below and exactly on the horizon; the upper half resolves four fixed
3D star cells at 0.02 cell units per pixel. Their independent peak/ring checks
reject absent stars and square plateaus even if image-average errors are small.

Dusk fixes the sun at (0,-0.08,0.9967949), day factor 0.43 and exposure 38.
A full-azimuth panorama samples elevations 0.001..0.019 radians, below the
shader's cloud cutoff and above the sun disc. The three unmodified compute
kernels embedded in `SkyAtmosphereLut.ipp` generate the 256x64 transmittance,
32x32 multiscatter and 192x108 sky-view LUTs with production RGB16F storage and
sampler state. This isolates LUT continuity from clouds. A surfaceless llvmpipe
replay measured a maximum column-mean step of 0.00596312 at columns 111/112;
an experimental bilinear input-sampling replay measured 0.00353783. This is
software evidence of an A17-style discontinuity, not qualification of the
production camera or the separate fix. The proposed 0.005 threshold is recorded
as pending issue #918. Dusk capture remains mandatory and finite, but comparison
and regeneration cannot accept a dusk baseline.

The issue #874 code corrections are already present in devel. Ambient motes use
a render-instance tag shared by the live vertex and retained geometry paths;
their fragment branch scatters local light, rejects clear reversed-Z sky depth
and fades with camera distance without changing authored particle layers.
Stars use compact nonnegative radial profiles and fade to zero at the horizon
in both LUT and fallback skies. Aurora and stars enter the background before
the cloud composite. Atmosphere integration uses texel-centred bilinear inputs
in both CPU builders and both consuming compute kernels, removing the nearest-bin
meridian step. The dusk fixture remains diagnostic as described above.

The old star shader's projected noise thresholds explain boxed peaks, but do
not subtract light to form a dark ring. Unbounded post-resolve sharpening could
darken a star's neighbours below their background; the current sharpen helper
clamps to the current neighbourhood range, and interior sky bypasses temporal
accumulation. Registered `SkyAppearanceWiring` regressions evaluate the production
cloud composition order at clear, partial and opaque cover, and the production
sharpen expressions on dark neighbours and bright peaks. Existing regressions
cover mote tagging, horizon exclusion, radial profiles and CPU/GPU LUT sampling.
These code and software contracts do not establish native visual acceptance.
Keep issue #874 open until a native re-capture checks daytime motes, the horizon,
stellar boxes/rings, the dusk meridian and aurora behind partial clouds.

Terrain draws two triangles with Stone on the left vertices and Sand on the
right, exercising the real vertex coverage interpolation across a diagonal with
different provoking materials. A zero texture flag selects fixed reflectances;
macro mottle and rock overlay are isolated out. The expected RGB is
(0.5+0.4t, 0.5+0.3t, 0.5), t=(x+0.5)/128. A llvmpipe replay's maximum RGB
error was below 0.00000005. This qualifies the material-coverage path, not the
terrain mesh producer or textured sand detail.

Normal decode samples six axes (including both poles), all eight octants and
positive/negative seam probes in row zero, followed by a dense integer-direction
grid. The production encoder writes RGBA8; a separate pass samples that detached
texture and runs the production lighting decoder. RGB stores decoded XYZ remapped
by 0.5+0.5n. Analytical references use the ideal normals, so storage quantization
is measured rather than baked into the oracle.

Depth uses point samples of 128 frontoparallel planes spaced logarithmically
from 0.1 to 100 metres. Rows 0..63 use conventional negative-one-to-one clip
depth; rows 64..127 use the production reversed-Z zero-to-one projection.
RGB stores hardware depth, recovered distance/100 and reprojected hardware depth.
The required `depth-conventions.json` records `reversed_z`, near/far and row ranges
for both halves. The flag selects whether raw depth or 1-raw enters the production
reversed-depth lineariser; changing either the flag or selection fails the hard
checks. This scene metadata is separate from runtime diagnostic bundles, whose
existing `camera.reversed_z` field is unchanged. Both the fixture and compiled
projection header have build-time hashes, checked against the consumed sources.
The existing material and terrain native cases also run normal and depth checks,
respectively. Terrain additionally runs post-edge and compute readback, keeping
the runner's exact registered case inventory intact; GL 4.5 already covers compute.

Post edge fixes a dyadic RGB ramp, a foreground rectangle touching the left
border, zero motion, valid white history, blend 0.9 and sharpness 0.4. The complete
TAAU fragment shader reads RGBA16F inputs and writes RGBA16F without projection
jitter. Repeat-addressed inputs expose missing texel-centre clamping in the
production 3x3 neighbourhood. The generated `post-edge-mask.pfm` records the
same depth uploaded to the shader and the fixed surface IDs. A 3x3 depth/ID
footprint around each border and its two inward samples excludes four pixels
where a real silhouette crosses the border; unknown masks refuse comparison.
The analytical reference models the fixed resolve and sharpening arithmetic,
leaving storage rounding to the measured error. A surfaceless llvmpipe replay
measured residual p99 0.00390625; removing `currentUv`'s clamp raised it to
0.49218750 and failed the invariant. The mutated source was restored byte-exactly.

TAAU sharpening bounds one shared RGB adjustment to the current neighborhood,
preserving channel ratios even when only one channel reaches a bound. Clipping
the channels independently after applying a shared gain could still change hue
and feed that color into history. The registered CPU shader contracts exercise
brightening, darkening, zero and signed channels, HDR, flat bounds and channel
permutations. The existing software-GL terrain scene additionally checks the
production sharpening helper against fixed RGB results. These checks supplement
the border fixture and impostor cutout/coverage regressions; native issue #871
re-capture remains pending and is required before closing the issue.

Compute readback dispatches one workgroup of the production grass prefix kernel
with counts `[0,3,1,0,7,2,5,1]` and instance cap 13. The expected count/draw words
are `[19,12,13,0,0]`, followed by offsets `[0,0,3,4,4,11,13,18]` in
`compute-ssbo.bin`. Integer addition over this bounded input cannot overflow and
has no floating-point or atomic-order dependence, so all words are integer-exact.
Sentinel-initialized outputs and a shader-storage/buffer-update barrier precede
synchronous SSBO readback. A surfaceless llvmpipe replay matched all words;
changing the offset binding from 6 to 5 failed the exact check and was restored
byte-exactly. These replays verified renderer `llvmpipe (LLVM 20.1.2, 256 bits)`,
GL 4.5 core, Mesa 25.2.8; they do not claim native target execution or qualify
the D-lane runtime bundle metric.

The scene harness expands quoted `#include` lines the way `Shader.cpp` does, reading each
included file through the same recorded `Source()` path, so `static_wear.glsl` is a
hashed scene input beside `static_asset.frag`.

To compare or regenerate, first configure the existing opt-in scene target with
`LUMINUMBRA_SHADER_SCENES=ON` and build `shader_scene_render_test`. Capture to a
fresh directory using the existing runner (replace the example binary path with
your build's target location):

```sh
python3 -I -B tools/static_preview/run_software_gl.py --binary build/fast-gcc/bin/shader_scene_render_test --profile shader-scenes --output build/scene-capture
python3 -I -B tools/gates/shader-scenes.py compare --capture build/scene-capture
python3 -I -B tools/gates/shader-scenes.py regenerate --capture build/scene-capture --output build/scene-candidates
```

Regeneration checks all eight scene captures, the post depth/ID mask, exact SSBO
readback, source identities, renderer evidence, depth-convention metadata and
every hard scene invariant before creating the candidate directory.
It writes all seven reference payloads before `scenes.json`; an I/O failure cannot publish a
complete candidate manifest. Review and copy the candidate manifest and references
together. Their hashes are refreshed in that manifest; rerun the scene contracts
and acceptance/public-tree validators. Never regenerate to bless a shader defect.

To reproduce the ideal normal/depth/post references without native execution, use
`python3 -I -B tools/gates/shader-scenes.py regenerate --analytical --output build/scene-ideals`.
This preserves the other four references and their origins, and records these three
references as analytical with version `not captured`. It supplies no renderer or
native execution evidence. Missing/partial images, stale compiled identities,
unknown/missing conventions and single-pixel invariant failures refuse publication
on the capture path. Native normal/depth/post/compute execution and runtime bundle integration
remain pending.

## D: capture checks

The reader implements ROI metrics alongside the proposed thresholds below; existing
gates and baselines are unchanged. Complete, matching-frame bundles are required
before measurement. Missing channels or edge bands without adjacent pairs report
`unavailable` with a null value, never zero or a pass. Analyze raw channels before color transforms. Apply O(pixels)
bounded passes, not repeated flood fills for every pixel.

`tools/gates/baselines/diagnostic-rois.json` uses schema 1 with a `rois` list.
Each ROI has a unique `name`, a half-open normalized top-left `rect` of
`[left, top, right, bottom]`, and `metrics`. Pixel bounds round outward using
floor/ceil; every nonempty rectangle touches at least one pixel. Each metric has
`kind`, `channel` and inclusive `[minimum, maximum]` `thresholds`. Optional ROI
`enforce: true` qualifies every metric in that ROI; omitted/false is advisory.
All shipped ROIs are advisory, so threshold misses and unavailable channels add
no failure to current valid captures. Existing bundle validity failures still fail.
Qualified metrics fail on a threshold miss or unavailable result. Use
`--rois CONFIG` to select reviewed scenario-specific expectations. The shipped
regions illustrate near-ground coverage, weather, a dusk sky column band and a
terrain blend row band; they do not establish camera or scenario qualification.

Coverage reports the fraction of all ROI pixels matching an exact `field`/`value`
class in `ids`: background (1=true, 0=false), draw, mesh, LOD, ownership or pass.
Background retains its zero ID fields. Exact material coverage uses `kind: coverage`, `channel: material`,
`field: material` and an integral material `value` in [0,255]; a pinned expected-water
ROI uses [0.01,1] with its scenario's actual water material ID. Missing or invalid
material evidence never passes. Validity reports the fraction whose whole
pixel is finite; depth additionally requires [0,1], normal components [-1,1], and
material integral [0,255]. Albedo validity only requires finiteness. Undefined
background AOVs are not inferred or masked. Weather reports the mean, minimum and
maximum scalar contribution, enforcing the range against every pixel, not just
the mean. Edge `axis: x` compares adjacent columns and `axis: y` adjacent rows,
only inside the ROI; the value is the maximum absolute channel difference.
Coordinates select the second pixel of that pair. These original metrics do not
infer final-color weather. The additional masked
checks below require explicit same-frame evidence for silhouette exclusion and
reference-scene error measurement.

Schema-1 bundles remain unchanged and have no contribution channels. Reader-only
schema 2 retains its precipitation/fog/cloud-only contract. Reader-only schema 3
requires at least one of the additional evidence planes; weather is optional.
Old readers refuse schema 3 explicitly. No save or simulation format changes. Ordered optional
members follow draws, before the optional probe and completion: `precipitation`,
`fog`, `cloud`, `expected_mask`, `reference`, `dry_reference`, `alpha`, `cutout`,
`depth_written`, `triplanar`, `stars`, `transmittance`. Scalar planes use
`linear_contribution_float32`; RGB references use `linear_rgb_float32` and XYZ
triplanar weights use `linear_xyz_float32`. All use the existing PFM reader,
dimension/byte-size/orientation/timestamp and nonfinite checks. Nested documents
retain schema 1. Unknown channels/encodings are refused. No runtime writer supplies
these planes yet; producers must declare matching frame, camera and surface data,
including reference inputs with the same scene settings. A bundle does not prove
reference provenance or repeated-capture qualification.

Additional metric specifications require `mask: "expected_mask"`. The mask is a
pinned binary scalar plane whose meaning is defined by each named ROI; no mask is
guessed from final color. Unknown masks/ROIs are refused. Missing required planes,
empty masks, or no eligible samples report `unavailable`, with null value and no
worst pixel. Mask values outside {0,1} refuse measurement. Scenario masks exclude
known caves/water/silhouettes, particles and unsupported surfaces and require
residency before capture. The shipped rectangles illustrate placement only.

| Kind / channel | Measurement and evidence | Advisory example |
| --- | --- | --- |
| `holes` / `ids` | Background fraction after eroding the expected-terrain mask and ROI boundary by two pixels in both axes; also catches a far/live gap | [0,0] |
| `seam` / `albedo` | Linear RGB MAE and per-pixel RGB mean-error p99 against `reference`; pinned seam/shadow/light-isolation mask | MAE <= 0.005; `p99_limit: 0.02` |
| `boundary` / `albedo` | p99 of maximum RGB residual against inward extrapolation `2*next-next_next`; `axis: x/y`, inward `direction: -1/1`; three selected pixels must have the same nonbackground IDs and depth spread <= 0.01 | p99 <= 8/255; use an explicitly pinned border band |
| `card` / `alpha` | Alpha coverage fraction (`alpha >= cutout`) strictly inside thresholds, plus zero `depth_written` pixels below `cutout`; all three scalar planes required and range checked | coverage strictly (0.01,0.99); zero violations |
| `banding` / `albedo` | Maximum error of adjacent RGB differences against the corresponding `reference` differences along `axis: x/y` | <= 0.02; pinned sky/gradient ROI |
| `wedge` / `albedo` | Maximum absolute RGB error against `reference` inside a pinned expected-sky/geometry ROI; identifies unexpected wedge pixels without guessing shapes from color | <= 0.02 |
| `detail` / `albedo` | Mean maximum RGB adjacent-pixel difference along `axis: x/y`; same nonbackground IDs, continuous depth, LOD0 and zero `precipitation` at both pixels | Example floor 1/255; existing detail gates/floors unchanged |
| `weather_delta` / `albedo` | Mean absolute RGB difference against same-input `dry_reference` in the ground mask | >= 1/255; existing overcast/streak gates unchanged |
| `weights` / `triplanar` | Maximum sum-to-one error or component excursion outside [0,1] | <= 0.001 |
| `composition` / `stars` | Maximum absolute star contribution in a pinned daytime/below-horizon exclusion mask, or `transmittance` excursion outside [0,1] | zero |

Seam and boundary p99 use a fixed 65,536-bin histogram, reporting `p99_upper`,
a conservative upper bound at 1/65,536 resolution (values >= 1 use the exact
maximum). `p99_limit` is required for both. Boundary also reports the exact maximum.
Only the p99 bound, rather than a maximum limit on every outlier, controls boundary
status. Reference checks measure supplied references; they do not claim that native
Mesa scenes or production captures have been qualified. Synthetic defect fixtures
cover isolated holes, seams, boundary bands, cards, bands, wedges, missing weather
response, detail loss, weight and composition errors. Every injected defect fails
exactly its metric and produces a deterministic labelled worst-pixel montage.
The C2 scene catalogue does not qualify these bundle weather or edge metrics.

Each metric emits a JSON record with ROI, metric specification, pixel rectangle,
`qualification` (`qualified`/`advisory`), `status` (`pass`/`fail`/`unavailable`),
value, sample count and worst-pixel coordinates when available. Nonfinite weather
or edge inputs make that metric unavailable; bundle nonfinite findings still fail.
Worst coverage/validity/weather/detail/response pixels maximize distance outside
the requested interval; residual checks use the largest error. Card violation
pixels take priority over coverage-only failures. Records include the same-pixel
ID and joined draw/mesh metadata when available (background stays explicit).
Ties choose top row
then left column. At most 32 metrics and ROIs, 1 MiB configuration, 16,384 pixels per
axis and 16,777,216 pixels per plane bound the work. Original metric scans use at
most two rows; masked checks cache at most five rows
per required channel (262,144 wire bytes per ID row, 196,608 per RGB row; decoded
tuples add bounded interpreter overhead) and one 512 KiB histogram where needed.
Each metric visits its ROI once; hole erosion examines at most 25 mask neighbors
per pixel and boundary/detail comparisons at most three pixels. At most 32
histogram scans of 65,536 bins add constant bounded work. No simulation path changes.

For a labelled worst-pixel montage, run
`python3 -I -B tools/gates/build-visual-sweep-montages.py --diagnostics CAPTURE.diagnostics.json --output worst.svg`
with optional `--rois CONFIG`. This stdlib-only path validates one bundle before
creating a new output, refuses an existing output and emits up to 32 labelled
33x33 raw-albedo crops centered/clipped around worst pixels, with a yellow pixel
outline and metric value/threshold/qualification/status, p99/violation details
and draw/asset/pass labels when available. Display values clamp to [0,1];
nonfinite pixels are magenta. Unavailable rows carry labels without fabricated
crops. These are raw-albedo evidence, not final-color visual approval. The existing
PNG contact-sheet path retains its optional Pillow dependency. Registered
`DiagnosticChecksPython`, `DiagnosticRoisPython` and `DiagnosticCapturePython`
tests cover metrics, isolated injected defects, refusal,
advisory/qualified results and montage generation without native rendering.

| Check | Initial threshold | False-positive control |
| --- | --- | --- |
| NaN/Inf; malformed IDs; unresolved draw table | Zero invalid samples/IDs | Background mask only excludes channels explicitly undefined there |
| Terrain holes / far-live gap | Zero background IDs in a pinned expected-terrain mask eroded by 2 pixels | Exclude known cave openings, water and silhouette boundary; require residency first |
| Expected water | At least 1% water-material pixels in the pinned water ROI | Only water-target scenarios, with actual meshed water readiness |
| LOD/ownership coverage | At least one LOD0 pixel in near-ground ROI; zero ownership outside declared draw coverage | Per-scenario camera/radius expectations; never infer owner from color |
| Post edge garbage | Border residual p99 <= 8/255 against the local inward extrapolation | Fixed no-jitter scene; exclude real silhouette edges with depth/ID mask |
| Foliage alpha / impostor cards | Alpha atlas coverage strictly between 1% and 99%; zero depth-writing pixels at alpha < cutout threshold | Asset-specific opaque exceptions must be explicit fixtures |
| Texture detail / triplanar weights | Existing detail floors unchanged; weights sum within 0.001 and each in [0,1] | Use albedo on LOD0, mask weather/particles; do not let rain satisfy detail |
| Weather response | Existing overcast/streak thresholds unchanged; dry versus wet ground mean difference >= 1/255 | Same frame inputs, TOD and camera; lightning disabled for storm brightness comparison |
| Night / stars / cloud composition | Daytime star contribution=0; below-horizon stars=0; cloud transmittance in [0,1] | Instrumented contribution channels; do not mistake ambient motes for stars |
| Seams / shadows / light isolation | Reference-scene MAE <= 0.005 and p99 <= 0.02 | Pinned Mesa scene, linear light, explicit sky/cascade masks; production captures initially report metrics |

Checks emit metric, ROI, threshold, attachment and worst pixel probe so failure
identifies the draw/asset/pass. First integrate as additional diagnostic evidence;
qualify new production-image thresholds on repeated captures before enforcement.
Keep `diff-render-health.ps1`, native shader-health checks and current thresholds.

## E: temporal audits and all-features captures

Temporal plan admission and offline temporal measurement, qualification machinery
and worst-event montages are implemented, as are profile selection, the GL-free
capability resolver and the shared policy boundary described under E3. Shipping
sequence execution and the remaining E3 adapters and evidence remain planned.
These foundations add no capture guarantee, metric enforcement or CI job.
The inventory below distinguishes current capture behavior from the proposed
all-features contract. Existing specialized gates remain useful and retain their
baselines; passing them does not establish an all-features audit.

### Current capture gap inventory

Evidence paths in this subsection are repository-relative: `client/` means
`src/luminumbra_client/`, `core/` means `src/luminumbra_client/core/`,
`rendering/` means `src/luminumbra_client/rendering/`, and `frontier` means
`tools/gates/validate-engine-frontier.ps1`. Line numbers refer to the code reviewed
for this design. These are all sibling entry paths of the proposed contract;
headless capture is a wrapper around two of them, not a separate renderer.
Windows and POSIX use these same C++ paths; the frontier launch wrapper is
PowerShell and the existing assembly wrapper is Python.

ON means the normal producer is eligible with shipped configuration, not that
anything was visible. OFF means an explicit suppression. FORCED means a capture
pin, reset or fixture replaces the ordinary producer. CONDITIONAL requires content,
configuration, view or a named option. Unknown presence is never evidence of ON.

Shared defaults: `data/common/systems.json:5` enables plant growth, `:6` erosion,
`:38` weather hydrology, `:40` weather events, `:50` tree wind, `:51` procgen plants,
`:55` creature spawning and `:59` live weather. The live bridge feeds weather,
precipitation and clouds before capture overrides (`client/main_client.cpp:5706`);
lightning consumes the sim strike schedule (`:5736`). Ambient motes run in the
ordinary frame path without a `--no-ui` guard (`:6015`). Foliage preparation is
synchronous/complete for captures (`:1039`, `:5565`). Water, rivers, waterfalls,
caves and structures still require suitable generated/authored content and framing;
there is no universal presence test for these modes. Waterfall preparation is part
of world entry (`:4361`); isolation is a separate render/spawn mask
(`core/RuntimeScenarioConfig.h:77`, `client/main_client.cpp:2406`).
Grass can still be disabled by resolved graphics (`rendering/RenderPipeline.cpp:3851`);
isolation can suppress water, foliage, particles and lightning (`:3313`, `:3459`,
`:3522`, `:3546`). ON below assumes default graphics and no isolation override.
Sky/lighting receive cloud/moon inputs through their normal contexts
(`rendering/RenderPipeline.cpp:980`, `:1013`); visibility still depends on content
and camera, not just constructing those passes. Cave-flourish OFF below describes
the automatic scatter: `--debug-goto cave` can still light one framed hero crystal
(`client/app/CaveFlourishes.cpp:158`), without restoring the complete scatter.

| Mode | Creatures / animals | Foliage; caves; structures; water / rivers / waterfalls | Weather / precipitation; clouds / cloud shadows | Lightning; particles | Sky / moon / stars | Weather cycle; several sim days with creatures ticking |
| --- | --- | --- | --- | --- | --- | --- |
| `--timelapse` family (`--timelapse-frames`) | Ambient OFF by default; CONDITIONAL `--timelapse-living` permits wildlife; `--timelapse-creatures` photographs the nearest living regional animal (`--timelapse-species ID` picks the species; no animal in sight fails with `timelapse_no_living_animal_in_view`), and in worlds without regional animals uses ecology spawns/markers (`client/main_client.cpp:5555`, `:5933`; `client/app/ClientAppContext.h:165`). | Foliage ON/complete; optional grow/season are FORCED visual rebakes, simgrow uses live plants (`client/main_client.cpp:1012`, `:1024`). Cave flourishes OFF (`client/app/CaveFlourishes.cpp:75`); cave terrain and structures CONDITIONAL; water/rivers/waterfalls CONDITIONAL, dig/drain/rain alter the demo world (`client/main_client.cpp:892`, `:920`, `:976`). | Live weather, precipitation and cloud/shadow bridge ON if configured (`client/main_client.cpp:5706`). Rain demo FORCES hydrology input then evaporation, not a clear–storm–clear atmosphere script (`:980`, `:5274`). | Live strikes CONDITIONAL on schedule/view (`:5736`); motes/precipitation ON via common path (`:5716`, `:6015`), presence unverified. | ON, visibility CONDITIONAL on TOD/view. Start TOD/daystep options exist (`client/app/ClientAppContext.h:149`, `:159`); final frame has intervening live clock writes (`client/main_client.cpp:5692`). | Natural weather can evolve; no scripted full cycle. YES, extra fixed ticks can span days with opted-in creatures, but are added to normal frame ticks (`client/main_client.cpp:994`, `:5339`); not an exact-tick audit schedule. |
| Frame-scan | Ambient eligible when no scenario is active: the predicate does not exclude frame-scan (`client/main_client.cpp:5555`); assets/species still required (`:5575`). | Foliage ON/complete (`:1044`); cave flourishes OFF (`client/app/CaveFlourishes.cpp:76`); caves/structures/water/rivers/waterfalls CONDITIONAL. Scanner observes a rendered frame, does not enable these (`rendering/FrameScan.cpp:81`). | Live bridge ON/CONDITIONAL (`client/main_client.cpp:5706`); no weather pin in scan camera/TOD block (`:6038`). | Live strikes and common particles CONDITIONAL; no scan-specific guarantee (`:5736`, `:6015`). | FORCED noon `0.04` and fixed pose (`:6041`); sky ON, night moon/star evidence absent by design. | NO cycle or multi-day sequence: settles, writes once, exits (`:6197`, `:6419`). Sim ticks before capture do not prove creature progression over days. |
| World visual sweep (legacy still matrix; all-features profile refused before output) | Ambient OFF because scenario active (`client/main_client.cpp:5555`); no sweep creature fixture. | Foliage FORCED empty for upward cameras (`core/scenarios/WorldVisualSweep.cpp:379`). Other views use complete scatter. Cave terrain/structures/water/rivers/waterfalls CONDITIONAL; water-aimed cells require water draws/indices (`:430`). Cave flourish suppression depends on other capture flags, not scenario alone (`client/app/CaveFlourishes.cpp:75`). | FORCED independent clear/storm cells; clouds/shadows ON in both (`core/scenarios/WorldVisualSweep.cpp:455`, `:509`); storm rain ON, clear rain OFF; emitters cleared each cell (`:452`). | FORCED fixed active storm bolt, clear bolt OFF (`:479`, `:503`); particles reset, storm rain emitter added (`:452`, `:473`), other emitters not preserved. | FORCED discrete TOD/season matrix (`:528`); sky/moon/stars CONDITIONAL on cell/view. | NO temporal cycle: independent still weather cells. NO sim days/creature ticks inside synchronous matrix: callback only updates residency and renders (`core/ScenarioRunnerCapture.cpp:141`); settles are renders (`core/scenarios/WorldVisualSweep.cpp:391`). |
| Scenario capture (general) | Ambient OFF (`client/main_client.cpp:5555`); CONDITIONAL scenario-owned rigs. CreatureSlice explicitly probes planner and skinned draws before/after stimulus (`core/ScenarioRunnerCapture.cpp:2055`, `:2074`), not a general wildlife guarantee. | Foliage ON/complete except scenario/isolation overrides; caves/structures/water/rivers/waterfalls CONDITIONAL. Water smoke explicitly waits for water draws (`core/ScenarioRunnerCapture.cpp:476`); general capture does not. Cave flourishes not suppressed by scenario alone (`client/app/CaveFlourishes.cpp:75`). | Live defaults ON/CONDITIONAL, then scenario pins override (`core/ScenarioRunnerCapture.cpp:195`); no universal weather schedule. | Live CONDITIONAL or FORCED by atmosphere driver (`core/ScenarioRunnerCapture.cpp:198`). Particle availability/content CONDITIONAL. | Many visual smokes FORCE noon; other scenarios use their own pins/live clock (`core/ScenarioRunnerCapture.cpp:201`). | Scenario-specific; no generic clear–storm–clear or exact multi-day creature audit. Normal sim uses frame delta (`client/main_client.cpp:5339`); capture progress uses elapsed time (`core/ScenarioRunnerCapture.cpp:219`). |
| Time-of-day sweep | Ambient OFF (scenario); no creature fixture (`client/main_client.cpp:5555`). | Foliage ON; caves/structures/water/rivers/waterfalls CONDITIONAL; emissive discovery can change camera for an extra shot (`core/ScenarioRunnerDrive.cpp:736`). | Live bridge ON/CONDITIONAL; TOD pins do not supply a weather cycle (`core/ScenarioRunnerCapture.cpp:210`). Clouds/shadows follow live sample (`client/main_client.cpp:5724`). | Live strikes/particles CONDITIONAL (`client/main_client.cpp:5736`, `:6015`); no presence qualification. | FORCED summer/winter noon/dusk/night plans, one pending capture at a time (`core/ScenarioRunnerCapture.cpp:235`); not continuous dawn/dusk. | NO scripted weather cycle or multi-day animals. Season tick is a render pin, not elapsed sim days (`:245`). Frontier launches a timed scenario with `--no-ui` (`frontier:3035`). |
| Weather visual | Ambient OFF (scenario); no creature fixture (`client/main_client.cpp:5555`). | Foliage ON; caves/structures/water/rivers/waterfalls CONDITIONAL, not asserted by this gate. | FORCED clear control then rain floored to 1.0; final precipitation follows pin (`core/ScenarioRunnerDrive.cpp:245`, `:258`, `:282`). Clouds/shadows retain live bridge, not a prescribed full cloud cycle (`client/main_client.cpp:5724`). | FORCED bolt only in progress window 0.80–0.84 (`core/ScenarioRunnerDrive.cpp:305`); rain particles ON in weather phase, emission OFF in clear control (`:282`); ambient motes common. | FORCED noon (`core/ScenarioRunnerCapture.cpp:203`); sky ON, night moon/stars absent. | NO return-to-clear cycle or multi-day animals. Motion clip is 240 render samples at 1/60 s (`core/ScenarioRunnerCapture.cpp:90`); frontier also runs a separate 300-tick weather bench, not an ecological capture (`frontier:2596`). |
| Headless in-game capture gate | Same eligibility as frame-scan/scene when no scenario active (`client/main_client.cpp:5555`); no spawn/visibility assertion. | Foliage ON/complete; cave flourishes OFF for both legs (`client/app/CaveFlourishes.cpp:76`); caves/structures/water/rivers/waterfalls CONDITIONAL. | Noon scan retains live weather; night scene FORCES default None precipitation; clouds only explicitly replaced if requested (`client/main_client.cpp:5973`, `:5987`). | Scan live; night scene still inherits live lightning because scene block has no lightning override (`:5965`); particles ON but scene precipitation set to zero (`:5981`). | FORCED noon scan plus midnight `0.5`, full moon `1.0` scene; stars CONDITIONAL on view (`frontier:5867`). | NO: two independent still runs (`frontier:5847`, `:5877`), no continuous weather or multi-day creature progression. Hidden-window mode only sets window visibility (`core/RuntimeScenarioConfig.cpp:261`). |

`--no-ui` sets ImGui availability and skips UI setup, not weather, particles or
simulation (`client/main_client.cpp:1530`, `:2376`). Capture developer-widget policy
also suppresses shortcuts (`client/app/ClientAppContext.h:423`), but ecology's
creature labels remain an explicit exception (`client/main_client.cpp:6503`;
`docs/developer-console.md:141`). That label overlay is not animal visibility
proof. Deterministic still pins likewise do not imply deterministic temporal
sampling: ordinary frame dt is wall-clock derived (`client/main_client.cpp:4518`),
and current time-lapse adds ticks after readback. Its 45 initial settle frames
(`client/app/ClientAppContext.h:60`) do not settle each later sample. The existing
assembler's legacy path naturally sorts filenames and loads all frames, using
Pillow for GIF and optionally ffmpeg for MP4. Manifest-aware assembly is described
below; it does not produce a temporal contact sheet.

The temporal world visual sweep uses the admitted `temporal_audit` scenario runtime:
`--scenario=temporal_audit`, a canonical fresh-world plan and enabled completed-frame
diagnostics. Its camera is the fixed spawn-eye view described below. Temporal plans
with `--scenario=world_visual_sweep` or its environment fallback refuse before
startup writes. The ordinary still matrix retains its pins, order and all-features
refusal; the temporal runtime bypasses it entirely.

The GL-free `WorldVisualTemporalTransport` seam separates weather preparation from
completed-backbuffer validation around the app's existing render call.
`RunWorldVisualTemporalSweep` consumes each completed step through the same
`RuntimeTemporalAudit` sequence that owns simulation advancement and output
reservations. Each requested tick runs physics, normal session simulation
(including creatures and weather), streaming/water and water-authority promotion
in host order. Initial streaming may progress while simulation is frozen.
Readiness uses bounded protocol attempts. Positive planned deltas advance the
shared presentation clock at 60 Hz; frozen retries advance neither simulation nor
presentation. Clock admission checks the actual start tick, tick rate and resolved
calendar before reserving the output directory.

Weather-cycle runs use the shared `WorldVisualSweepWeatherSchedule` builder through
the admitted runtime's weather contract, installing five clear/ramp/storm/return
keyframes and the declared strike before world creation. The existing schedule
identity and persistence format cover these inputs. Other spans use natural
weather. Real weather/cloud/precipitation inputs retain particle state across
samples; this transport does not certify lightning or other visible-feature presence.

Output remains the runtime's RGB plus completed-frame diagnostic bundle, with its
full per-frame and aggregate reservations. The exclusive `<artifact_dir>/temporal`
directory and verified-file `sequence.json` completion publication described below
replace the sweep's former RGB-only manifest and completion-directory convention.
Failed runs retain incomplete evidence. Native captures and all-features presence
remain pending validation.

### E1: fixed-camera time-lapse audit runs

`BuildTemporalAuditPlan` implements the three span schedules below without driving
simulation or rendering. It records integer target ticks, rational sub-tick phases
with denominator 60, exact calendar/elapsed-day or weather boundaries, deduplicated
burst samples, and separately labelled 120-frame steady-lighting and weather night
holds. Burst windows center on crossings where possible and shift inside span
endpoints; a span too short for a complete burst refuses. Holds freeze the final
simulation tick while presentation advances at 60 Hz. The weather primary/steady
samples declare noon; night presence declares TOD 0.5 and a moon phase (full by
default). Other span samples follow the live calendar. No weather values are driven.

`ParseTemporalAuditPlanOptions` admits `--temporal-audit-plan` with `day-night`,
`weather-cycle` or `multi-day`. Require `--temporal-start-tick`,
`--temporal-tick-rate`, `--temporal-day-ticks`, `--temporal-dawn-tick` and
`--temporal-dusk-tick`; these describe the resolved simulation calendar, with dawn
and dusk as midnight-origin day offsets. Weather plans also require
`--temporal-strike-tick`, an offset in the storm interval [50T,90T).
Optional `--temporal-frame-limit` and `--temporal-tick-limit` can lower the hard
4,096-frame and 10-million-tick ceilings; `--temporal-moon-phase-milli` declares
0..1000. Accept both `--option=value` and `--option value`. Missing, duplicate,
unknown, partial, signed, overflowing or out-of-range options refuse with a reason.
Tick rate is bounded to 1..1000 Hz; start/end must fit `WorldClock::kTickLimit`.
Calendar crossings require 0 < dawn < dusk < D; non-weather strike inputs refuse.

Planning traverses at most 721 sparse candidates, eight boundaries and eight
121-candidate burst windows plus 240 hold frames, before sorting/deduplication.
The O(1) advancement query refuses clock overshoot, a clock before initialization
or a missing frame index. Warmup/readiness/sample-settling bounds below are recorded
in the plan, along with conservative total presentation/render-attempt bounds
including unsaved substeps (at most 600 million span presentation steps before
holds/readiness). No frame-delta or wall-clock input enters scheduling.
Registered `TemporalAudit.*` regressions cover admission, exact scheduling,
deduplication, limits, fixed-site/A4 byte admission and both startup refusal paths; native execution is pending.

`TemporalAuditSequence` implements a GL-free execution protocol for one admitted
schedule. It re-admits and compares the complete plan, checks overflow-safe
aggregate frame/manifest reservations against a caller-lowered 512 GiB ceiling,
and refuses before issuing an executable step when admission fails. The transport
supplies enforceable upper byte bounds including every frame's A4 bundle and
metadata; this protocol does not estimate those bounds from resolution alone.
Queries are idempotent until acknowledgement. Each advance requests exactly one
simulation tick and verifies the resulting clock; outside advancement, overshoot,
stalled ticks and failed steps cause sticky refusal. Unsaved presentation steps
are at most 1/60 second, including fractional intervals ending at sample ticks.
Warmup uses exactly 90 frozen-tick frames. Initial readiness permits 300 held-phase
attempts; sparse samples settle for three held-phase frames and every sample
permits 60 readiness attempts. Dense samples omit settling. Retries neither tick
simulation nor age presentation. Final-tick holds preserve their planned order.
Calendar phase comes from integer tick plus its rational subframe; the owner must
resolve solar TOD through the session calendar and apply the explicit noon/night
controls, rather than using wall time or assuming symmetric daylight.

Capture acknowledges nonempty output within its reserved frame bound; only after
all captures does the protocol issue publication of the completion manifest.
Failure or cancellation remains incomplete even after partial captures. The basic
protocol owns no filesystem destination, scenario counters, recorder or runtime state. Registered
`TemporalAuditSequence.*` regressions exercise endpoints, rational bursts, holds,
readiness exhaustion and last-attempt success, exact settling, phase/controls,
byte-boundary and altered-plan refusal, clock/transport faults, partial publication
and real creature-brain ticks matching ordinary fixed ticking. `TemporalAudit.*`
additionally exercises the runner's shared tick driver. These native tests are
registered, not execution evidence.
The runner now owns temporal simulation/physics advancement and completed-frame
capture; native execution remains pending. A4 still refuses unsupported contributor
coverage. No all-features runtime support is claimed.

The renderer exposes an explicit `DeferredOnlyFixedSite` policy for a single
admitted A4 diagnostic frame. It omits procedural plants, scent decals, forward
water and waterfalls, glass accumulation and resolve, foliage and particles before
draw submission. The scene-compositing weather overlay and its snapshot are also
omitted because that overlay has no exact contributor mask. Supported deferred
geometry, lighting, sky and lightning remain, including weather inputs to lighting
and sky. Scene-overlay grading and weather precipitation particles are omitted.
The capture's
`render_settings.capture_policy` is `deferred_only_fixed_site`. This is a reduced
capture, so it cannot establish all-features or precipitation evidence. Default
renders and unadmitted diagnostic requests retain their existing behavior and
unsupported-contributor refusals. Paired replay refuses before changing the capture
when nonempty glass lacks prepared OIT targets, valid accumulation/resolve shaders
or draw VAOs; an ordinary glass frame prepares those resources. Empty glass needs
no OIT resources. Resize retires the targets and requires preparation again. Water
visibility evidence is invalidated at every frame start, including omitted water
submission and layer isolation. Registered
`PassContext.DeferredOnlyDiagnosticPolicyOmitsUnsupportedDrawsForOneAdmittedFrame`,
`PassContext.DeferredOnlyWeatherOmitsSceneOverlayAndCompleteRetainsRefusal`,
`PassContext.OmittedWaterInvalidatesVisibilityAcrossPolicyAndIsolationChanges`,
`PassContext.PairedReplayRefusesColdGlassWithoutChangingReducedCapture`
and Python attribution-wiring regressions cover admission, active rain/snow/fog,
stage exclusion, water evidence lifetime, replay resource admission, metadata and
policy isolation. The policy has no temporal runtime caller yet:
fixed-site transport integration and native day/night and weather-cycle
recapture with non-vacuous manifests and bounded payload verification remain
pending. No authority revision, simulation identity or save format changes.

The optional GL-free file transport acknowledges immutable completed payloads with
`acknowledgeCaptureFiles`. It opens and verifies the directory and each regular
file, reads at most 128 MiB per payload and at most 12 payloads per frame, and hashes
the exact binary bytes read using SHA-256. All relative paths are lowercase ASCII leaves
beginning `frame-<frame_index>.`, at most 128 bytes; duplicate names, wrong frame
prefixes, empty payloads, directory escapes and byte-reservation excess refuse.
The caller must enumerate every completed-frame payload, including A4 sidecars,
and must keep the directory and acknowledged files immutable. All captures and
the manifest must share that directory; changing it refuses. The fixed-site runner
enumerates the RGB image, capture manifest and every A4 sidecar explicitly; it
acknowledges the immutable payloads before sequence publication.

`completionManifest` serializes only after all file-backed captures are acknowledged.
Its JSON schema is `luminumbra.temporal_audit_sequence`, `version` is 1 and `status`
is `complete`. `plan` records the full request, settling/work bounds and planned
frame order; `plan_sha256` hashes its compact, lexicographically keyed JSON bytes
without a trailing newline. `frames` preserves capture order with `index`, `tick`,
`sub_tick_60` (denominator 60), `kind`, `control`, `dense`, `hold_frame` and ordered
`payloads` containing relative `path`, exact `bytes` and lowercase `sha256`.
Version 1 encodes span as day-night=0, weather-cycle=1, multi-day=2; frame kind as
sequence=0, steady-hold=1, night-presence-hold=2; control as live=0, noon=1, night=2.
There are no wall-clock fields. Serialization is bounded to 16 MiB and the admitted
manifest reservation. The assembler's reader fixtures use this format contract;
there is no native sequence artifact yet.

Only a pending publication step can call `publishCompletionManifest`: validate
first, exclusively write/close a sibling `.tmp`, then publish through A4's shared
identity-checked journal without replacing an existing destination. The parent
must already exist. Manifest names are lowercase ASCII leaves of at most 128
bytes; reserved device stems and NUL in any supplied path refuse before writes.
This operation creates no parent directories. Failed publication may
retain staging evidence but never publishes a new complete destination. Cancellation,
partial captures and byte-only acknowledgements produce no completion manifest.
Registered sequence regressions cover serialization/version/order, known text and
binary hashes, exact tick counts through file acknowledgement, malformed/missing/
oversized payloads, occupied destinations/staging, cancellation and reservation
failure before filesystem writes. Native execution and mutation runs remain pending.

The planning parser remains independently callable. Both startup parsers now admit
`--scenario=temporal_audit` with a plan, `--capture-diagnostics`, site `spawn` and
ROI `full-frame` (the defaults for `--temporal-site` and `--temporal-roi`). Execution
requires a fresh seed-424242 default world at tick zero and the canonical 30 Hz,
162000-tick calendar (dawn 27000, dusk 135000). Alternate worlds, cameras, calendars,
independent capture drivers and timed runs refuse. This is a single fixed spawn-eye
view: position is spawn plus 1.8 metres vertically, yaw -90 degrees, pitch -10 degrees.
Arbitrary sites, ROI selection and feature profiles remain later work.
Execution uses the QA client scenario runner, as do the existing frontier scenarios;
the ordinary client continues to refuse QA scenarios when that harness is not linked.

Admission checks the pinned 3840x1600 extent against A4's 512 MiB staging reservation
and reserves 51 bytes/pixel plus 64 MiB of metadata per frame, plus a 16 MiB sequence
manifest. `--temporal-output-bytes` can lower the 512 GiB aggregate ceiling. Every
plan must fit its entire reservation; larger multi-day plans can refuse this bound.
Invalid site/ROI, probe, calendar and byte-budget inputs refuse before world or
output creation, including save-root creation. The runtime creates one exclusive
`temporal` directory under the artifact root and never reuses partial output.

The runner supplies only requested fixed ticks to normal `GameSession` simulation
and physics; creatures remain on the normal simulation tick path. Frame delta
supplies no additional ticks. Warmup, settling and readiness use the protocol's
bounded frozen-tick steps; readiness retries also freeze presentation. A failed
simulation barrier aborts rather than accumulating another tick. The weather span
installs the existing versioned weather schedule before world creation, using its
existing session identity and persistence contract. Calendar TOD resolves through
the session calendar; noon/night holds are render-only. Each completed RGB/A4 bundle
is file-acknowledged, then `sequence.json` is published only after the final capture.
Failure or cancellation preserves partial evidence without a complete sequence manifest.

The existing `TimeOfDaySweep` frontier family has an explicit `-TemporalAudit` leg
for this fixed-site weather capture. It has not run here: native fixed-site capture,
A4 contributor coverage at that site and visual qualification remain native-pending.
A4 producer/extent refusal is preserved, including forward contributors and later
deferred contributors. The ordinary spawn view can contain these contributors,
and weather precipitation uses forward particles: this wiring does not yet enable
a complete native sequence with those contributors active. A fixed-site producer
policy or the missing A4 producer coverage is a separate prerequisite; admission
does not promise that coverage. Manifest-aware assembly follows; shared
producer policy and all-features evidence remain pending.
No save-format, authority revision or hash algorithm changes are made. The remaining
section specifies the broader execution contract.

`tools/timelapse.py --manifest PATH` explicitly selects a version-1 sequence
manifest with any filename inside or outside the frame directory, requires
complete status and validates the canonical plan hash. An in-directory manifest
is excluded from extras by file identity. Missing, unreadable, nonregular, oversized
or invalid explicit manifests refuse without legacy fallback. Assembly joins
capture records by index to planned tick order, preserving equal-tick holds,
and requires exactly one image per frame under the existing pattern option.
Missing, extra, duplicate, malformed or hash-mismatched inputs refuse. Every
payload, including sidecars, is size/hash checked through the shared verified-file
reader; image bytes are copied from those same descriptors into private staging.
The assembler admits at most 4,096 frames, 12 payloads per frame, 128 MiB per
payload and 512 MiB total payload bytes before decoding/encoding. The selected
manifest is capped at 16 MiB; the frame scan permits 100,000 flat entries without
reading unrelated JSON documents. Decoded RGB buffers reserve at most 512 MiB in aggregate; dimensions are at most 16,384
and image area at most 16,777,216 pixels before and after scaling. GIF uses Pillow;
requested MP4 requires ffmpeg. Missing/failed encoders and empty videos refuse
without publishing either staged output, preserving existing destinations.
No partial-output mode is added. Without `--manifest`, the legacy pipeline and
optional encoder fallback are retained and no manifest discovery runs. Registered
stdlib-only `TemporalAssemblyPython` regressions cover order, hashes, partial input, budgets, staged bytes, fake-encoder
failures and legacy byte parity. This is offline assembly, not native capture,
temporal metric qualification or all-features support.

Use the audit site's recorded seed, content/settings identity, camera position,
orientation, projection, resolution and D2 ROIs. Run each site/camera from the same
fresh deterministic initial state for each of the three spans below. Sites must
cover foliage/LOD boundaries, open water/river/waterfall, structures and cave
interior/mouth plus sky; additional fixed companion cameras are explicit site
entries, never camera motion hidden inside a sequence. Refuse a missing site,
unknown ROI or unsupported producer. Do not replace a site with the current
spawn-grove camera or reframe it after a feature goes missing.

Let D be the resolved simulation calendar's ticks per day and T the recorded
simulation tick rate. Record both; do not equate a render season pin with sim
elapsed time. The planned scheduler owns all tick advancement: no extra ordinary
frame-delta ticks, no dropped catch-up ticks, no wall-clock phase selection.
After initialization, advance exactly to target integer ticks through normal
simulation, including creatures, plants, erosion and hydrology, with the same
participating region/streaming policy recorded for replay. Preserve physics and
creature movement dependencies; fail on scheduler faults or stalled progression.
Audit annotations must not modify ordinary play or authority state. Scripted
simulation inputs must participate in the existing config/session identity and
save/replay hash paths; any required format change needs its own versioned
read/write migration slice before admission, never an unversioned audit field.

| Span per site/camera | Planned cadence and controls |
| --- | --- |
| Full day/night | Inclusive samples from tick t0 through t0+D, every ceil(D/720) ticks plus exact endpoint. TOD follows the sim calendar through dusk, midnight and dawn. Record actual intervals, not a claimed 720 equal intervals when division has a remainder. |
| Weather cycle | 120 sim seconds: 20 clear, 30 ramp to storm, 40 storm, 30 return to clear; one sample per T ticks plus both endpoints and every phase boundary. Pin TOD at noon for response comparison, recording that render-only pin. Weather remains enabled in clear phases. |
| Several sim days | Three complete sim days, inclusive t0 through t0+3D, every ceil(D/240) ticks plus exact endpoints/day boundaries. Use live plants and natural erosion/hydrology; animals stay active. Do not substitute visual grow/season or dig/drain demos for ecological progression. Report actual plant stages, erosion deltas, water levels and animal displacement even when change is zero. |

For micro problems, add a 120-render-frame burst at 60 Hz at dusk, dawn, each
weather boundary and a scheduled storm strike; deduplicate overlapping samples.
Each pair of burst renders advances one 30 Hz sim tick (generalize from recorded
T); subframe presentation time is rational and recorded. Also capture a 120-frame
steady-lighting hold with moving-subject masks for flicker analysis. After the
weather span's final clear endpoint, add a separately labelled 120-frame night
presence hold at render TOD 0.5, the same camera and the final sim tick, with a
declared moon phase. Include it in that capture's feature evidence and frame
budget, but exclude it from weather-response and lighting-continuity metrics.
This gives moon/stars a predeclared window even though the primary weather
comparison pins noon; if the fixed view cannot show them, refuse coverage. The
weather cycle's noon/night pins and holds are explicit controls, not a replacement
for the live multi-day clock. Long intervals still execute every sim tick and
required particle presentation substep; sampling sparsely must not reset particles or freeze animals.

Warm up for 90 render frames at fixed 1/60 s presentation steps with simulation
frozen at the admitted initial tick, then require residency, required meshes,
foliage and expected feature readiness; at most 300
additional render attempts at a held presentation phase. Record t0 and the
exact warmup history so worker scheduling cannot change initial simulation time.
At each sample, allow 3 render-only settle frames, then at most 60 upload/readiness retries
with simulation and presentation phase held fixed. Settle frames do not enter the
sequence or spawn/age particles repeatedly. Refuse exhausted readiness; never
capture a half-loaded frame as a valid sample. Dense bursts preserve temporal
history and have no per-frame history reset.

Weather scripting is a new tick-indexed scenario input, applied before simulation
weather/hydrology consumers and mapped through the live render bridge afterwards.
Use an explicit versioned keyframe table of category, precipitation, storm,
wetness/fog, wind and cloud targets with specified interpolation, seed-derived
strike tick/position/magnitude and precipitation emitter seeds. Record requested
and actual sim/render states; disagreement fails the run. Clear–storm–clear must
reach zero precipitation at both ends and at least one scheduled visible strike
in the storm interval. Do not reuse elapsed-progress pins, a permanently active
bolt or render-only rain as evidence that the simulation experienced the cycle.
The script/config/content digest must cover resolved referenced bytes in canonical
order. If the existing configuration cannot express a field, report unsupported
until its scenario adapter and deterministic regression exist.

Planned output is `temporal/<site>/<camera>/<span>/`, with `run.json`,
`frames/frame-000000.png` (or PPM) and each frame's A4/D1 bundle/manifest,
`metrics/`, and `review/sequence.gif`, `review/sequence.mp4`,
`review/contact-sheet.png`, `review/worst-<metric>.png` and `review/review.json`.
Frames are ordered by manifest indices, never directory glob order. Input readers
refuse unknown schemas, partial payloads, duplicate keys/indices, nonfinite or
out-of-range numbers and inconsistent tick/phase bounds. Open each input once,
verify a regular file within the run root and hash/decode that same handle; reject
links, escapes and device/FIFO inputs. Close payload handles before rename or
cleanup on Windows; retain the A4 identity-checked cleanup rule. The run
manifest carries schema version, completion/refusal reason, seed, build and resolved
content/config/script hashes with scopes/unavailable reasons, backend/device,
feature-profile digest, site/ROI version, T/D, start/end/target/actual tick,
subframe time, TOD/season, full requested/actual weather/cloud/strike states,
particle seeds, fixed camera/matrices, resolution/exposure/history policy, readiness
and settle counts, per-frame feature evidence and payload hashes. Bind evidence
to the same completed frame; capture-local IDs may change between frames.

Publish payloads first and completion manifest last into a fresh destination,
using A4's transaction/cleanup rules; any refusal stays incomplete/failed. Assembly
validates every expected frame/bundle and hash before writing derivatives. A
missing/corrupt/duplicate/out-of-order frame leaves a labelled contact-sheet slot
and fails assembly; it is never omitted. GIF and MP4 play at 12 fps for the sparse
sequence and 60 fps for separately labelled bursts; label tick/TOD/weather/camera
on the contact sheet and include start/end, phase boundaries and worst frames.
Both formats are required for a complete review; missing Pillow/ffmpeg is an
explicit assembly failure, preserving raw evidence, not a successful skipped MP4.
Assembly success leaves visual approval pending.

Bound each site/camera/span to 4,096 recorded frames including bursts, 10 million
sim ticks, 16,384 pixels per dimension and 16,777,216 pixels per frame. Cap a run
at 32 site/camera pairs and 512 GiB of outputs, checked with overflow-safe exact
byte arithmetic before allocation/output. Refuse rather than shorten a span.
Stream assembly/metrics with at most three full-resolution frames, 512 MiB CPU
staging, and one A4-bounded bundle at a time; never load a whole sequence. GIF
palettes/encoder buffers count against this budget. Per-frame work is bounded by
pixels and participating items, never a fresh whole-world scan; run analysis is
O(frames × pixels × fixed metric count). Preflight bounds include readiness and
all simulation/presentation substeps, not just saved frames.

### Pixel defect detectors for captured frames

`tools/frame_defects.py` holds deterministic, numpy-only detectors that run on a
single RGB frame plus scene labels (weather, sun elevation). They are wired into
`tools/visual_critique.py` (sweep cells and a `scene` subcommand for one
`--scene-config` capture) and `tools/timelapse_critique.py` (per-frame flags and
the frame JSON). Every flag blocks under `--strict`.

| Flag | Defect | Runs when | Threshold state |
| --- | --- | --- | --- |
| `EDGE_BLACK_WEDGE` | near-black region touching the frame edge | always | native constants copied from the frame-health check |
| `BRIGHT_SPECKS` | isolated bright dots | dry weather only | native constants, one flagged and one clean native sky crop |
| `SNOW_RAIN_STREAKS` | thin falling streaks under snow | snow without rain or storm | provisional |
| `DUSK_FOG_WEDGE` | large hard-edged triangular dark region in lit ground or fog | sun elevation -6 to 12 degrees | provisional |
| `CANOPY_SHADOW_ORANGE` | shadows markedly warmer than the lit ground | sun elevation at least 20 degrees, not storm | provisional |

The detectors use display luma in [0, 1]. Box averaging reduces the image by
`max(1, floor((height + 400) / 800))` along each axis. Densities use megapixels
at that scale. The two shadow checks halve both dimensions again if the
result is at least 600 pixels tall. Boxes use inclusive source pixel coordinates.

- **Floating dots** require at least 8 isolated components per megapixel.
  Each contains at most 36 eight-connected pixels with luma at least 0.60
  and contrast at least 0.25 above the surrounding 3–5 pixel square ring.
  Ring standard deviation must be at most 0.05. Time-lapses require zero
  weather, rain and storm intensities and zero live precipitation particles.
  Older manifests lack the particle count and use intensities alone.
- **Snow streaks** require at least 60 falling streaks per megapixel. Each
  has 4–600 eight-connected pixels at least 0.06 above the ring mean,
  ring standard deviation at most 0.08, principal length at least 8 pixels,
  aspect ratio at least 3.5 and tilt within 35 degrees of vertical.
- **Dusk fog wedges** are connected shadows in the lower 60% of the frame.
  Luma must be below 55% of a lit row median of at least 0.08. The shadow
  must cover 1.2% of the frame and span at least 12% of its height and
  6% of its width. The fitted width must change by at least half the widest
  row with R² at least 0.90. The median luma step across visible edges
  must reach 0.12 using three pixels on each side.
- **Canopy shadows** require luma at least 0.04 and below 60% of the local
  mean within 18% of frame height. Shade must fill a square of radius 1.1%
  of frame height. Orange-brown pixels have red above green above blue and
  a warmth score `(R-B)/(R+B)` at least 0.10 above the nearby lit average.
  They must cover at least 0.5% of the frame and half the qualifying shade.

`tools/test_frame_defects.py` generates the synthetic fixtures and checks both
native crops in `tools/testdata/frame_defects/`. Retune provisional thresholds
with native recaptures and a matching fixture. Dark soil can mimic orange
shade. A capture must show lit fog or canopy shade to test those defects.
Unknown sun elevation skips both shadow checks. Solar time 0 is noon,
0.25 is dusk and 0.5 is midnight. The client accepts `--timelapse-tod dusk`
and the scene critique accepts `--time-of-day dusk`. Use numeric
`"time_of_day": 0.25` in client scene JSON.

Capture the heat-shimmer effect with `--effect-heat-shimmer` or
`"heat_shimmer": true` in client scene JSON. It is off by default and needs
direct sun on dry, snow-free ground.

Capture motes that belong to a place with `--effect-place-motes` or
`"place_motes": true`: a soft glow around lit landmarks, and pollen, dust or
frost by biome (`data/common/particles/biome_motes.json`). Also off by default.

`frame_defects.py compare A.json B.json` reports the edge-wedge bounding-box
overlap per frame between two time-lapse analyses, so a wedge that keeps the same
shape in a depth or normal debug view can be told apart from a shading-only one.
`visual_critique.py scene <image> --config scene.json --strict` checks one
scene capture with the weather and solar time from its config.

#### World repetition

Run the placement check without a renderer.

```sh
python3 -B tools/placement_repetition.py test/fixtures/world_content/placements.json --strict
```

The fixture covers a square kilometre. Each placement specifies a part, horizontal
coordinates `x` and `z` in metres in [0, 1000), and `yaw_deg`. Give members of
each vignette a shared `cluster` name, unique to that instance. The JSON report
on stdout includes the following measurements. Any flag fails `--strict`.

* `TIGHT_IDENTICAL_PLACEMENT` means the closest pair in a part and 30-degree
  yaw bucket is less than 5 m apart. Buckets start at zero and wrap at 360.
  A singleton has a null distance.
* `DUPLICATE_CLUSTER` means two clusters within 500 m share the same parts,
  facing buckets and relative offsets rounded to centimetres. Translation and
  member order do not affect the match.
* `UNIFORM_DENSITY` means the population standard deviation of placement counts
  divided by their mean is below 0.15. Counts cover all 25 cells of side 200 m,
  including empty cells, in rows of increasing z with x increasing within each row.

For one run of the [forest route](@ref atlas-world-content-routes), put the
ground, elevated and return captures in directories `0`, `1` and `2`
respectively. Keep each endpoint's `scene.json` and `original.ppm` together.

```sh
python3 -B tools/visual_critique.py route "$FOREST_RUN" --strict
```

The command checks the requested poses, weather and solar time against the pinned
recipe. Follow the route guide to verify the actual capture manifests. The command
writes the usual `objective-critique.json` and Markdown reports. It scores each
frame independently so the planned return to ground can reproduce the first view.
Sweep and single-scene reports include the same `metrics.repetition` measurements.

* `LUMA_TILE_REPEAT` blocks at 0.90 horizontal or vertical luma autocorrelation.
  The detector subtracts row and column means in a window of up to 512 by 256
  pixels in the bottom half.
* `SKY_SILHOUETTE_REPEAT` blocks at 0.92 autocorrelation of the strongest
  downward luma edge heights across the sky band. The report also gives an
  eight-bin histogram of those heights.
* `PATCH_REPEAT` blocks at 0.995 zero-mean normalized cross-correlation between
  disjoint, detailed 16 by 16 patches sampled on a grid and around contrast edges.

Both periodicity checks require a peak at least 0.3 above a preceding trough,
a lag of at least four pixels and room for three periods. Patch sampling is
bounded to 512 windows, so small copies between samples can escape detection.
The provisional thresholds use synthetic controls in `tools/test_capture_repetition.py`.
Confirm margins with native captures before retuning.

#### Software GL controls for pixel defects

These readbacks use controlled geometry and the production shaders. In the
canopy test, the unmodified march at `130f365286` returned 0.062 visibility
on open sky in both position modes. The corrected march returns 1.0 and
reduces the read count on the repeated coarse sample from sixteen to eight.
A distinct roof still gives less than 0.4 visibility.

The following fault injections failed under llvmpipe. Restoring the current
inputs passed the same probes. The controls isolate specific mechanisms.
They cannot identify a pixel in a private capture.

| Probe | Changed input | Observed failure |
| --- | --- | --- |
| `CoolSkyPreservesBrownSoilInGrazingShade` | Use pointwise Fresnel with the full sky irradiance | Blue exceeds green and green exceeds red at grazing incidence |
| `DistantWaterStillUsesOpaqueTerrainDepthAndRejectsDryGround` | Restore additive caustics and broad shoreline foam from before `9fa0e11` | Peak channel 1.303, zero colored shallows against a minimum of 16 |
| `AerialHazeContinuesAcrossDistantTerrainAndLeavesOnlySkyClear` | Treat reversed depth up to 0.0001 as clear | Distant haze drops to zero |
| `FroxelSunVisibilityIsFilteredAndFlooredAcrossAShadowEdge` | Replace the visibility floor with a binary threshold at 0.5 | The fractional shadow transition disappears |
| `AmbientDustNeverFormsBrightSpecksOverGround` | Use the particle fragment shader preceding `44f83bc7ba` | The ground probe counts nine bright specks |
| `ReversedDepthSoftParticlesFadeAgainstGeometry` | Force snow to use the rain aspect of seven | The two orthogonal profiles cover 2 and 32 pixels |
| `SnowSwitchRetiresStaleRainParticles` | Omit retirement on a precipitation switch | Old particles survive the switch |

For the right edge, a separate 60-frame camera probe advanced yaw by 0.12
degrees per frame from -159.15 degrees at pitch -3.4 degrees, vertical FOV 45
and aspect 16/9. It unprojected points at normalized device X 0.995, Y in
{-0.5, 0, 0.5} and reversed depth in {0.02, 0.005}. The frustum cache from
before `5ac9691c3e` rejected 324 of 360 in-view points. Per-frame planes
rejected zero. Both frame-health triangle and border tests passed. This
measures plane errors independently of chunk bounds and the private camera.

#### Midnight showcase

Capture the grove, sunset vista and moon as three clear midnight stills on the
default preset. The command creates a fresh directory for each camera's frames
and saves, writes a critique JSON per view and assembles the GIF only if all
three views pass their strict pixel checks. Each manifest must record solar
time 0.5. The moon view requires the moon camera tag and a visible disc.
The grove and vista reject that tag and must show enough open sky at the
projected horizon to measure abrupt steps and broader dark strips. The
showcase also checks for straight edges in the aurora mask and for a compact
disc wherever the moon projects into the frame.

```bash
out=$(mktemp -d)
python3 -I -B tools/timelapse.py "$out/views" --midnight-showcase build/release/bin/luminumbra_client_app \
  --fps 1 -o "$out/midnight.gif"
```

Use `--timelapse-moon` for the moon alone. It defaults to solar time 0.5,
clear weather with zero cloud cover and full illumination. Set `LUMIN_MOON=1`
to override any local phase setting. The camera follows the seasonal moon
direction with the disc centred horizontally one third down the image.
`--timelapse-tod` and a positive `--timelapse-daystep` can track it across
midnight. Each tagged frame must show the disc.

Use `--timelapse-snow` to pin settled snow on the ground and props without
waiting for snowfall. It covers fully by default. `--timelapse-snow-percent 40`
sets a partial cover. Combine it with `--timelapse-weather clear` for an open sky.
Only the presentation changes. The live accumulation and simulation are untouched.

Use `--timelapse-fixed-clock` when two runs must show the same water, sky and clouds.
It also starts the temporal jitter again at the first settle frame, so that both runs
capture the same sub-pixel offset.
With it, `--timelapse-falling rain` or `--timelapse-falling snow` draws falling
particles in fixed steps. `--timelapse-rain` is something else: it floods the land.

Use `--timelapse-hearth` to photograph a fire without a player. It lights one hearth
with six logs, 3 m in front of the camera's ground point, once the view has settled.
The run fails if the hearth cannot be placed. Without `--cam-pos` the camera stands
at the spawn point and looks at the fire.

- `--timelapse-hearth-distance 12` moves the hearth 1 to 30 m away, for a wide view.
- `--timelapse-hearth-rain light` or `heavy` sets the weather of the simulation, so the
  rain also weakens the fire or puts it out. Without it the sky is clear.
  `--timelapse-rain` and `--timelapse-falling` do not rain on the fire.
- `--timelapse-hearth-shelter` keeps the rain off the hearth. No roof is drawn.

`--timelapse-ticks` sets how many simulation ticks pass between frames, at 30 per
second. Heavy rain puts an open fire out in 60 to 90 seconds, so this covers it:

```bash
luminumbra_client_app --hidden-window --no-ui --timelapse-hearth \
  --timelapse-hearth-rain heavy --timelapse-frames 24 --timelapse-ticks 150 \
  --timelapse-tod 0.5 --timelapse-daystep 0 --timelapse-dir "$out/hearth-rain"
```

Use `--timelapse-body RACE` to photograph a race's body in the real world with the real
renderer, driven through the same body and session code that a player uses. The script presses the
stance step and moves the stick as a pad does, so the picture shows what a player gets: the camera
clamp, the stride of the step sounds and the figure's clips. Nothing changes in normal play. The
race is an id of `data/common/game/races.json` and its character pack must be installed to see
the figure; without a pack the stand-in is drawn. The frames start once the body stands as asked.

- `--timelapse-body-stance stand|crouch|crawl` presses the stance step until the body is there.
- `--timelapse-body-speed 1.25` walks at 0 to 8 m/s along the view. Above the walk speed of the
  race the sprint is held, so 3.6 is a jog and 6 a run for a race with a 3.6 m/s walk.
- `--timelapse-body-view first|outside` is the player's own view, or a camera round the body
  with the full figure. The outside view also takes `--timelapse-body-distance 1..10` metres and
  `--timelapse-body-angle` degrees from the front of the body: 0 in front, 90 its right side,
  180 behind.
- `--timelapse-body-pitch -89..89` and `--timelapse-body-yaw -180..180` turn the view from where
  the body starts. The camera clamp still applies, so a steep angle shows what the player sees.
- `--timelapse-body-place open|wall|corner|ceiling` builds a wall, a corner or a ceiling from
  filled terrain at `--timelapse-body-gap` metres (0.3 to 3, default 0.7) from the feet, once the
  stance is reached and the first 240 frames have passed (terrain edited before the ground's
  water is admitted stops the region scheduler). For a ceiling the gap is the height of its
  underside above the feet, which must be above the body's height in the stance. A body that
  walks at a wall or a corner stops about 0.55 m from it and stands there: the game leads a body
  that is pressed on a wall along it, and a shot at a wall wants the body at the wall. A face of
  filled terrain is lumpy, so the body stands a little nearer than the gap when it is built.

The body walks until the frames end, so `--timelapse-ticks` is the time between two pictures at
30 ticks per second, for example 3 for a walk cycle. It excludes `--timelapse-hearth` and
`--cam-pos`.

```bash
luminumbra_client_app --hidden-window --no-ui --timelapse-body dipsnout \
  --timelapse-body-stance crouch --timelapse-body-speed 0.9 --timelapse-body-view outside \
  --timelapse-frames 12 --timelapse-ticks 3 --timelapse-dir "$out/crouch-walk"
```

`tools/timelapse_critique.py analyze FRAMES_DIR --strict` checks frames tagged
with `render_settings.timelapse_camera` set to `moon` using the recorded camera
and sun direction. The frame report includes `moon_disc_pixels`. An absent
or offscreen disc raises `MOON_DISC_MISSING`. Grove and vista frames have
no disc requirement. Use the offline critique for a single still because the
native sequence verdict also requires a twilight passage.

#### Native recapture for pixel defects

From the checkout on a native graphics host, use the version-stamped client,
matching QA client and the content pack actually loaded by both binaries.
Set `CLIENT`, `QA_CLIENT` and `CONTENT_PACK` to those files. Choose a fresh
private directory for `OUT`. The existing offline critiques require their
usual image dependencies. The soil comparison uses only the Python standard library.

```bash
bash tools/rendering/acceptance/recapture_visual_defects.sh "$CLIENT" "$QA_CLIENT" "$CONTENT_PACK" "$OUT"
```

Keep the package version, hashes, configuration, reports and captures together.
The script records input file hashes before and after the run. Verify the pack
mount separately. Preserve earlier isolation, rejected-fit, quadrature, LUT
lifecycle and water readbacks. The new captures use the current matrix poses.

- Inspect settled Default/424242 ground at FOV 110 for cool shaded soil and
  retained sand detail in quiet shallows. Compare against the water-off view.
  For canopy shade compare both half-scale frames with the native-scale view.
  The pair check verifies the actual G-buffer sizes and lighting uniforms.
  Confirm shade is visible in the frames. Review the sweep's dusk
  fog planes at both audited yaws and its down35 clear detail scores.
- Compare snow with particles off and with the rain control. Check that
  flakes are visible. A direct weather pin overrides the simulated weather
  in the live manifest and terrain receipt, as it does in the overlay.
  In schema 1, `live_menu_preview` mirrors `live_menu_preview_preference`.
  Neither key indicates a menu draw. Check dry frames for bright specks and
  review the culling pair at indices 40, 60, 95 and 133. This full-day pan
  exercises the edge case independently of the private recording's camera.
  The pair check requires all 145 camera poses and ticks to match, checks
  the saved preference alias and verifies opposite culling settings.
- Recheck the high pair with
  `python3 -B tools/rendering/acceptance/visual_defect_pairs.py soil "$OUT/high" "$OUT/high-no-aerial"`.
  Both frames must show live and distant submissions in the same mode with
  matching `u_farSunEnabled` values. For Ladder, `far.coverage_settled` must
  be true and the cave and numeric policies must match. Legacy requires a nonempty
  set of wanted regions, all resident with none missing, stale or pending.
  The report records the mode. Legacy combines land and water draw counts.
  Neither mode identifies the owner of each pixel. The central third and
  outer thirds of the lower half only approximate residency.
  The comparison requires identical depth,
  soil ID, albedo and normal at each retained pixel, at least 64 matches and
  a majority of covered soil in each region. It reports mean linear albedo,
  adjacent normal differences, opacity and display RGB. Aerial haze is the
  leading explanation when the outer region is hazier and brighter in all
  channels and disabling aerial removes over half the summed absolute RGB
  difference. Exit 1 calls for inspection of the residual. Exit 2 means the
  comparison lacks valid evidence. Neither result justifies a palette change.

For a shorter fixed-camera check and an additional fog pair, use the following runs.

Use a fresh output directory on a native graphics host. The paired runs
change only live terrain frustum culling for camera and shadow submissions.
`--no-terrain-culling` preserves mesh residency, far terrain selection and
GPU face culling. Verify `render_settings.terrain_culling` in each manifest.
The time-lapse records the native verdict separately from the offline checks.
Run the critique for both captures even if a verdict flags a defect.

```bash
client=build/release/bin/luminumbra_client_app
out=$(mktemp -d)
common=(--no-audio --no-ui --auto-create-world --auto-enter-world --world-preset default)
for mode in normal uncull; do
  extra=()
  if [ "$mode" = uncull ]; then extra=(--no-terrain-culling); fi
  "$client" --hidden-window "${common[@]}" "${extra[@]}" --save-root "$out/$mode-saves" \
    --timelapse-frames 97 --timelapse-tod dusk --timelapse-daystep 0.0104166667 \
    --timelapse-ticks 60 --timelapse-weather clear --timelapse-dir "$out/$mode" \
    --verdict-out "$out/$mode-verdict.json"
  python3 -B tools/timelapse_critique.py analyze "$out/$mode" --strict \
    --verdict "$out/$mode-verdict.json" --json "$out/$mode.json"
done
python3 -B tools/frame_defects.py compare "$out/normal.json" "$out/uncull.json"
```

The comparison reports the separate black screen-edge wedge. Inspect
`dusk_fog_wedge` and `canopy_shadow` in the per-frame JSON for fog and shade.
The `--timelapse-weather` option accepts only `clear`. For stills, use the
matrix's dry and snow scenes and derive two identical fog views at dusk.
Check that the ground view includes canopy shade and the elevated view
shows lit fog. Adjust the camera in both fog recipes together if needed.

```bash
python3 -B tools/rendering/acceptance/scene_matrix.py --out "$out/scenes"
python3 -B - "$out/scenes" <<'PY'
import json
import sys
from pathlib import Path

root = Path(sys.argv[1])
config = json.loads((root / "elevated.clear.scene.json").read_text(encoding="utf-8"))
config.update(time_of_day=0.25, weather={"type": "fog", "intensity": 0.8})
for mode in ("normal", "uncull"):
    config["screenshot"] = str(root / f"fog.{mode}.ppm")
    (root / f"fog.{mode}.scene.json").write_text(json.dumps(config), encoding="utf-8")
PY
for scene in fog.normal fog.uncull ground.clear elevated.clear ground.snow; do
  base="$out/scenes/$scene"
  extra=()
  if [ "$scene" = fog.uncull ]; then extra=(--no-terrain-culling); fi
  "$client" --hidden-window "${common[@]}" "${extra[@]}" --save-root "$out/$scene-saves" --scene-config "$base.scene.json"
  python3 -B tools/visual_critique.py scene "$base.ppm" --config "$base.scene.json" \
    --strict --json "$base.critique.json"
done
```

### E2: temporal metrics and qualification

Implemented offline measurements and qualification machinery: `tools/gates/check-temporal-capture.py
MANIFEST [--rois PATH]` validates the E1c version-1 plan/order contract and every
per-frame bundle payload size/hash before comparison, using D1/D2 descriptor,
ID/AOV and ROI readers. It prints one sorted-key JSON document; invalid input and qualified threshold
misses or unavailable results return nonzero. All shipped ROIs remain advisory,
with coverage/reasons, units, actual tick cadence and at most eight events per
metric (forty per sequence). Synthetic fixtures alone exercise qualification;
no production qualification evidence or thresholds are supplied. Native evidence
producers remain pending. There is no all-features or production threshold claim.

Reader-only optional evidence lives in each hashed A4 capture manifest's
`temporal` object, separate from the unchanged E1c sequence format. Version `1`
accepts `classes` mapping every capture-local draw ID string to `static`, `animal`,
`rain`, `wind_foliage`, `lightning`, `cloud_shadow_edge`, `motion`, `disocclusion`
or `weather`. Cross-frame joins use chunk, mesh path/provenance, producer pass
and shader variant; capture-local IDs never enter the key. LOD and ownership
are transition attributes. Duplicate producer keys, missing/unknown attribution
and empty masks contribute unsupported coverage, never a pass. Identity has
producer resolution: a moved producer uses its previous mean where pixel
correspondence is unavailable; the unmasked spatial companion retains movement.
No vertex/texel correspondence or LOD-defect diagnosis is inferred.

The optional schema-4 `lighting` PFM uses `linear_rgb_float32`; schemas 1–3 retain
their existing channel grammar. Albedo deltas are explicitly labeled when
lighting is absent. Recorded finite nonnegative
`exposure`, `smooth_exposure`, `smooth_luminance` and `solar_luminance` values
are bounded to float32 range. Flicker subtracts the recorded smooth exposed
luminance from each persistent producer's exposed mean. It requires a complete
120-frame steady hold with ordered hold indices, known `steady_light: true`,
at least thirty usable samples per included producer and persistent static
coverage totaling at least sixty-four pixels and one percent of the ROI.
Continuity requires three positive-interval dawn/dusk samples, linear lighting,
exposure, expected solar luminance, `phase: dawn|dusk` and boolean `labels` for
`horizon_crossing`, `cascade_change`, `cloud` and `strike`. Other classifications
are separate masks with observed coverage and separate adjacent-delta values.
Pops retain before/after stable attribution and residuals against the recorded
smooth lighting trend, including expected-motion/weather classifications.

Seams reuse D2 seam/boundary ROIs, `expected_mask` and albedo `reference` planes.
`seams` maps ROI names to a stable world `id`, a `mask_version` and
`openings_excluded: true`; both identity strings must be nonempty leaves. The
versioned mask must already exclude authored openings. Persistence counts
nonzero masked reference residuals, affected area and elapsed simulation ticks;
a clean, missing or changed seam resets the consecutive count. Unknown or empty
expected masks are ineligible. These are measurements, without a qualified
noise threshold. Histograms have 256 bins with conservative percentile upper
bounds and exact overflow maxima. Work is linear in frames, pixels and bounded
ROIs: two packed frames plus 256 MiB reserved for metadata/accumulators must fit
512 MiB; producer/ROI combinations are capped at 1,024 and each steady window at
65,536 producer samples, with at most 1,024 active tracks across all windows.
Per-frame JSON totals at most one MiB. The E1d input/frame/payload ceilings also
apply. Registered
stdlib-only fixtures cover all five positive/defective sequences, eligibility,
identity reordering, invalid inputs, bounds and deterministic advisory output.

Reuse D1's validated bundle/ID/AOV reader and D2's ROI/mask reader and montage
labels. No independent permissive parser or inferred draw identity. Validate
frame order, tick spacing, fixed camera/projection, dimensions, attachment roles
and hashes before comparing. Across frames, join stable chunk/asset/producer/LOD
keys, not numeric capture-local draw IDs. Occlusion or missing attribution is
explicit unsupported coverage. Analyze linear lighting/contribution channels
where available; final color deltas are labelled post/exposure-dependent.

| Metric | Measurement and false-positive control | Initial status |
| --- | --- | --- |
| Frame-to-frame delta maps | Absolute linear RGB/luminance and depth/material/ownership changes for adjacent samples; report mean, p95/p99 and changed area per ROI, with actual delta ticks. Separate moving animals, rain, wind foliage and lightning masks; retain an unmasked companion map. | Advisory; qualify separately by cadence/span/backend/ROI, not one threshold for all time gaps. |
| Flicker | In steady-lighting 120-frame windows, luminance residual after removing the recorded smooth lighting/exposure trend; count alternating-sign differences and peak-to-peak/p95 amplitude on persistent surfaces. Require at least 30 usable samples, at least 64 valid pixels covering 1% of the ROI and known steady light. Moving subjects, strikes and cloud-shadow edges are classified and reported separately. | Advisory; not eligible outside a steady window or when coverage is insufficient. |
| Pops | Sudden local residual/changed area between adjacent frames, associated with depth, LOD, foliage/impostor or ownership transitions using stable producer keys. Report magnitude, area and before/after attribution. Distinguish expected motion/disocclusion/weather from unexplained jumps; a raw color jump alone cannot identify an LOD defect. | Advisory; qualify using labelled known-good transitions and injected one-frame switches. |
| Dusk/dawn lighting continuity | Track static terrain/sky ROI linear light and exposure, first differences normalized by tick interval and second differences; label horizon crossings, cascade changes and cloud/strike contributions. Compare against smooth expected solar progression, not a zero-change threshold. | Advisory; qualified only with valid lighting channels and repeated dusk/dawn fixtures. |
| Seam persistence | Reuse D2 pinned seam/boundary bands and D1 ownership/depth validity. Count consecutive affected samples, elapsed sim ticks and affected area; join the same world seam across frames. Exclude authored openings via versioned masks; unknown or empty expected seam masks refuse eligibility. | Advisory; qualify static persistent defects and transient streaming cases separately. |

Each result records `advisory`, `qualified` or `ineligible`, coverage/reason,
units, span/cadence, masks, threshold/baseline version, actual values and the
worst frame indices/ticks. Qualification requires repeated identical-input runs,
known-good and deliberately defective sequences, backend/cadence-specific bounds
and owner review, as in D2; only a separately qualified threshold may affect a
visual gate. Missing inputs never become a zero score or pass. Structural and
presence refusals remain hard failures even while visual metrics are advisory.
Emit the top 8 events per metric with deterministic tie order (score, then frame
index, then ROI); labelled worst-frame montages show before/current/after,
delta/mask, site/camera, tick/TOD/weather, metric/status and draw/asset probes.
Cap ROIs at 64 and metric events at 40 per sequence; reuse bounded rolling
accumulators and fixed 256-bin histograms, not retained full-resolution maps for
every frame. Store only the current maps and selected worst-event payloads within
the E1 output budget.

Temporal baselines are optional `temporal_baselines` lists on the existing D2
ROI objects selected by `--rois`; the shipped `diagnostic-rois.json` is unchanged.
The shared reader keeps its D2 default of 32 ROIs/metrics and permits 64 for
explicit temporal callers. At most 320 baseline entries fit within the same
one-MiB configuration bound. Each entry has `metric` (one of the five metric
names), leaf `baseline_version`, `threshold_version` and `backend`, sorted unique
`cadence_subticks` (actual adjacent intervals in sixtieths of a tick), exact
`span: [plan_span, start_tick, end_tick]` and inclusive nonnegative `thresholds`.
A matching backend must be recorded consistently in every capture's `temporal`
object; absent backend evidence cannot qualify. Entries match only their own ROI,
metric, backend, cadence and span; duplicate contexts and malformed entries refuse.
Bounds apply to every emitted sample's score: maximum static RGB delta, flicker
peak-to-peak residual, pop residual, absolute lighting second-derivative residual,
or consecutive affected seam samples, respectively. Rolling score extrema retain
threshold misses even when an event leaves the global top eight.

An entry without `qualification` stays advisory. Qualification evidence has exactly
`repeated_runs`, `known_good`, `defective` and `review`. Two to sixteen repeated
runs have distinct leaf `run` identifiers and identical `input_sha256` and
`result_sha256` pairs. One to sixteen fixtures of each kind carry distinct input
hashes, result hashes and finite nonnegative `score` values; good scores must fit
the bounds and defective scores must miss them. All hashes are lowercase SHA-256
hex strings. Review has a nonempty leaf `owner`, `decision: approved` and the exact
baseline/threshold versions. Unknown, incomplete, rejected or contradictory
evidence refuses before measurement; structural validation does not authenticate
provenance or replace owner review. Synthetic fixture records are not production
qualification. Results retain `status: advisory|qualified|ineligible` and separate
`qualification` and `outcome` fields. A qualified unavailable result fails, including
missing expected samples after earlier usable samples; it never becomes zero or
pass. The top-level report is `fail` if any qualified result fails or is unavailable.

Run `python3 -I -B tools/gates/build-visual-sweep-montages.py --temporal MANIFEST
--rois CONFIG --output worst.svg` for a stdlib-only SVG through the existing montage
builder. Up to forty slots show selected before/current/after raw-channel sampled
thumbnails, raw adjacent delta and the static attribution mask, with ROI, metric,
qualification/status/outcome, thresholds, site, camera matrix digest, tick/subtick,
TOD/weather and sampled draw/asset/pass probes. Missing neighbors and ineligible
results have explicit unavailable labels; unknown site/TOD/weather stays unknown.
All retained events take priority over unavailable-only rows; the header reports
shown/total slots. Each thumbnail is at most 9x9 sampled pixels, not a full-resolution
map or visual approval. Flicker retains the actual residual extremum and its
neighbors, rather than the final hold frame. Two packed frames remain the full
resolution limit; the 256-MiB accumulator reservation includes bounded numeric summaries/indices
for at most 1,024 active tracks and previews for only forty selected events.
Flicker rereads at most twenty-four selected neighbor bundles through the same
descriptor/hash reader after releasing packed maps; producer tracks retain no
image payloads. Output is exclusively
created only after sequence validation. Existing D2 SVG and optional PNG behavior
is unchanged. Registered `TemporalCapturePython` and `TemporalMontagesPython`
regressions cover synthetic qualification, one-frame defects, evidence refusal,
determinism, tie order, bounds and labelled failure slots.

### E3: all-features profile and non-vacuous evidence

Implemented profile foundation: `--capture-feature-profile=all_features` selects
the complete 31-entry catalog; absent selection or `none` preserves ordinary
launch behavior. Both launch parsers reject missing, empty, unknown and repeated
selections before save-root creation. `CaptureFeatureProfile::Resolve` accepts the
runtime configuration, resolved systems/graphics and an explicit mode adapter
snapshot. It also accepts a nonempty explicit feature subset without the all-features
selection, refusing unknown/duplicate names and conflicting selections. The eight
mode labels cover time-lapse, frame-scan, world sweep, general scenario, time-of-day,
weather and both headless legs. Every unimplemented adapter defaults to unsupported,
with unknown effective state represented as null. No shipping adapter is implemented
or certified by this foundation.

The shared `CaptureFeaturePolicy` boundary now consumes a resolved snapshot.
Only a supported snapshot requesting and enabling every catalog feature may remove
legacy capture suppression. GL-free policy regressions cover the eight mode labels,
ordinary-play producer-setting equivalence (ambient animals, weather, particles and
cave flourishes), every missing/disabled adapter, missing identities, incomplete
subsets, UI composition and the deterministic-fixture guard. These are synthetic
adapter snapshots, not runtime adapter or rendered-presence certification.

The app routes ambient wildlife and cave automation through that boundary; scenario
weather/cloud/precipitation and TOD comparison pins, plus scene weather/particle pins,
use its legacy-pin decision. Camera, time-of-day, season and moon selections remain
explicit capture inputs. `--no-ui` and pre-existing UI availability remain restrictive;
developer-widget suppression and the ecology nameplate exception remain unchanged.
The particle-emitter determinism scenario retains its fixture policy even with a
supported snapshot. Fixed tick spacing and deterministic descriptor generation are
not feature-off switches and are unchanged. Both hidden-window scan and scene legs
use the same app boundary; hidden-window visibility itself changes no feature setting.

Shipping mode adapters and resolved identities remain unavailable, so the CLI still
retains legacy feature behavior even with `all_features` selected. In particular,
this slice does not deliver the time-lapse all-features requirement or certify the
synchronous world sweep. Completing those adapters and native entry-point validation
is a follow-up; no all-features capture success is claimed here.

The resolver records requested/effective settings, forced/suppressed/unavailable
reasons, per-feature and aggregate capability, and resolved asset/config identities
or explicit unavailable reasons. Missing identities prevent aggregate support;
requested disabled settings are refused. It applies actual weather-hydrology,
weather-event and live-bridge gates, resolved grass disablement, scenario ambient
animal suppression, consumed isolation render masks and sky backdrop replacement.
Code inspection distinguishes tuning switches from producer gates: disabling
creature-spawn tuning still uses the compiled herd count, and plant-growth,
ecology, tree-wind and moonlight tuning flags do not prove producer disablement.
Terrain isolation suppresses cave/structure geometry and static vegetation;
skinned isolation suppresses ambient animals and the creature spawning, AI and
animation consumers. Foliage and plant wind require both terrain/static-plant and
foliage/grass consumers; omitting either layer explicitly refuses requested support,
including when a producer adapter is unavailable. Water/rivers, particles and
lightning follow their corresponding render masks. The separate procedural-plant
(including plant growth) and waterfall-sheet stages, weather overlays and lighting
do not consume isolation layer bits. The aerial fog consumer has no separate catalog
entry; reserved sky and far-field bits do not gate draws. Other final producer
settings, assets and scenario pins require adapter observations in later slices.
Explicit final forced/suppressed adapter observations take precedence over baseline
producer controls, so later policy can report transient producer overrides without
changing saved preferences. Final enabled settings cannot restore draws omitted by
the resolved isolation masks or sky backdrop; explicit suppression reasons survive.

The immutable result serializes schema `luminumbra.capture_capabilities.v1` in fixed
catalog/key order, including every unrequested or unsupported row. `WriteManifest`
writes to a caller-owned stream and checks write/flush failure, including stream
exceptions; filesystem publication and app admission remain later work. Metadata
is bounded to 256 UTF-8 bytes per field, isolation inputs to 1024/256 bytes and
feature requests to the catalog size with 64-byte names; invalid metadata/enums
are refused before stream output. Presence is always `not_evaluated`, never inferred
from settings. Resolution mutates no settings and adds no tick/frame work.

The remaining end-to-end contract is planned below.

A new explicit `all_features` capture profile will resolve a versioned feature
manifest at admission. It requires animals/creatures (spawning, AI, animation),
foliage/plant growth/wind, weather and precipitation, clouds and cloud shadows,
lightning, water/river/waterfall rendering and hydrology, particles, cave geometry
and flourishes, structures, and sky/moon/stars. Record requested/effective flags,
resolved assets/config hashes, mode capability and refusal reason for every entry.
No capture-mode shortcut, UI suppression, determinism option, isolation layer or
fallback may silently disable a producer. Resolve once at setup and verify final
producer state after every scenario/scene pin; no per-frame environment reads.
Use transient capture settings without saving user preferences or changing
ordinary specialized-gate baselines.

| Required feature | Per-capture presence evidence, bound to frame/tick and ROI |
| --- | --- |
| Animals/creatures | Spawned/live/ticked counts, planner/animation progress and stable entity trajectories plus visible skinned/creature contributor pixels. Labels/marker-only ecology images cannot prove shipping animal rendering. |
| Foliage | Submitted instances/draws and visible foliage pixels, asset/LOD/impostor transitions, live plant stage/tick and wind state. |
| Weather/precipitation | Actual sim and final render state, emitter/live drop counts and visible rain/snow contribution in the declared weather interval; zero at declared clear endpoints. |
| Clouds/cloud shadows | Cloud draws/coverage and visible cloud pixels, shadow-enabled state and nonzero measured shadow contribution over a declared ground ROI. |
| Lightning | Scheduled and consumed strike IDs/ticks, visible bolt/flash pixels and labelled before/strike/after frames. A strike count or active flag alone is insufficient. |
| Water/rivers/waterfalls | Water-surface draws/indices and visible water pixels; resolved river/waterfall site identity, actual river surface and waterfall draws/pixels, flow/level observations and spray evidence separately. Generic water cannot stand in for all three. |
| Particles | Emitter categories, alive/submitted counts and visible contribution, distinguishing ambient, precipitation and waterfall spray. An allocated pool is not presence. |
| Caves/flourishes; structures | Site/mesh/draw identity and visible geometry in registered ROIs; expected cave/crystal lighting contributions and structure pixels, not merely world-generation flags. |
| Sky/moon/stars | Sky draw and contributor coverage; visible lunar disk and star contribution during declared night/view windows, zero star contribution in daylight. |

Record counters and visible contributions per frame, plus aggregate presence over
the named capture sequence and its declared phase windows. All producers stay
enabled throughout; physical absence in a clear/day frame is recorded explicitly
as expected zero. Every required feature must have positive evidence in its
predeclared presence window somewhere in that capture. Zero where required,
unknown counters, offscreen-only spawns or an empty ROI refuse the capture as
non-vacuous coverage failure. A still cannot claim all-features success unless
its required evidence is visible in that still; incompatible day/night or
interior/exterior requirements need explicitly registered companion sequences in
the site audit set. Companion coverage is reported separately and cannot turn a
failed individual capture into a pass. The three spans remain required for every
registered fixed camera; do not silently drop a cave or sky camera.

Capability reporting has `supported`, `unsupported` and `refused` plus reasons;
presence has counts/coverage and expected windows, not a boolean derived from the
requested flag. A mode unable to enable any required feature emits `unsupported`
and cannot earn the all-features result. Preflight capability/refusal occurs
before world/output creation; runtime zero-presence publishes failed evidence
without a completion marker. The report preserves unsupported rows even when all
other features pass. Unsupported diagnostics/contributor planes also preclude
presence qualification until instrumented; final-color guesses do not suffice.

Current blockers and required work are explicit: scenario wildlife suppression
needs a profile-aware spawn path with real rigs/AI; the synchronous world sweep
needs the E1 tick driver rather than still-cell reuse; frame-scan/headless stills
need a sequence adapter and night/weather windows; time-of-day/weather smokes need
continuous tick schedules including dawn and return-to-clear; cave automation
needs bounded explicit flourish initialization; upward sweep foliage clearing now
refuses an all-features still matrix before output. The GL-free sweep protocol
carries one transport across samples; shipping temporal transport must preserve
particle continuity. Live-weather/cloud,
lightning and transient precipitation must share one final tick-indexed state,
with real producer evidence for forward water/particles/sky (A/B coverage gaps).
A missing asset/system is unsupported, never an automatic fallback to markers.
Until these adapters and evidence producers land, no current mode is certified as
an all-features temporal audit. Add support in bounded slices below, keeping the
same capability/presence semantics across every sibling path and platform.

Forward evidence foundation: a capture adapter can supply a fresh
`DiagnosticForwardPresence` to `GBufferDiagnosticCapture`, alongside its distinct
forward target. Settings are explicit optional producer observations; unknown
state remains unsupported. The collector binds one frame/tick and a full-frame
ROI. It records submitted draws, visible draws and contributor samples separately
for water surfaces, waterfall sheets, the shared particle batch and
all five foliage submission paths. Enabled zero-draw features are absent;
submitted draws with zero surviving samples are labelled occluded (including
offscreen or shader-discarded submissions), and any surviving sample proves
presence. Disabled settings with submitted draws refuse evidence.
Capture splits each original waterfall slot into its two six-vertex subranges:
the sheet retains the slot key and the pool adds `/pool`. Pool IDs remain in the
draw table and plane but cannot satisfy sheet presence. Production keeps the
original twelve-vertex submission; capture submits each triangle exactly once.

Each attached forward stage is sampled before later stages can replace its IDs.
Samples are last-contributor identities at that boundary, a lower bound on blended
layers rather than final-colour coverage. A screen pixel can contribute once per
stage; preserved earlier IDs are not counted again. Every nonzero sample joins
the exact draw/mesh/LOD/ownership/pass tuple to the capture-local draw table.
Malformed IDs, mismatched frame/tick/extent, incomplete planes, missing contributor
storage or shader variants, readback failure and aborted captures invalidate
evidence. Ordinary rendering and captures without this optional collector perform
no new reads. Existing attachment/program limits remain unchanged.

River and waterfall spray have separate unsupported rows and reasons. A generic
water chunk has no resolved river-site identity; the original particle batch mixes
ambient, precipitation and spray without an emitter-specific shader contributor.
Waterfall geometry cannot satisfy either row, and final colour is never used.
No shader bytes change. Submission joins use constant work and storage bounded to
65,536 draws (under 2 MiB); each capture has at most 64 sampled stages, each with
two traversals of at most 16,777,216 pixels and at most 256 MiB readback staging.
Readback restores the pixel-pack buffer and all eight pixel-pack settings.

The GL-free join cases and hidden-GL shipping-fragment fixtures cover present,
absent, fully occluded, partially occluded, disabled and pool-only states. Source contracts
cover original submission and stage readback wiring. Native execution and runtime
adapter/publication integration remain pending. This stack's profile adapter does
not yet construct a collector. This foundation makes no all-features or production
qualification claim; river-site, emitter-category and sequence-window evidence
remain additional work.

## Ordered delivery

Each row is one reviewable change of at most ten files. Paths below are explicit;
`rendering/` means `src/luminumbra_client/rendering/`, `scenarios/` means
`src/luminumbra_client/core/scenarios/`. New files are proposed. Repeated matrix
and generated-document edits are local inventory updates. Coordinate shared-file
edits when parallel branches join. No new required CI checks are part of any row.

| Order | Files (count) | Dependency and ownership |
| --- | --- | --- |
| A1: independent readback codecs | `docs/development/visual-diagnostics.md`; `rendering/DiagnosticCapture.h`; `rendering/DiagnosticCapture.cpp`; `test/rendering/diagnostic_capture_test.cpp`; `test/CMakeLists.txt`; `tools/ci/acceptance/rows/` (6) | This change. Avoids every owned file. Full capture integration cannot bypass owned draw producers. |
| A2: ID targets and draw registry | `rendering/DiagnosticTargets.h`; `rendering/DiagnosticTargets.cpp`; `rendering/DiagnosticDrawTable.h`; `rendering/DiagnosticDrawTable.cpp`; `test/rendering/diagnostic_targets_test.cpp`; `test/rendering/diagnostic_draw_table_test.cpp`; `test/CMakeLists.txt`; `src/luminumbra_client/sources.cmake`; `tools/ci/acceptance/rows/` (9) | After A1. Lazy integer attachment lifecycle, bounded registry and GL-state restoration; avoids owned files. |
| A3: exact deferred attribution | `rendering/passes/GBufferPass.cpp`; `rendering/GBufferTargets.cpp`; `rendering/GBufferTargets.h`; `res/shaders/g_buffer.frag`; `res/shaders/foliage.frag`; `rendering/FarLodSystem.cpp`; `test/rendering/diagnostic_attribution_test.cpp`; `test/CMakeLists.txt`; `config/public-asset-inventory.json`; `docs/development/visual-diagnostics.md` (10) | After A2; coordinate owned files with minimal local hunks. Opt-in MRT shader variants mirror actual alpha/depth/LOD ownership; no approximate geometry replay. |
| A4: scenario bundles and probes | `rendering/DiagnosticCapture.h`; `rendering/DiagnosticCapture.cpp`; `rendering/RenderPipeline.h`; `rendering/RenderPipeline.cpp`; `src/luminumbra_client/core/ScenarioRunnerCapture.cpp`; `src/luminumbra_client/core/RuntimeScenarioConfig.cpp`; `test/rendering/diagnostic_bundle_test.cpp`; `test/CMakeLists.txt`; `tools/ci/acceptance/rows/` (9) | After A3. Shared readback/transaction adapter and once-only opt-in; coordinate owned scenario file. Extend capture_manifest_test for the GL-free adapter; use the client source manifest updated with the codecs in A2. |
| B1: ID views and inspector | `rendering/passes/DebugViewPass.h`; `rendering/passes/DebugViewPass.cpp`; `res/shaders/debug_view.frag`; `src/luminumbra_client/debug/widgets/RenderControlWidgets.cpp`; `src/luminumbra_client/app/RegisterDeveloperWidgets.cpp`; `rendering/RenderPipeline.cpp`; `test/rendering/diagnostic_inspector_test.cpp`; `test/CMakeLists.txt`; `src/luminumbra_client/main_client.cpp`; `docs/development/visual-diagnostics.md` (10) | After A4. Named CLI/panel ID/LOD/chunk/ownership and mesh-path snapshots, single-pixel inspector; avoids listed owned files. |
| B2: shader contribution views | `rendering/passes/DebugViewPass.h`; `rendering/passes/DebugViewPass.cpp`; `rendering/passes/LightingPass.h`; `rendering/passes/LightingPass.cpp`; `res/shaders/debug_view.frag`; `res/shaders/lighting_pass.frag`; `test/rendering/diagnostic_contributions_test.cpp`; `test/rendering/diagnostic_inspector_test.cpp`; `test/CMakeLists.txt`; `docs/development/visual-diagnostics.md` (10) | Implemented after B1. Live deferred contribution and material views, opt-in variants and overlay state; existing G-buffer material channels reused unchanged. Fog and forward/sky/shadow planes remain separately labelled unsupported. Surface mip/density, normalized triplanar weights and raw finite sentinels use opt-in G-buffer variants; cascade/footprint and wireframe replay views are implemented. Mode 37 adds opt-in depth-OFF additive overdraw counts, fixed saturation bands and a live selected count; authored/impostor/forward/sky remain unavailable. Native execution remains pending. |
| C1: every-PR shader compile and link completion | `tools/ci/compile_shaders.py`; `tools/ci/test_compile_shaders.py`; `test/rendering/render_smoke_test.cpp`; `docs/development/visual-diagnostics.md` (4) | Implemented in the existing unconditional fast-job step. Compile every stage permutation, then link the native program registry and compute inventory using the same prepared sources. Refuse missing pass-layout pairs or unlinked stage/define permutations; registered interface-mismatch, matching-pair and missing-program regressions cover linking. |
| C2: llvmpipe scenes | `tools/gates/shader-scenes.py`; `tools/gates/test_shader_scenes.py`; `test/rendering/shader_scenes/scenes.json`; `test/rendering/shader_scenes/references/`; `test/rendering/shader_scene_render_test.cpp`; `test/CMakeLists.txt`; `tools/ci/validate_assets.py`; `config/public-asset-inventory.json`; `docs/development/visual-diagnostics.md` | Implemented on the existing reference/metric/regeneration path and path gate: seven references include normal decode, both depth conventions and post edge, plus integer-exact production compute SSBO readback. Post clamp and compute binding source mutations failed surfaceless llvmpipe checks and were restored byte-exactly. Native scene execution remains pending; dusk is diagnostic only. The post/compute extension changes seven files including one reference and its asset inventory; no workflow or required-check changes. |
| D1: bundle/ID/AOV validity checks | `tools/gates/check-diagnostic-capture.py`; `tools/gates/test_diagnostic_capture.py`; `tools/ci/ci_paths.py`; `test/CMakeLists.txt`; `tools/gates/diff-render-health.ps1`; `docs/development/visual-diagnostics.md`; `tools/ci/acceptance/rows/` (7) | After A4; parallel with B/C. Registered Python reader tests cover little endian, dimensions, partial payloads, unknown versions and nonfinite values. Avoids owned files. |
| D2: image metrics and synthetic qualification | `tools/gates/check-diagnostic-capture.py`; `tools/gates/test_diagnostic_capture.py`; `tools/gates/baselines/diagnostic-rois.json`; `tools/gates/build-visual-sweep-montages.py`; `tools/gates/test_diagnostic_checks.py`; `tools/ci/ci_paths.py`; `test/CMakeLists.txt`; `docs/development/visual-diagnostics.md`; `tools/ci/acceptance/rows/` (9) | After D1 and relevant C2 fixtures/B2 channels. Implemented masked holes, seam/reference and boundary residuals, cards, bands, wedges, weather/detail and composition checks with isolated synthetic defects and labeled worst-pixel montages. All shipped thresholds remain advisory/unqualified; production enforcement needs separate repeated-capture evidence. Acceptance-row state is unchanged. Avoids owned files. |
| E1a: exact-tick plan and admission | `rendering/TemporalAudit.h`; `rendering/TemporalAudit.cpp`; `src/luminumbra_client/core/RuntimeScenarioConfig.h`; `src/luminumbra_client/core/RuntimeScenarioConfig.cpp`; `src/luminumbra_client/sources.cmake`; `test/rendering/temporal_audit_test.cpp`; `test/CMakeLists.txt`; `docs/development/visual-diagnostics.md`; `tools/ci/acceptance/rows/` (9) | After A4, D1. Register GL-free tick/cadence/overflow/refusal regressions in capture_manifest_test. Coordinate configuration ownership; admission alone cannot advertise runtime support. |
| E1b: deterministic weather input | `src/luminumbra_common/systems/WeatherSystem.h`; `src/luminumbra_common/systems/WeatherSystem.cpp`; `src/luminumbra_common/world/GameSession.cpp`; `rendering/TemporalAudit.cpp`; `test/rendering/temporal_weather_test.cpp`; `test/CMakeLists.txt`; `src/luminumbra_client/core/ScenarioRunnerDrive.cpp`; `docs/development/visual-diagnostics.md`; `tools/ci/acceptance/rows/` (9) | After E1a. Coordinate simulation owners: register fixed-tick weather/hydrology/strike and identity/replay tests before enabling script support. Exercise normal live bridge; any format migration is a prerequisite separate slice with both readers/writers, not hidden in this count. |
| E1c: site sequence driver | `src/luminumbra_client/main_client.cpp`; `src/luminumbra_client/core/ScenarioRunnerCapture.cpp`; `src/luminumbra_client/core/ScenarioRunnerImpl.h`; `rendering/TemporalAudit.cpp`; `test/rendering/temporal_sequence_test.cpp`; `test/CMakeLists.txt`; `tools/gates/validate-engine-frontier.ps1`; `docs/development/visual-diagnostics.md`; `tools/ci/acceptance/rows/` (9) | After E1b, A4, D1. GL-free protocol and optional version-1 completion-manifest transport implemented with registered sequence/readiness/phase/creature-tick and file-publication regressions. The manifest transport slice changes `rendering/TemporalAudit.h/.cpp`, `test/rendering/temporal_sequence_test.cpp`, `src/luminumbra_common/sources.cmake` (link the unchanged SHA-256 implementation) and this document (5). Fixed spawn/full-frame startup admission, canonical fixed-tick simulation/physics, existing weather-schedule installation, A4 file acknowledgements and the opt-in TimeOfDaySweep frontier leg are wired. The runtime slice changes `main_client.cpp`, `RuntimeScenarioConfig.h/.cpp`, `ScenarioRunnerDrive.cpp`, `ScenarioRunnerCapture.cpp`, `test/rendering/temporal_audit_test.cpp`, the existing frontier script, this document and `tools/ci/acceptance/rows/` (9). A4 unsupported-contributor refusal remains; native fixed-site capture is native-pending. No all-features claim before E3. |
| E1d: manifest-aware assembly | `tools/timelapse.py`; `tools/gates/test_temporal_assembly.py`; `tools/ci/ci_paths.py`; `test/CMakeLists.txt`; `docs/visual-regression.md`; `docs/development/visual-diagnostics.md`; `tools/ci/acceptance/rows/` (7) | Implemented offline after E1c and D1: explicit `--manifest PATH` / `build(..., manifest=PATH)` locator for any filename inside or outside the frame directory, file-identity exclusion, complete/version/plan-order/hash admission, bounded payload and decoded-image work, staged encoder publication and unchanged default legacy pipeline without discovery. Invalid explicit locators refuse without fallback. Stdlib-only locator/identity/manifest/order/hash/partial-input/encoder-failure/budget/legacy-parity regressions are registered in PYTHON_TESTS and CTest; the existing generic workflow invokes the registry. Native sequence capture, metric qualification and all-features qualification remain pending. |
| E2a: temporal measurements | `tools/gates/check-temporal-capture.py`; `tools/gates/test_temporal_capture.py`; `tools/gates/check-diagnostic-capture.py`; `tools/ci/ci_paths.py`; `test/CMakeLists.txt`; `docs/development/visual-diagnostics.md`; `tools/ci/acceptance/rows/` (7) | Implemented offline after E1d, D1, D2: all five advisory measurements reuse verified D1/D2 readers and the E1c plan/order contract. Registered stdlib-only fixtures cover positive/defective sequences, unknown metadata, empty masks, sample/coverage/steady-window eligibility, stable identity under pixel/ID reordering, invalid input and deterministic bounded reports. Qualification and native evidence remain pending. Avoids owned rendering files. |
| E2b: qualification and worst events | `tools/gates/check-temporal-capture.py`; `tools/gates/test_temporal_capture.py`; `tools/gates/check-diagnostic-capture.py`; `tools/gates/build-visual-sweep-montages.py`; `tools/gates/test_temporal_montages.py`; `tools/ci/ci_paths.py`; `test/CMakeLists.txt`; `docs/development/visual-diagnostics.md`; `tools/ci/acceptance/rows/` (9) | Implemented offline qualification machinery and labelled worst-event SVGs after E2a. Registered synthetic qualification-status, repeated-run, injected-defect, tie/cap and labelled failure-slot tests in PYTHON_TESTS/CTest. The shared ROI reader extends limits only for temporal callers; shipped baselines remain unchanged and advisory. Native evidence and production threshold qualification remain pending. |
| E3a: profile and capability manifest | `rendering/CaptureFeatureProfile.h`; `rendering/CaptureFeatureProfile.cpp`; `src/luminumbra_client/sources.cmake`; `src/luminumbra_client/core/RuntimeScenarioConfig.h`; `src/luminumbra_client/core/RuntimeScenarioConfig.cpp`; `test/rendering/capture_feature_profile_test.cpp`; `test/CMakeLists.txt`; `docs/development/visual-diagnostics.md`; `tools/ci/acceptance/rows/` (9) | Profile foundation implemented with registered GL-free profile/capability/unknown-feature/incompatible-option tests. Every unimplemented adapter defaults to unsupported. Shipping adapter admission remains pending. |
| E3b: shared app and scenario policy | `src/luminumbra_client/main_client.cpp`; `src/luminumbra_client/app/ClientAppContext.h`; `src/luminumbra_client/app/CaveFlourishes.cpp`; `rendering/CaptureFeatureProfile.h`; `src/luminumbra_client/core/ScenarioRunnerCapture.cpp`; `rendering/CaptureFeatureProfile.cpp`; `test/rendering/capture_feature_policy_test.cpp`; `test/CMakeLists.txt`; `docs/development/visual-diagnostics.md`; `docs/visual-regression.md` (10) | Shared policy boundary implemented after E3a and E1c; registered synthetic ordinary-play equivalence, mode-label, admission, no-ui and determinism regressions. Only complete supported snapshots can remove suppression. Shipping adapters and native entry-point validation remain pending; no runtime all-features claim. |
| Sweep profile adapter | `src/luminumbra_client/main_client.cpp`; `src/luminumbra_client/core/RuntimeScenarioConfig.h`; `src/luminumbra_client/core/RuntimeScenarioConfig.cpp`; `src/luminumbra_client/core/ScenarioRunnerDrive.cpp`; `src/luminumbra_client/core/ScenarioRunnerImpl.h`; `src/luminumbra_client/core/ScenarioRunnerCapture.cpp`; `rendering/TemporalSweep.h`; `test/rendering/temporal_sweep_test.cpp`; `test/rendering/test_frame_attribution_wiring.py`; `docs/development/visual-diagnostics.md`; `tools/ci/acceptance/rows/` (11) | The fixed-camera sweep transport runs through the admitted `temporal_audit` runtime and its single sequence. It advances normal session/creature/weather ticks with physics and streaming/water dependencies, retains particle state and applies exact calendar/presentation controls. Runtime admission checks the resolved clock/calendar; weather uses the existing identity-bearing schedule before world creation. Completed RGB/diagnostic bundles are file-acknowledged before `sequence.json` publication. Failed steps/output cannot publish completion. The original still matrix, pins, order and all-features refusal remain unchanged. Registered `TemporalSweepRuntime.*` and `TemporalSweep.*` regressions cover continuity, admission and failures; native execution remains pending. No all-features presence claim. |
| E3d: forward feature evidence | `rendering/DiagnosticContributions.h`; `rendering/GBufferTargets.h`; `rendering/GBufferTargets.cpp`; `rendering/passes/WaterfallPass.cpp`; `test/rendering/capture_forward_presence_test.cpp`; `test/CMakeLists.txt`; `docs/development/visual-diagnostics.md`; `tools/ci/acceptance/rows/` (8) | Partial foundation using the existing shared contributor scope: separate counters and stage-boundary joins, with registered GL-free and hidden-GL fixtures; native execution pending. River-site and spray-category contributors remain unsupported. Runtime profile adapters and publication remain separate; no all-features or production qualification. |
| E3e: geometry and atmosphere evidence | `rendering/DiagnosticContributions.h`; `rendering/DiagnosticContributions.cpp`; `rendering/passes/GBufferPass.cpp`; `rendering/passes/SkyboxPass.cpp`; `rendering/passes/LightingPass.cpp`; `rendering/RenderPipeline.cpp`; `test/rendering/capture_scene_presence_test.cpp`; `test/CMakeLists.txt`; `docs/development/visual-diagnostics.md`; `docs/visual-regression.md` (10) | After E3d. Coordinate owned passes. Register creature/cave/structure/sky/moon/star/cloud-shadow/bolt visibility fixtures, including absent/offscreen cases; shader variants and public asset inventory changes are prerequisite bounded slices under B2, not implicit extra files. |
| E3f: non-vacuous acceptance report | `rendering/CaptureFeatureProfile.cpp`; `rendering/TemporalAudit.cpp`; `tools/gates/check-temporal-capture.py`; `tools/gates/test_temporal_capture.py`; `test/rendering/capture_feature_profile_test.cpp`; `test/CMakeLists.txt`; `tools/gates/validate-engine-frontier.ps1`; `docs/development/visual-diagnostics.md`; `tools/ci/acceptance/rows/` (9) | After E3c–E3e and E2b. Extend registered suites and existing frontier consumers: zero/unknown/unsupported presence, wrong-frame evidence and failed publication cannot pass; full site/span success requires all expected windows. Qualification/visual approval remain distinct. |

Start A, B interface design, C and D fixture design together; GPU attribution is the
critical dependency for trustworthy production pixel claims. Forward/transparency
producer coverage and additional shader references proceed as subsequent bounded
changes using the same formats, with coverage gaps visible until implemented.

E rows include local inventory updates in their stated counts. Every new Python
suite enters `tools/ci/ci_paths.py` PYTHON_TESTS and CTest in its introducing row;
CI's existing standalone-contract registry invocation supplies workflow coverage.
New native sources enter the appropriate existing target/source list and CTest;
new capture actions, if needed beyond the listed frontier consumers, require a
separate at-most-ten-file slice including workflow invocation and path filters.
Do not report a registered native fixture as executed until its native lane runs.
