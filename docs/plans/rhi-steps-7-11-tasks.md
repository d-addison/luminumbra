# RHI steps 7, 8, 10 and 11 implementation plan {#rhi-steps-7-11-tasks}

All tasks are **planned, Part of #93**. Hand one batch to one Opus agent. The
[backend specification](@ref rendering-backend-proposal) governs behavior.
Keep GL 4.5 core as the shipping default. The owner has signed off on steps
12–16. Preserve the technical prerequisites, including the [step 12 review](@ref rhi-711-ready).
No task here changes a save, network format, authoritative rule, tick or
replay identity. **Every row has revision bump = no**, including the plant,
water, replay and shader cache rows. A shader layout revision is private to
the renderer.

Start with [batch dispatch](@ref rhi-711-batches) and
[proof for each change](@ref rhi-711-proof). The work lists cover
[scene draws](@ref rhi-711-step7), [far rendering and diagnostics](@ref rhi-711-step8),
[GL boundary completion](@ref rhi-711-step10), [shader tooling](@ref rhi-711-tools),
[disk families](@ref rhi-711-families) and [embedded programs](@ref rhi-711-embedded).

## Entry points and landing order {#rhi-711-entry}

- **Now** on `int/rhi-steps1-3` (steps 1–4, inspected at `9bece8aea4`)
  start T1 and T2 independently. Stage the offline tool build, inventory,
  negative fixtures, schema, cache and isolated ABI tests T1–T6 alongside
  steps 7–10 as their inputs arrive. Use a tooling stack with its own tests.
  No production program conversion, mandatory dual gate or step 11 sign-off
  in that stack yet. The literal table says **11 needs 3 and 10** and the
  following prose puts even inventory after 10. The early work is preparation
  under the owner's parallelism instruction. Stack for integration after 10
  if the landing order is enforced per PR. Reconcile the final inventory
  against the merged sources in T7. F01 onward require T7.
- **D** means the integrated `int/rhi-steps1-3` plus `origin/feat/rhi-step5-draws`
  (`3daf5839fc`) and `origin/feat/rhi-step6-n1` through `origin/feat/rhi-step6-n5`
  (`e8d27a30de`, `23a6fd348d`, `3d1b5957ae`, `80db0a99bd`, `15d820c40b`).
  Step 7 starts on D. Do not pick one side of `GraphicsDevice.h`, `gl/GraphicsDevice.cpp`,
  `gl/Program.cpp`, `RenderPipeline.cpp`, the manifests or the fixtures.
- **U** means step 9 over step 5, `origin/feat/rhi-step9-n1` through
  `origin/feat/rhi-step9-n7` (`11a185c9d6` through `0423781862`) or the
  equivalent `origin/feat/rhi-step9-ui` (`432c0bc9e1`). Integrate the stack
  **once**. Preview image, ImGui, menu, draw, canvas, renderer and detector
  changes must all be present. It can proceed with 7 and 8. Step 10 waits
  for **all** of 8 and U.
- **G7** means every 7 task landed. **G8** means every 8 task landed.
  **G10** means 10Z passed on G8 + U. These joins require no extra PRs.
  Dependencies below are transitive. Within a batch land listed tasks in
  order as individually reviewable, tested diffs. Each split at a slash in
  the [dispatch table](@ref rhi-711-batches) is a new stacked PR.

D exposes `Rhi::current_device().graphics()`. Extend `CommandEncoder` and
`GlDevice`. Keep `Draw`, sparse `SampledTexture::binding`, `DrawState`,
`ParameterWriter`, `BindingExit`, `Blit`, `present`, `copy_depth` and
`copy_color`. Step 5 has **16** fragment slots. Use `draw_inputs` and the
creation helpers in `rhi/DrawResources.h`. Keep `prepare_compute`,
`ComputeLayout`, `ComputeDispatch`, `StorageImage`, `StorageBuffer`,
`NextUse` and `dispatch` from step 6. U adds `draw_ui(UiDraw)`,
`Ui::Canvas`, `PreviewImage` and `ImGuiBackend`. A window is explicit.
A stale offscreen handle cannot select it. The headless `rhi/Device.h`
pilot does not own this encoder.

## Active lanes and exact intersections {#rhi-711-overlap}

Inspected `git log origin/devel..origin/<branch>` and per-commit names
and hunks, with `origin/devel` at `693f7e611f`. Stacked history includes
ancestors. Count a change once. Use the following merge order for contested
files. Recheck the same ranges at handoff. If a lane has moved, agree on
one file owner and use its reconciled parent for the capture. Do not drop
the newer behavior to meet an old count.

| Lane under `origin/` | Direct intersection and handoff |
| --- | --- |
| `feat/ground-cover-2248-n1` … `-n3` | n1 adds `GroundCover.{h,cpp}` and changes the client and test manifests. n2 `c12a67c86e` edits `FoliageGroundWork.h`, `passes/FoliagePass.{h,cpp}` (ground sampling, scatter set, CPU records, GPU upload and archetype count), `res/shaders/foliage.vert`, `res/shaders/grass_scatter.comp`, `test/rendering/shader_scene_render_test.cpp` and `test/rendering/shader_scenes/scenes.json`. n3 `a6d9e7fb04` also touches `main_client.cpp` and `world/WorldgenPreview.cpp`. Reconcile n2 with 6-n5 first. Carry `archetype_count()` into `scatter_constants` and keep the uploaded frozen settings. 7F and F26/F27 use that result. |
| `feat/canopy-2249-n1` … `-n3` | Includes the ground-cover stack. n1 adds `Canopy.{h,cpp}` and shares both manifests. n2 `c90f6fbeea` edits `ImpostorBake.{h,cpp}` (`TreeBakeMaterials`, `RenderAtlas`, `BakeCanopyAtlas`), `RenderPipeline.{h,cpp}` (`startup`, `set_canopy`, `canopy_source`), `passes/GBufferPass.{h,cpp}` (caster classification, `prepare_shadow_casters`, `bind_canopy`, `tree_level`, static batches and wind), `res/shaders/tree_impostor.{vert,frag}`, `test/rendering/shader_scenes/scenes.json` and `test/rendering/test_frame_attribution_wiring.py`. n3 `0b2af8540a` adds `test/rendering/canopy_render_test.cpp` and shares `test/CMakeLists.txt`. Defer 7I and 7G1–4. `ShadowPass.cpp` itself is clear. |
| `fix/waterfall-sites-1522` | `be69f5e964` through `def2994134` touch `passes/ParticlePass.{h,cpp}` (live spray factors and spawn), `passes/WaterfallPass.{h,cpp}` (heights, liveness, adoption and submission), `SceneSurvey.{h,cpp}`, `WaterfallDetect.cpp` and `WaterfallWater.h`. Shared `test/CMakeLists.txt` and `test/rendering/` files are `WaterfallSiteSheetGl_test.cpp`, `WaterfallSurvey_test.cpp`, `diagnostic_attribution_test.cpp`, `test_upload_budget_wiring.py`, `waterfall_adoption_test.cpp` and `waterfall_visual_test.cpp`. Defer 7P, 7W and survey work. No `WaterPass` edit. |
| `fix/water-cursor-authority-533`, `fix/waterfall-world-replacement-20261016` | Authority and checkpoint work only in the former. Empty range in the latter. Neither blocks water draws. |
| `feat/plant-v2-629` and `feat/plant-v2-n1` … `-n7` | Persistence, allocation and fixtures, including `test/rendering/far_lod_persistence_test.cpp` and shared `test/CMakeLists.txt`. No `PlantProcgenPass`, shader or far draw edit. Keep their revisions out of the renderer. |
| `feat/foliage*` | No matching remote ref in this snapshot. Foliage conflicts are in ground cover and its canopy descendants. |

The uncontested group finishes before **any** contested pass, including
the portions of G-buffer that share only a file. Reserve the relevant
ground-cover, canopy and waterfall stacks above as landing dependencies for
their late rows while active. A withdrawn stack needs no substitute change.
Earlier `RenderPipeline` edits stay in the listed functions, away from
canopy startup. The UI lane retains `ui/`, `debug/` and RmlUi documents.
No changes to world generation, presets or game content are planned.

## Handoff and proof for every task {#rhi-711-proof}

Paths use `C = src/luminumbra_client`, `R = C/rendering`, `P = R/passes`,
`H = R/rhi`, `G = H/gl`, `T = test/rendering`, `K = tools/ci` and
`S = res/shaders`. Bare rendering filenames are under R. `X.*` in the
task tables means exactly `X.h` and `X.cpp`. `+X` creates `H/X.h` and
`G/X.cpp`. Reuse the pair when named again. `RP` means `RenderPipeline.*`.
The tables specify existing entry points to extend and proposed new test
names. The following file rules are part of **each** row.

- Every 7, 8 and 10 row inherits **Part of #93**, the revision rule above,
  and a new `T/rhi_<id>_test.cpp` (lowercase ID, for example
  `T/rhi_7m_test.cpp`). Register the named `RhiMigration.<case>` test in
  `pass_context_test`, or `render_smoke_test` for QA and full-pipeline
  fixtures. Use the separate static preview test where specified. `c` adds
  or edits `C/sources.cmake`, `t` edits `test/CMakeLists.txt`, `p` edits
  `tools/static_preview/CMakeLists.txt`, `–` means no CMake. These flags
  identify CMake work and shared-file hazards. For **any** CMake flag,
  prepare the branch-specific strict selection deferral under
  `K/strict_ratchet_deferrals/` at ship. Check each changed TU with
  `python3 -B tools/ci/strict_ratchet.py --tu <file>`. No baseline growth.
- For every removal edit `K/raw_gl_baseline.txt`. Run
  `python3 -B tools/ci/check_raw_gl.py --report --base-ref <integrated-parent>`
  before and after, plus `RawGlCallBudget` and `RawGlCallBudgetFixtures`.
  Freeze the **measured** lower count with that pass. Prove a restored
  external call fails and a stale high ceiling also fails. Count headers,
  conditional paths and `AttributedGl`. No renamed calls, hidden function
  pointers, new exclusions or upward resets. A pure fixture or seam may
  hold the count. A converted pass must lower it. Preserve the submission
  counters inside G. Update existing source detectors where a check follows
  code into G. `A` means `T/test_frame_attribution_wiring.py`, `B` means
  `T/test_upload_budget_wiring.py`. Keep their negative cases.
- Add the same active fixture to the immediate parent first, selecting
  the existing pass through its public host. Run it on that code, then
  against the candidate on the same Xvfb `-noreset` server with
  `LIBGL_ALWAYS_SOFTWARE=1`, verified llvmpipe and identical compiler,
  flags, Mesa, assets, camera, seed, tick, extent, exposure, warm-up,
  history and feature switches. Keep a direct fixture adapter for old
  signatures in the reference build only. Require nonempty work counts,
  effect-on versus off differences and the stated red mutation. Retain
  failing and passing evidence with identities. A skipped, inactive or
  approximate match fails.
- Run `ShaderSceneSoftwareGl` with `LUMINUMBRA_SHADER_SCENES=ON`. Export
  native attachment bytes before encoding, dimensions, format, layer, mip,
  stride, renderer, draw/dispatch counts, exit state and errors. Compare
  each plane byte for byte, including float/depth, integer IDs, command
  bytes and any recorded staging ranges. Compare resize, internal scale,
  legacy/ladder, known/external entry and replay modes where applicable.
  Capture frame/pass order, markers, counts and joins. Keep
  `RenderMeasurementGpuQueries`, `FrameAttributionWiringPython` and
  `UploadBudgetWiringPython` green. Exercise unavailable/late results,
  with no duration thresholds. Keep server smoke, record, replay and
  replay-of-parent hashes equal.
- Retain native hardware **correctness and visual** captures for the changed
  path with device/driver, inputs, labels, expected and actual outcomes.
  Include scene, menu/HUD and presentation on the integrated path. Client
  evidence is collected by authorized execution lanes only, always with
  `--hidden-window --no-audio`. No client launch in this planning lane.
  Native timing, profiling and comparative performance runs move to v0.8.0.
  Use the host build-slot gate for every build, CTest and test binary,
  `--parallel 2` at most. Shard work without changing timeouts. At ship
  run changed-line formatting, the existing CI gates and
  `python3 -B tools/ci/validate_public_tree.py --root .`.

**Count check.** The local 1–4 census is 3,329 in 51 files. The individual
branch ceilings are 3,008 (5), 3,176 (6-n5) and 2,611 (9-ui already includes
5). The branches predate moving a `glGetString` site into `G/Timestamps.cpp`.
Using the local tree and the nonoverlapping removals 321, 153 and 398 gives
a **projection** of 2,457 after D + U. Allocate 1,007 in step 7 files plus
29 in RP for terrain indirect submission, 855 in step 8 files plus 52 in RP
for parity capture, and 514 in step 10 including the remaining 210 in RP.
This reconciles to zero. Keep a delta ledger for lane changes and for U
landing later. Charge each site on the diff that removes it. On a D-only
start, expect 2,855 before 7, 1,819 after 7 and 912 after 8. With U already
integrated those checkpoints become 2,457, 1,421 and 514. Never paste this forecast over a measured baseline.

## Step 7 draw migration {#rhi-711-step7}

The number in parentheses is the starting site budget of the named file
or group. Remove all of it by the last row for that file. Keep existing
CPU selection, ordering and budgets in the pass. Let G validate handles,
format, bounds, strides, draw count, inherited state and hazards **before**
mutating GL. Resolve once per generation. Consume spans synchronously
without per-draw allocations. Keep loose setters until the shader rollout.

### Uncontested draws {#rhi-711-clean}

| ID and title | Needs | Files and change | New case, red → green | Size, CMake, hazards |
| --- | --- | --- | --- | --- |
| 7M Mesh and scene encoder (37) | D | `Mesh.*`, `H/GraphicsDevice.h`, `G/GraphicsDevice.cpp`, `+SceneDraw`, `G/Resources.h`, `G/ResourceTable.h`. Extend `MeshLoader::Adopt`, `CreateFromArrays` and `Mesh::~Mesh` with move-only geometry and buffer ownership. Add `CommandEncoder::draw_scene` to `GlDevice` with array, indexed, instanced and indirect ranges, typed raster state, targets and `ParameterWriter`. Keep temporary read-only legacy fields for unconverted users. Add `T/rhi_migration_capture.h`, `T/compare_rhi_migration.py` and `T/test_compare_rhi_migration.py`. | `MeshStrideAndRetirement`. Corrupt normalized weights, submit an overrun or stale/foreign handle, drop a plane and flip a byte in the comparison fixture → reject invalid inputs before state changes and match indexed color/depth for 32-byte LMSH, 40-byte LMS2 and generated geometry. One release on failed adoption. | L ctp. Shared device with D/U, static library closure and mesh users. |
| 7C Terrain pool (65) | 7M | `P/ChunkGeometryPool.*`, `+TerrainPool`, `T/TerrainCullingTestPeer.h`, B. Move `Block` mappings, `add_block`, `update`, `fence_reuse`, `complete_for_reuse`, `free`, `reclaim`, `recycle` and `release_block` behind typed storage. Preserve allocation indices, generation, free lists and quarantine. | `PoolFenceNoReuse`. Force a missing/busy fence, failed second mapping and stale allocation → no overwrite, partial publication or leaked object. Recycle only after completion. Match two-block bytes and rendered indices before and after reuse. | L ct. B, shared terrain handles. |
| 7D Terrain indirect (29 in RP) | 7C | RP, `TerrainSubmit.h`, `H/TerrainPool.h`, `G/TerrainPool.cpp`, A, B. Move `MdiFrameBuffers`, `destroy_mdi_buffers`, `ensure_mdi_capacity`, `SubmitDiagnosticTerrainBucket` and `draw_chunks_mdi` submission to the adapter. Keep bucket order, command/origin ring, debug isolation, replay and single-draw fallback. | `BucketBaseAndOrigin`. Treat first index as bytes, zero a base instance or reuse a busy frame → fixture diverges. Match separate and multi-draw nonzero first index, base vertex and base instance, command/origin bytes, clipped MRTs, depth, per-bucket counts and retirement. | L t. RP only in this wave, A/B and shadow users. |
| 7S Cascades and tint (61 + 7) | 7D | `P/ShadowPass.*`, `ShadowMap.h`, `P/PassDepthState.h`, `+RasterState`, `+ShadowDraw`, `P/PassUniformLocations.h`, `T/pass_context_test.cpp`, A. Move `QueryExternal` and `Restore`, `init_shadow_map`, `set_resolution`, `clear_tint` and `execute`. Cache typed parameters by program generation. Keep the existing caster callback until 7G3. | `CascadeDepthTintRestore`. Use camera depth for a shadow or clear an unscheduled layer → fail. Match each cascade, stale-depth discard, clear 1/LESS, multiplicative tint, leaf cutout, cull, clip and color-mask restoration for known and external callers. | L ctp. Static preview needs raster state. Coordinate the caller values with 7A and RP. No canopy files. |
| 7A Authored static (84) | 7S | `P/StaticDrawPass.*`, `+StaticDraw`, `T/static_preview_render_test.cpp`, B. Convert `MeshObject`, `TextureObject`, `GlState`, `StaticDrawPass::Impl` and `Render`. Keep versioning, selection, material fallback and external entry in both hosts. | `StaticAlphaAndIsolation`. Swap a normal layer or draw an isolated prop → detect changed coverage. Match indexed opaque, cutout and double-sided MRTs, IDs and depth in the scene and `StaticPreviewRender`. | M ctp. Independent `luminumbra_render_static` links the production files. |
| 7N Procedural plants (31) | 7M | `P/PlantProcgenPass.*`, `+PlantDraw`. Move `init_buffers`, `set_plants`, `execute` and `destroy_buffers`. Keep capacity reuse and the inherited four-target draw. | `PlantReplaceAndOcclude`. Leave old elements after shrinking or reverse the depth test → wrong coverage. Match growing, shrinking, empty and repopulated meshes, two-sided branches behind and in front of terrain, colors, depth and IDs. | M ct. RP owns stage setup until 10R. No plant persistence edits. |
| 7L Scent decals (24) | 7M | `P/GroundDecalPass.*`, `+DecalDraw`. Move `init_buffers`, `update_scent`, `execute` and `destroy_buffers`. Use RG16F upload, three samples and generated triangle. Keep scale, origin and inactive mirror semantics. | `DecalAlbedoOnly`. Swap channels, tint sky or write depth → fail. Match resized and disabled mirrors, additive source-alpha tint on albedo only, terrain edges, IDs and unchanged position, normal and depth. | S ct. Coordinate the albedo-only target and restoration with 10R. |
| 7O Glass accumulation and resolve (68) | 7M | `P/GlassOitPass.*`, `P/GlassRevealTarget.h`, `+GlassDraw`, `T/glass_reveal_target_test.cpp`. Convert `GlassRevealDonorMismatch`, `create_targets`, `execute_accum`, `execute_resolve` and `destroy_targets` in separate tested diffs. Keep a private retry for an incomplete borrowed reveal target. | `GlassRevealAndResolve`. Use one blend for both outputs or delete a donor → fail. Match RGBA accumulation and R16F reveal (clear zero/one, additive/multiplicative), opaque occlusion, read-only shared depth, resolved alpha, resize, replay refusal and surviving donor. | L ct. Shared lighting depth and transient target plan. |
| 7H Water and caustics (100) | 7M | `P/WaterPass.*`, `WaterVisibility.h`, `+WaterDraw`, `+ReadPixels`, `T/diagnostic_attribution_test.cpp`. Move fallback creation/destruction and `generate_caustics`, then `execute` and `capture_visibility`. Introduce typed region/format, explicit window/attachment selection and scoped pack state for reuse in 8. | `WaterSnapshotVisibility`. Sample the writable destination, enable depth writes or retain a prior mask → reject alias or fail comparison. Match fallback and real caustics, opaque snapshot, refraction, reversed-depth occlusion, alpha, RGBA8 visibility and empty/isolated water, including a prebound pack buffer. | L ct. Readback owner until 8R. Water mesh upload stays with 10M. |

7M's comparator accepts a required case and plane list, verifies one
completed XML test and compares its properties and sidecar bytes. Include
negative tests for truncation, extra or duplicate data, skips, renderer
mismatch and changed shape with equal byte count. Follow
`T/compare_rhi_draws.py` without changing its `RhiFullscreen`, `RhiDraw` or
U inventories. Use `T/pass_context_test.cpp` as the reference for context,
occlusion and the existing known/external entry tests. Avoid a shared
mutable list of new tests by passing the expected labels from each fixture.

### Passes reserved for active lanes {#rhi-711-late}

**Clear** means 7D, 7A, 7N, 7L, 7O and 7H with their predecessors.
**Cover**, **Canopy** and **Falls** denote the three reconciled stacks
in the [intersection table](@ref rhi-711-overlap).

| ID and title | Needs | Files and change | New case, red → green | Size, CMake, hazards |
| --- | --- | --- | --- | --- |
| 7P Particle billboards (61) | Clear + Falls | `P/ParticlePass.*`, `+ParticleDraw`, A. Move `init_buffers`, `destroy_buffers`, `CallerState::QueryExternal` and `execute`. Keep `set_waterfall_live_factors` and `spawn_from_emitter` unchanged. | `ParticleModesAndDepth`. Use additive blending for rain or advance the instance base → fail. Match live four-corner instanced strips, spray on/off, sorted alpha and additive pixels, GEQUAL ties, occlusion, unchanged depth and caller restoration. | M ct. Falls and A. |
| 7W Waterfall sheets (50) | 7P + Falls | `P/WaterfallPass.*`, `+WaterfallDraw`, `T/WaterfallSiteSheetGl_test.cpp`, `T/waterfall_adoption_test.cpp`, B. Migrate `adopt_next`, `update_sheet_heights` (formerly `update_sheet_tops`), `execute` and `destroy_geometry`. Cover the aliased `submit_arrays` path as well as direct submissions. | `SheetRangesAndSpray`. Reuse stale heights or draw a dry site → fail. Match per-site updated vertex ranges, pool/sheet visibility, spray counts, polygon offset reset, blend, occlusion, diagnostics and interrupted adoption. | M ct. Falls owns site policy and survey fixtures. |
| 7F Foliage draw and feedback (123 after 6) | Clear + Cover | `P/FoliagePass.*`, `+FoliageDraw`, `G/Compute.h`, `T/foliage_invalidation_test.cpp`, A. Convert `cache_draw_uniforms`, buffer lifecycle, `execute`, `begin_qualification` and `capture_vertices`. Consume `m_blade_ssbo` and `m_count_ssbo` handles with the 6-n5 vertex/indirect and copy transitions. Keep CPU instancing and count/prefix/emit. | `BladeOrderAndFeedback`. Break a transition, command offset or feedback varying → reject or diverge. Match CPU and GPU paths against their own parents, indirect count, capped record order, actual captured vertices, alpha/depth, occlusion by nearer reversed-depth geometry and tagged async counts after reload. Unsupported feedback leaves normal rendering live. | L ct. Cover, 6-n5 and A. Preserve `RhiCompute.FoliagePrefixCommandAndBladeOrder`. |
| 7I Impostor atlas (140) | Clear + Canopy | `ImpostorBake.*`, `+AtlasBake`, `T/canopy_render_test.cpp`. Move `BakeGlState`, `CompileBakeProgram`, `RenderAtlas`, `BakeTreeImpostorAtlas`, `BakeTreeImpostorAtlasToTextures` and `BakeCanopyAtlas` device work. Keep grid selection and PPM writing on CPU. | `AtlasMrtAndLifetime`. Exchange normal and albedo or free the returned texture → fail. Match every octahedral tile, silhouette, normal, depth, readback orientation, empty cell, failed bake unwind and retained atlas on a later draw. | L ct. Canopy owns materials and RP startup. Preserve embedded sources for F37. |
| 7G1 G-buffer targets and terrain | Clear + Canopy | `P/GBufferPass.*`, `GBuffer.h`, `GBufferTargets.*`, `+GBufferDraw`, `RenderContext.h`. Migrate `CreateGBufferTargets`, `DestroyGBufferTargets`, `init_gbuffer`, `execute`, `geometry_pass_chunks` and `CallerState::QueryExternal`. Leave diagnostic attachment operations to 8D. | `GbufferLadderDepth`. Clear to 1 or redirect a missing target to the window → fail. Match five/six MRTs, camera clear 0/GREATER, overlapping chunks, empty sky, cull restore, legacy and ladder depth at two scales. | L ctp. Canopy, 7D, RP and static preview. |
| 7G2 Skinned geometry | 7G1 | `P/GBufferPass.*`, `H/GBufferDraw.h`, `G/GBufferDraw.cpp`, `T/synthetic_mesh_fixture.*`. Move `init_skinned_mesh`, `geometry_pass_skinned_meshes` and `destroy_skinned_mesh`. Preserve palette slot 0, integer joint attributes, normalized weights and exact joint count. | `SkinPaletteAndBounds`. Shorten the palette or normalize joints → refuse or fail. Match two animated bones, off-centre rotated bounds, albedo and normal layers, motion, depth and ID planes. | M t. Same G-buffer files as 7G1. |
| 7G3 Static batches and casters | 7G2 + 7I | `P/GBufferPass.*`, `GBufferInstanceData.h`, `H/GBufferDraw.h`, `G/GBufferDraw.cpp`, `T/canopy_render_test.cpp`, A. Convert `init_instanced_static_mesh`, `geometry_pass_static_meshes`, `draw_shadow_casters`, `ResolveUniformLocations` and teardown. Include matrix/tint streams, canopy wind and the impostor quad. | `InstanceTintLodAndCaster`. Shift a base instance, lose wind or reuse a retired atlas → fail. Match batch bytes, material and leaf cutout, mesh/atlas switch, zero-ID unsupported impostor, wind, depth and actual caster layers. | L t. Last edits to the shared canopy batch logic. |
| 7G4 Retire compatibility names | 7G3 + 7W + 7F | `Mesh.*`, `P/ChunkGeometryPool.*`, `P/GBufferPass.*`, `ImpostorBake.*`, RP, `RenderInputs.h`, `G/Resources.h`, A, B. Remove temporary mesh and pool aliases from `Mesh`, `Block`, `cached_mesh` and `draw_chunks_mdi`. Transfer atlas retirement in `startup` and `cleanup_gpu_resources`, including any new canopy deletion sites. | `SceneGenerationAfterSwap`. Replay an old mesh after registry rebuild → reject before submission. Match a populated mixed frame after world swap and resize. Zero sites in step 7 files, including all 156 original `GBufferPass.cpp` sites across 7G1–4. | M t. Sole RP writer. This cleanup may hold the count when all sites already moved. |

## Step 8 far rendering and inspection {#rhi-711-step8}

Keep `FarVolumeGpuDriver` usable by the existing CPU fakes. Move its GL
implementation, leaving selection, residency, handoff, budgets, snapshot
format and ownership policy unchanged. Diagnostic requests may perform the
existing explicit reads. Do not introduce a normal-frame wait.

| ID and title | Needs | Files and change | New case, red → green | Size, CMake, hazards |
| --- | --- | --- | --- | --- |
| 8U Far upload | G7 | `FarVolumeGlBackend.*`, `FarVolumeGpuBackend.*`, `FarLodSystem.*`, `+FarUpload`, `T/FarVolumeGpuBackend_test.cpp`, `T/FarVolumeUpload_test.cpp`. Move `FarVolumeGlDriver::CreatePool`, `AcquirePooledTile`, `ReleasePooledTile` and standalone buffer/attribute operations into G. Convert `integrate_completed_builds` and `release_region` terrain and water. | `FarUploadOwnership`. Fail index upload or change the owner context after allocation → reject without publishing a stale slot. Match 12-byte tile records, water and terrain bytes, legacy/pooled rendered output, fallback, rollback, binding restoration and exact release counts. | L ct. CPU test target must remain GL-free. Shares driver with 8F. |
| 8F Far draws (141 + 47 + 39 across 8U/F) | 8U | Finish moving `FarVolumeGlBackend.*` to G, add `H/FarDraw.h` and `G/FarDraw.cpp`, edit `FarLodSystem.*`, `P/FarWorldPassUniforms.*`, RP, `T/FarWorldWaterGl_test.cpp`, A. Replace `startup`'s direct driver construction by a private factory. Move `draw_gbuffer`, `BindLiveOwnership`, `BindFarDrawRecordPass`, `DrawOwnedFarDrawRecords`, `DrawOwnedPooledTileRecord` and fallback draws. Keep `CacheLocations`, `Prepare` and `Reset` generation-aware via typed parameters. | `FarRecordLadderSeams`. Offset record index or leave ownership bound → fail. Match legacy, off and ladder color, depth, material, water, clip/offset restoration, arrivals, negative origins, live-cell exclusion and handoff seams. Compare 112-byte records, attribute 8, storage 4/5/6/7 and no-base-instance fallback. | L ct. RP, A, `FarWorldOwnership_test.cpp` regression suite. |
| 8J Frozen replay (208) | 8F | Move `FarWorldReplayGl.cpp` to `G/FarWorldReplay.cpp`, replace `FarWorldReplayGl.h` with `H/Replay.h`. Edit `FarWorldReplay.h`, RP, `T/FarWorldReplay_test.cpp`, `T/pass_context_test.cpp`. Make `render_far_world_off_pair` obtain `ReplayStateAccess` from the adapter. Keep `RunFarWorldReplay`, `ReplayRollback` and `CheckFarReplay`. Move `GlAccess::Save`, `PreserveObject` and `Restore` with first-write journaling. | `ReplayUnwindAndNextFrame`. Throw after touching a VAO, FBO and program or omit restore of one indexed range → fail. Match frozen output, all bindings, uniform values, object state and next live frame after success, refusal and unwind. No extra exposure, history, query, evidence or upload advancement. | L ct. RP only after 8F. G must preserve the journal on later block writes. |
| 8R Readback and survey (8 + 4) | G7, 7H | `FrameScan.cpp`, `SceneSurvey.cpp`, `H/ReadPixels.h`, `G/ReadPixels.cpp`, `T/WaterfallSurvey_test.cpp`. Extend region reads to textures, depth, integer, float, layers, mips, row layout and bounded destinations. Use in `ScanFrame` and `RunSceneSurvey`. | `ScaledReadbackPacking`. Use output extent for the smaller G-buffer or retain a pack skip → fail. Match odd-width back RGB, material/normal planes, survey classification and PPM orientation. Reject overflow, stale handles and unavailable storage with sentinel bytes intact. | M t. Falls survey, 7H and later QA consumers. |
| 8D Diagnostic targets and IDs (31 + 46) | 8R | `DiagnosticTargets.h`, `GBufferTargets.*`, `+DiagnosticTargets`, `G/DrawResources.cpp`, `T/diagnostic_attribution_test.cpp`, A. Convert `ensure`, `texture_bound`, `image_bound`, `GBufferDiagnosticCapture::variant`, `write`, `write_current`, `clear_current_identity`, `attach_target`, `detach_target` and `sample_forward_presence`. Preserve `GBufferDiagnosticAttachment` RAII and `attach_forward`. | `IdentityAttachmentRollback`. Force a bound donor, insufficient draw buffers or failed forward attach → no forged success. Match integer ID plane, explicit zero IDs, forward presence, draw-buffer restoration and failed replacement cleanup on resize. | L ctp. G-buffer targets link separately in static preview. |
| 8B Diagnostic bundle (25) | 8D | `DiagnosticReadback.h`, `H/DiagnosticTargets.h`, `G/DiagnosticTargets.cpp`, `T/diagnostic_bundle_test.cpp`. Adapt `DiagnosticGlSource::read_aov`, `read_ids` and `DiagnosticFrameCapture::Admitted` and `finish`. Keep `DiagnosticReadbackBudget` and destination reservation. | `BundleShortPlane`. Inject a short ID plane or fail the last AOV → no partial publication. Match all raw channels, extents, unsupported flags, table joins and restored pack/read state. Disabled capture allocates nothing. | M t. Bundle tests also run without a GL context. |
| 8V Debug view and surface replay | 8D + 8J | `P/DebugViewPass.*`, `+DebugView`, `T/diagnostic_contributions_test.cpp`, A. Migrate `SurfaceState`, `SurfaceFrame`, `replay_depth_policy`, `surface_variant`, `init_buffers`, `execute`, `bind_sources` and teardown. Keep inactive controls cheap and depth read-only on surface replay. | `DebugSurfaceAndViews`. Bind albedo to the wrong slot or use strict GREATER for a tie → fail. Match full-screen triangle, raw and contribution planes, mode/legend, missing-source hatch and ladder replay with no depth modification. | L ct. A, shared inspector implementation. |
| 8I Retained inspector (187 across 8V/I) | 8V + 8B | `P/DebugViewPass.*`, `H/DebugView.h`, `G/DebugView.cpp`, `T/diagnostic_inspector_test.cpp`. Move `InspectorStorageBinding`, `prepare_inspector_storage`, `read_inspector_pixel`, `finish_frame`, `retain_images` and `inspect_snapshot`. Publish typed snapshot/zoom views compatible with U's `G/InspectorImage.cpp`. | `InspectorSnapshotAndZoom`. Read before the storage barrier or reuse a stale selection → fail. Match one `InspectorPixel`, metadata, `pixel_json` join, retained color/depth, 9×9 zoom, edge clamping and invalidation after resize. No whole-plane read for a pixel. | L t. Coordinate the U image bridge with its owner, no widget edits. |
| 8T Terrain coverage (119) | 8J + 8R | `TerrainCoverageCapture.cpp`, `+CoverageCapture`, `G/Compute.h`, `T/TerrainCoverageCaptureGl_test.cpp`. Convert `ReadbackState`, `CaptureTexture`, `HasTextureStorage`, `CaptureFog`, `CaptureUniforms`, `terrain_peak_diagnostics` and `capture_terrain_coverage`. Consume the 6-n4 froxel handle with storage-to-copy visibility. | `CoverageLadderAndFog`. Drop a volume slice, invert alpha or corrupt a read selector → fail. Match ladder/legacy coverage, owners, float/byte planes, shadow layers, fog RGB and transmittance, uniforms and unavailable labels. Respect 16M pixels, 64 layers and the one-plane bound. | L ct. Compute image resolver, future 11 block inspection. |
| 8Q Pipeline parity reads (52) | 8J + 8R | RP, `+ParityTargets`, `T/render_smoke_test.cpp`. Route `capture_frame_parity`, `capture_upscale_seam_parity` and `capture_ssao_parity` through temporary typed targets, explicit reads and scoped cleanup. Preserve existing output schemas. | `ParityTargetUnwind`. Fail the second target or read from the wrong scale → fail. Match RGBA8 planes at full and reduced scale, R-float AO, restoration and zero retained targets on early return. | M ct. Sole RP writer after 8J. |

## Step 10 complete the GL boundary {#rhi-711-step10}

Every entry inherits **G8 + U**. `CommandEncoder::present(Blit)` performs
the final copy. Swapping a window is a separate host operation. Check both
including offscreen and minimized frames. Preserve existing QA algorithms,
presentation ordering, input ownership and all profiler labels.

| ID and title | Needs beyond G8 + U | Files and change | New case, red → green | Size, CMake, hazards |
| --- | --- | --- | --- | --- |
| 10K Atmospheric LUT service (80) | None | `SkyAtmosphereLut.h`, `SkyAtmosphereLut.ipp`, `+Atmosphere`, `G/Compute.cpp`, `T/SkyAtmosphereLutGl_test.cpp`. Port `ensure_skyview_compute_resources`, `build_sky_lut_gpu_init`, `dispatch_sky_view_gpu`, `upload_sky_view_from_gpu`, `submit_deferred_sky_view`, `adopt_deferred_sky_view`, CPU texture updates and `destroy`. Keep the three embedded kernels and publication policy. | `LutGenerationAndPendingCopy`. Lose a fence or return an old sun's result → reject. Match transmittance, multiscatter, sky view, ambient values, CPU fallback, deferred and same-frame capture without extending the existing bound. | L ct. Compute service, F38–40. |
| 10M Pipeline mesh storage | None | RP (`ChunkRenderData`, `WaterRenderData`), `RenderInputs.h`, `+SceneStorage`, B. Migrate `delete_chunk_slot`, `delete_water_slot`, `upload_water_mesh`, `upload_chunk_mesh`, `init_screen_quad` and corresponding `cleanup_gpu_resources` releases. Update `WaterDrawItem` to carry handles. | `UploadRollbackAndQuads`. Fail after vertex allocation or bind the glass quad as the screen quad → fail. Match grow/reuse, water and chunk indices, both layouts' pixels, unload and swap with no stale draw or extra uploads. | L ct. RP, B, consumers in 7H and 7O. |
| 10X Texture and field storage | 10M | RP, `+SceneTextures`, `StaticModelTex.h`, B. Move `make_terrain_fallback_texture`, `init_terrain_textures`, `init_skinned_texture_array`, `load_skinned_texture_set`, `init_static_model_texture_array`, `load_static_model_texture_set`, `init_material_lut`, `update_aether_field`, `update_aether_field_dual` and corresponding cleanup. | `ArraysFallbackAndFields`. Interchange sRGB and linear formats, lose mip regeneration or leave R32F storage for dual channels → fail. Match fallback layers, normal/roughness, LUT, mip bytes, RG32F polarity and lit output through replacement. | L ct. RP and B. |
| 10R Stage setup and tail | 10X + 10K | RP, `RenderContext.h`, `+FrameStages`, A. Convert `startup` clip/depth defaults, `render_frame`, `dispatch_stages`, `execute_stage_shadow`, `execute_stage_plant_procgen`, `finish_gbuffer_stage`, `execute_stage_ground_decals`, `execute_stage_ssao`, `execute_stage_ssao_blur` and `execute_stage_lighting`. Keep existing early exits and markers. | `StageOrderAndTargets`. Clear reversed depth to 1, reorder decals or leave the single albedo draw mask → fail. Match lower-left zero-to-one, full pass trace, skipped stages, four plant outputs, additive decals and subsequent MRTs. | L ct. RP and A. |
| 10E Remaining stages and resize | 10R | RP, `H/FrameStages.h`, `G/FrameStages.cpp`, `G/DrawResources.cpp`, `G/PreviewImage.cpp`, A. Finish `init_halfres_cloud`, `destroy_halfres_cloud`, `on_resize`, `set_offscreen_target`, `clear_offscreen_target`, `get_render_health_snapshot`, `execute_stage_water`, `execute_stage_weather_overlay`, `execute_stage_aerial`, `execute_stage_foliage`, `execute_stage_particles`, `execute_stage_lightning_overlay`, `execute_stage_debug_view` and `execute_stage_final_blit` tails. Remove remaining raw resets. | `FrameExitAndPreviewRedirect`. Redirect a retired preview to the window or lose a viewport reset → reject or fail. Match cloud, composed output, offscreen color, depth and history reset. Error drain only when requested. RP census zero. | M t. RP, U preview and A. |
| 10L Loading (36) | None | `WorldLoadingVisualizer.*`, `+LoadingDraw`. Move `Startup`, dirty instance upload in `UpdateAndRender` and `Shutdown`. Keep `DrawLoadingOverlay` after cube submission. | `LoadingDirtyInstances`. Drop a divisor or leave line width changed → fail. Match indexed instances, depth, colors, alpha, unchanged-frame upload count, empty progress and repeated shutdown. | M ct. Loading host in main. |
| 10A Asset texture (9) | None | `C/core/AssetManager.h`, `+AssetTexture`. Keep decode in `AssetManager::LoadTexture`. Return typed ownership with exact format, repeat, min/mag, mip and failure semantics. Exercise the header directly even if no live loader calls it. | `AssetChannelsAndFailure`. Force bad decode or destroy twice → no published texture, leak or second delete. Match channel order, odd width, all mips and sampled pixels. | S ct. Header-only caller becoming linked code. |
| 10Q QA captures (57 + 14 + 2) | None | `C/core/ScenarioRunnerCapture.cpp`, `C/core/RuntimeScenarioHarness.cpp`, `C/core/scenarios/PerfLeverTiming.cpp`, `H/ReadPixels.h`, `G/ReadPixels.cpp`. Route `WriteIsolationCoverage`, `onPreRenderWorldSweep` and all `capture*` reads (water through creature slice), `SampleBackbufferWaterLuminance`, `SampleCausticsTextureDelta`, `WriteBackbufferPpm` and `runPerfLeverTiming` clear/error paths. | `QaCaptureRegions`. Read front instead of back or misplace the sample rectangle → fail. Match each caller's raw plane, crop, flip, file and refusal on an injected error. No added timing work. | L t. Use `render_smoke_test` with `luminumbra_client_qa`. Defer sweep swap to 10P. |
| 10B App capture and inspection (15 + 3 + 5) | 10Q | `C/app/DebugOverlays.cpp`, `C/app/MenuScreens.cpp`, `C/app/WindowModeControls.cpp`, `+ProgramInspection`, `G/Program.cpp`. Convert `DrawShaderContents` typed enumeration/edits, `WritePixelBufferPpm` and `ReadPhotoCapturePixels`. Preserve U backdrop and disabled UI behavior. | `InspectEditAndPhoto`. Apply an old-generation edit or swap red and blue → reject or fail. Match scalar/vector/bool display and edits, reload, photo and menu PPM dimensions, orientation and pixels. | M ct. U and app host. F rows must keep this seam usable. |
| 10Y Static inspection (34) | 10K + 10B | `static_preview/StaticRenderer.cpp`, `+StaticPreview`, `T/static_preview_render_test.cpp`. Move `GlText`, `StaticRenderer::Impl` context setup, quad, clear and `Render` readback into a private hidden, single-buffer host. Preserve module ownership, sRGB and dither settings. | `StaticPreviewRender.AdapterRoundTrip` in the existing file instead of a new TU. Fail context setup, then render again → no stuck `ActiveFlag`. Require byte-equal RGBA8 and depth32f, software identity and native pinned profile. | M p. Link `luminumbra_render_static` independently, no main client dependencies. |
| 10H Hardware identity (3) | None | `C/core/HardwareInfo.cpp`, `+AdapterIdentity`, `test/client/HardwareInfo_test.cpp`. Move `ConsumeGlErrors` and `ReadIdentity`, adapt `DetectHardwareInfo`. Include G implementation in the separate test source list. | `AdapterIdentityUnavailable`. Inject null strings and a failed query → unavailable with reason. Preserve reported adapter, limits and error consumption on a valid context. | S ct. Standalone hardware test and startup. |
| 10C Main readbacks | 10B + 10E | `C/main_client.cpp`, `H/ReadPixels.h`, `G/ReadPixels.cpp`, `H/ProgramInspection.h`, `G/ProgramInspection.cpp`. Convert `CaptureTimelapseFrame` and `main` capture, texture subregion, uniform and G-buffer pixel probes. Preserve stride, pack restore, capture admission and frame join. | `HostCaptureAfterResize`. Use pre-resize coordinates or the old program → reject. Match RGB, depth/position/normal/albedo probes and reported constants at asymmetric pixels with UI on/off. | M t. Sole main writer after U, 6-n5, cover and app integration. |
| 10P Window and presentation (46 main sites across 10C/P) | 10C + 10H + 10L + 10Y | `C/main_client.cpp`, `C/core/ScenarioRunnerCapture.cpp`, `+WindowHost`, `G/StaticPreview.cpp`, `G/ImGuiBackend.cpp`, A. Factor context hints, creation, make-current, loader, clear, swap interval, both main swaps, sweep swap and teardown into the GL host. Keep GLFW input callbacks in the app. Share context handling with static preview. | `WindowPresentOnce`. Swap twice, present a zero-size framebuffer or swap a preview → fail. Match one swap per presented frame, interval changes, no swap while minimized, restored extent, final scene plus UI and capture before swap. | L ctp. Main, QA, static preview, U. |
| 10F Failure and teardown seam | 10P + 10A | `C/main_client.cpp`, `H/WindowHost.h`, `G/WindowHost.cpp`, `H/Startup.h` and `H/Startup.cpp` (new), `H/ImGuiBackend.h`, `G/ImGuiBackend.cpp`, `T/rhi_backend_test.cpp`. Extract `main` startup and shutdown into a private injectable factory/attempt coordinator. Keep `ParseRhiBackend` behavior and real GL boot. | `FallbackAndTeardown`. Inject unavailable adapter, context/loader, renderer, ImGui platform/renderer and UI failures, failed recovery and second failure → follow the trace below. Prove repeated teardown and successful re-entry, no dangling callback or submission. | L ct. Main and U. Keep tests for the parser independent of graphics. |
| 10V Registry descriptors | 10E + 10Y | `RenderResourceRegistry.*`, `RenderResourceHandles.h`, `G/ResourceStorage.cpp`, `G/Resources.h`, `G/DrawResources.cpp`, `G/PreviewImage.cpp`, `G/Ui.cpp`, `GBufferTargets.cpp`, RP, `T/pass_context_test.cpp`. Replace native fields of `TextureDesc`, `RenderbufferDesc`, `FboAttachment` and `FboDesc` with typed format, sampler and aspect enums. Translate inside G. Update `format_bytes`, `replace_targets` and `allocation_ledger`. | `DescriptorRoundTrip`. Swap sampled depth with a renderbuffer or drop a dependent attachment → reject with old group live. Match dimensions, bytes, history invalidation and sampled color/depth after resize. | L t. U, registry and RP. Stage with overloads until all callers migrate. |
| 10J Context handoff | 10V + 10C | RP, `RenderContext.h`, `RenderInputs.h`, `GBuffer.h`, `FrameBufferObject.h`, `ShadowMap.h`, `P/SsaoData.h`, `H/DrawResources.h`, `G/DrawResources.cpp`, `G/GraphicsDevice.cpp`, `G/LegacyResources.h`, `T/pass_context_test.cpp`. Convert `make_lighting_context`, `make_skybox_context`, `make_ssao_context` and remaining builders to checked inputs. Eliminate `publish_scene`, `publish_occlusion`, `publish_texture` and native aliases as consumers move. | `RebindDoesNotRedirect`. Prepare a draw then replace its target or borrow from another registry → reject, never draw to window. Fresh handles exactly reproduce the whole composition and preview. | L t. RP, D and U bridges. Require 7/8 callers already consuming typed inputs. |
| 10I Test program inspection | 10J | New `T/rhi_program_probe.h`, `G/LegacyResources.h`, A and the following files under T. Update `FarWorldShadow_test.cpp`, `WaterfallSiteSheetGl_test.cpp`, `diagnostic_attribution_test.cpp`, `diagnostic_contributions_test.cpp`, `diagnostic_inspector_test.cpp`, `foliage_rebuild_test.cpp`, `pass_context_test.cpp`, `render_smoke_test.cpp`, `rhi_fullscreen_test.cpp` and `shader_uniform_lookup_test.cpp`. Replace remaining `Shader::Id` checks with `handle`, `ProgramGeneration` or a test-only probe using `Rhi::Gl::program_name` for actual GL assertions. | `ProbeGeneration`. Keep an old handle through successful reload → program probe must return zero. Failed reload retains the same live generation. Match uniform values, sources and active outputs. Ban production includes of the probe. | M t. A and all program fixtures. T7a must also support block-backed inspection. |
| 10Z Zero and composition | 10F + 10I, all prior 10 rows | `K/test_check_raw_gl.py`, `K/raw_gl_baseline.txt` (already 0 if clean), `T/test_gl_name_scan_wiring.py`, `T/render_smoke_test.cpp`, `Shader.*`, `H/Program.h`, `G/Program.cpp`, `P/PassUniformLocations.h`. Retire `Shader::Id` and `parameter_location` production escape hatches. Extend `RawGlRatchet` and audit aliases, function tables, loader, adapter imports and vendor backends. | `RawGlRatchet.test_zero_boundary` and `RhiMigration.ComposedFrameAndShutdown`. Inject direct, GLAD, attributed and inline calls, an aliased draw and a missing HUD → detector fails. Require exact zero outside `rendering/rhi/gl/`, both fixtures, llvmpipe scene/menu/HUD and U screenshot sidecars, native correctness and visual evidence, teardown and replay hashes. | M t. Last baseline owner. Keep the lexical definition fixed, use a separate source-boundary assertion for indirection. |

**10F trace.** In an injected run record requested/effective adapter and
failure cause. Stop submissions and invalidate the failed device generation.
Exercise `teardown_client` with each partially initialized prefix. Preserve
the existing query cleanup, reader drains and shutdown milestones. With the
owning context current, release UI, loading, menu image and world preview
before pipeline shutdown. Retire views before storage, discard pending samples,
detach callbacks, stop ImGui renderer and platform independently, destroy its
context, then destroy the window and terminate once. Include the case where
platform init succeeded and renderer init failed. No calls on dead contexts
or waits on lost fences. For a failed alternate attempt or failed recovery
allow **one** fresh GL window/context, reload resources and restore input and
UI. If that fails, return both reasons and stop. GL-only startup failure stops
cleanly. Production stays GL-only. Do not call `SelectedBackendFromEnv` for
shipping selection until step 15.

## Step 11 tooling stack {#rhi-711-tools}

### Reproducible source inputs {#rhi-711-pins}

Proposed pins for T1. SHA-256 was computed on the compressed bytes at
`https://codeload.github.com/KhronosGroup/<project>/tar.gz/<commit>`.
The Tools/Headers pair follows
[glslang's dependency manifest](https://raw.githubusercontent.com/KhronosGroup/glslang/15.1.0/known_good.json).
These are source identities, with build and ABI qualification still due.

| Project | Commit | Archive SHA-256 | Retain |
| --- | --- | --- | --- |
| glslang 15.1.0 | `1062752a891c95b2bfeed9e356562d88f9df84ac` | `46a05bba7675a3ab1912a0908183b9eee8daa06bb8047943bac54a6f0de2cfce` | `LICENSE.txt` |
| SPIRV-Tools | `4d2f0b40bfe290dea6c6904dafdf7fd8328ba346` | `41481a45441d92b2404aa06bdecbb0302f22636335be4e19023632c83fa89aa1` | `LICENSE` |
| SPIRV-Headers | `3f17b2af6784bfa2c5aa5dbb8e0e74a607dd8b3b` | `2301e11e5c77213258d6863bf4e6c607a8c6431fa8336e98ac6a2131bd6284f8` | `LICENSE` |
| SPIRV-Cross vulkan-sdk-1.4.304.0 | `ebe2aa0cd80f5eb5cd8a605da604cacf72205f3b` | `ff848426a2eabfa0dfb5ee961440210f6cdec190883ed438ee7252ba595c9128` | `LICENSE` and `LICENSES/` |

Keep host tools and sources out of engine exports and runtime dependencies.
Stage the four archives as `<project>-<commit>.tar.gz` in an explicit offline
input directory. Verify before extraction. Supply Headers to Tools, that pair
to glslang, and build the Cross CLI separately. Isolate their CMake targets
from the older Diligent third-party tree. No update scripts or network
during the disconnected build. Test the pilot both enabled and disabled.

### Tooling and rollout tasks {#rhi-711-tasks11}

T and F rows also inherit **Part of #93** and no revision bump. Their
test files are specified here instead of the 7–10 naming convention.
`v` means vendor CMake, with the same strict deferral as c/t/p.

| ID and title | Needs | Exact files and entry points | Detector, red → green | Size, CMake, hazards |
| --- | --- | --- | --- | --- |
| T1 Offline host tools | Step 3 | `vendor/CMakeLists.txt` beside `FetchContent_Declare`, new `vendor/shader-tools.lock.json`, `cmake/shader-tools.cmake` and `K/stage_shader_tools.py`, `THIRD_PARTY_LICENSES.md`, `K/test_vendor_hermetic.py`. Add a build-only `luminumbra_shader_tools` target with verified inputs, validator, reflector and version report. | `VendorHermeticTests.test_shader_tools_disconnected`. Missing archive, changed hash or moving ref fails before configure. Clean disconnected rebuild on Linux GCC and UCRT64 produces runnable host tools and no new client/server link. | M v. Vendor owner, Diligent target collisions. |
| T2 Desktop inventory repair | Step 3, reconcile D registry before landing | `K/compile_shaders.py`, `K/test_compile_shaders.py`, new `K/shader_programs.json`, `T/render_smoke_test.cpp` and `T/ShaderSource_test.cpp`. Extend `Unit`, `Program`, `inventory`, `compile_units`, `registry_entries`, `layout_pairs` and `link_programs`. Mirror `PipelineProgramSpecs`, `AllPassShaderLayouts`, `LoadShaderSourceRecursive` and `InjectShaderDefines`. Include the live billboards added by 5 once. | `test_combined_ladder_selects_ladder_vertex`. Current combined ID + ladder lookup falls back to the default vertex. Require the ladder vertex for all three G-buffer programs. Reject missing, duplicate, stale exception, unknown file, wrong include location or unlinked permutation. Compare expanded bytes and source lines with native fixtures. | M –. D smoke registry, scanner and scene owners. |
| T3 Dual compiler and sources | T1 + T2, D for compute | `K/compile_shaders.py`, `K/test_compile_shaders.py`, `K/shader_programs.json`, new `K/shader_sources.py`, `K/test_shader_sources.py` and a new dual-target compute fixture under `test/fixtures/shaders/`. Extend `compile_unit`, `link_program` and `main`. Add explicit desktop and Vulkan targets, entry, stage IO, defines, feedback and layout ID. Enumerate embedded source symbols below before moving them. | `test_dual_targets_and_source_map`. Fault one stage interface, macro, generated constant or module word → exact mapped compile/link/validation failure. A known-good compute fixture passes both targets. Keep the ordinary desktop invocation and its full link set green. | M –. Shared compiler, 7I/10K source locations and U inventory reconciled at T7. |
| T4 Reflection and ABI schema | T3 | `ShaderReflection.*`, `G/ShaderReflection.*`, `PassShaderLayouts.*`, new `K/shader_layout.schema.json` and `K/reflect_shader.py`, `K/test_compile_shaders.py`, `T/shader_reflection_test.cpp`. Extend `ReflectedLayout`, `ExpectedLayout`, `ReflectProgramLayout`, `ValidateReflectedLayout` and `AllPassShaderLayouts`. Normalize `spirv-cross <module> --reflect`. Keep `ReflectSlangReflectionJson` isolated. | `ShaderAbi.RequiredAndOptional`. Mutate dimension, scalar signedness, binding, count, stride, location, padding and a missing active member independently → reject with field and stage. Accept only exact agreement or a named optional omission. Preserve existing unmigrated layout behavior. | L –. Shared layout parser and separate GL reflection target. |
| T5 Module cache | T3 | New `K/shader_module_cache.py` and `K/test_shader_module_cache.py`. Use the validated artifact produced by `compile_unit`, with a separate directory, schema and budget from `ProgramBinaryCache::DeriveKey`. T7 connects it. | `test_cache_identity_and_atomic_rebuild`. Corrupt, truncate, change an included byte, tool identity, target, flags or layout → miss, validate and replace atomically. Cold and warm payloads identical. Interrupted writes preserve the prior generation and respect the byte cap. | S –. No edits to the GL binary format or shared compiler in this PR. |
| T6 Generated block mechanics | T4, D | New `K/generate_shader_layouts.py`, `K/test_shader_layouts.py`, `H/ShaderBlock.h`, `G/ShaderBlock.cpp`, `T/rhi_shader_abi_test.cpp` and a new fragment fixture under `test/fixtures/shaders/`. Extend `GpuFrameArena::allocate` usage via `Use::Uniform` and the existing `ProgramHandle` validation in a standalone fixture. | `ShaderAbi.BlockDefaultsAndRetirement`. Misalign a matrix column, pack a one-byte boolean or reuse an in-flight range → reject. Match explicit and default values, storage and uniform strides and a linked fixture draw, including arena exhaustion. | M t. Test-only link until T7, serialize test manifest with D/U. |
| T7a Bind and reload | G10 + T5 + T6 | `Shader.*`, `H/Program.h`, `G/Program.cpp`, `G/Compute.cpp`, `G/ShaderBlock.cpp`, `G/ProgramInspection.cpp`, `G/FarWorldReplay.cpp`, `G/ProgramBinaryCache.cpp`, `T/ProgramBinaryCache_test.cpp`, `T/rhi_shader_abi_test.cpp`. Connect `Shader::buildProgram`, `Reload`, `Program::graphics`, `LinkedProgram`, `CreateCachedComputeProgram`, `prepare_compute` and typed parameter writes. | `ShaderAbi.WholeGenerationRollback`. Bad link, stale binary, ABI mismatch, channel edit during frozen replay or partial module set → retain prior program, default/edited values, ranges, cache and rendered bytes. Validated replacement changes generation once at a frame boundary. | L ctp. Registry, replay and preview links. |
| T7 Reconcile integrated variants | T7a, U | `K/compile_shaders.py`, `K/shader_programs.json`, `K/shader_sources.py`, `K/generate_shader_layouts.py`, `K/test_compile_shaders.py`, `PassShaderLayouts.cpp`, `T/rhi_shader_abi_test.cpp`, `T/shader_scene_render_test.cpp`, `T/shader_scenes/scenes.json`, `tools/gates/shader-scenes.py` and `tools/gates/test_shader_scenes.py`. Wire T5, generated family discovery, native ABI tests and scene loader through `Compile` and `Link`. | `test_inventory_equals_integrated_hosts`. Delete a U program, sky kernel, bake pair, feedback varying, diagnostic define or pilot exception → fail with exact missing tuple. Require every registered source and runtime combination classified, every migrated program dual-validated and the full desktop suite unchanged. | L t. Sole shared test/manifest owner. Start F rows only after this join. |
| T8 Enforce complete coverage | Every F row | `K/compile_shaders.py`, `K/test_compile_shaders.py`, `K/shader_programs.json`, `.github/workflows/ci.yml`, `K/ci_paths.py`, `K/test_ci_paths.py`, `K/test_workflow_policy.py`, `K/test_check_workflow_trusted_checkout.py`. Add the offline target to the shader job beside desktop validation, route tool, CMake, embedded and manifest changes and update affected pins. | `test_no_unmigrated_programs`. Remove one artifact or let one program stay desktop-only → gate fails. Require full dual coverage, ABI parity, zero raw calls and byte-exact GL captures. Run all three named CI policy tests, preserve trusted checkout and shard by family without timeout increases. | M –. Workflow owner. Include staged sources and tool identities in the job. |

### Compile and ABI contract {#rhi-711-abi}

1. T2 starts from **61 GLSL stages** (22 vertex, 32 fragment, six compute,
   one geometry), two includes and exactly two pilot exclusions. The step 5
   registry has 36 graphics links plus six compute programs. Current
   `compile_units` and `link_programs` enumerate 76 stage and 61 program
   permutations on that registry. Those counts describe the old gate.
   Build a required tuple set, compare equality in both directions and
   report actual per-family counts. Apply defines in runtime order to
   every participating stage. Never silently replace a combined permutation
   with default. Preserve raw compute loading, include expansion, generated
   constants, version insertion, `#line` restoration, source limits and
   reload parity.
2. T3 keeps `glslangValidator -d` and desktop `-l`. For the second output
   use explicit entry `main`, locations, interpolation and bindings, compile
   and link the **same** variant with `-V --target-env vulkan1.3` and run
   `spirv-val --target-env vulkan1.3` on every module. Reflect only validated
   modules. Keep GL on source and its existing binary cache. Record stage,
   expanded bytes hash, ordered defines, feedback list, entry, options,
   compiler/validator/reflector builds, target and layout hash in the
   artifact key. Include backend/driver identity in the GL cache as today.
3. T4 schema v1 records program, variant, stage IO (including array extent,
   interpolation, location and fragment output), resource class, scalar
   type, dimension, comparison, array length, stage visibility, access,
   required/optional status and reason, logical set/binding and per-class
   GL slot. Describe each block by size, member offset, type, array and
   matrix strides, major order and default bytes. Compare manifest, Cross
   JSON, generated host assertions, `PassShaderLayouts` and linked GL
   reflection after remap. Check interstage IO from stage reflection and
   linking where GL exposes only endpoint IO. Fail missing required,
   duplicate, overlapping, extra and out-of-limit bindings.
4. Use set 0 for frame/view, 1 for pass IO, 2 for material textures and
   samplers, 3 for draw data. Preserve GL units separately per binding
   class. Generate `std140` uniform blocks and `std430` storage, column-major
   matrices unless explicitly declared otherwise, 32-bit booleans, explicit
   padding and `sizeof`/`offsetof` checks. Initialize every byte including
   shader-only defaults and array tails. Allocate device-aligned ranges
   through `GpuFrameArena`, retire after last use, keep a CPU mirror for
   inspection and preserve previous values on partial updates. Snapshot
   and restore bindings **and contents** across frozen replay.
5. T7 registers a generated layout per explicit program ID and variant.
   Use versioned, per-program generated declarations so a shared source
   can still link for an unmigrated sibling. Keep default paths intact
   until the last user converts. Shared changes rerun **all** consumers.
   `S/far_world_position.glsl` feeds SSAO, GTAO, bilateral upsample,
   lighting, aerial, debug and scent. Preserve `u_farWorldLadder = 0`.
   `S/config_constants.gen.glsl` feeds lighting. Track its generated bytes,
   never hand-edit the generated file. Retain only
   `S/pilot/debug_view.frag.hlsl` and `S/pilot/ssao.frag.hlsl` in
   `EXCLUDED` with the separate Slang tests. No DXIL work here.
6. Require base and `LUMIN_DIAG_IDS` for `g_buffer`, `static_asset`,
   `plant_procgen`, `scent_decal`, `foliage`, `water`, `glass_oit`,
   `waterfall`, `magical_particles` and `weather_system` fragments.
   For each G-buffer vertex use base, IDs and `LUMIN_DIAG_SURFACE` each
   with and without `LUMINUMBRA_FAR_WORLD_LADDER`. Match the runtime
   selection in `GBufferDiagnosticCapture::variant` and
   `DebugViewPass::surface_variant`. Test the `LUMIN_DIAG_ZERO_IDS`
   wrapper for unsupported impostors, including the renamed main and
   location 6 unsigned output. Include `LUMIN_SHADOW_CASTER`,
   `LUMIN_DIAG_CONTRIBUTIONS`, `LUMIN_DIAG_VIEWS`, and the fixture-only
   `PREFIX_MEASURE_WORK` program. Keep the foliage feedback order
   `VS_OUT.worldPos`, `VS_OUT.heightT`, `gl_Position`. Unsupported optional
   feedback or 64-bit scatter must retain the normal or CPU path.
7. The `ShaderSceneSoftwareGl` harness loads sources independently and
   extracts three kernel strings from `SkyAtmosphereLut.ipp`. Keep those
   names stable through 10K. Include `T/shader_scenes/scenes.json` with
   10K and any row changing a pinned input. In T7 make its independent
   `T/shader_scene_render_test.cpp` exercise the new layout path. Update
   `tools/gates/shader-scenes.py` input discovery when generated inputs
   become dependencies. Refresh only reviewed input and diagnostic hashes,
   including `debug_view.frag` and `waterfall.frag`. Preserve reference
   pixels. Do the same for source fingerprints in A,
   `T/diagnostic_attribution_test.cpp` and `T/diagnostic_contributions_test.cpp`
   in the affected family. Never make a changed result the new oracle.

### One program per change {#rhi-711-families}

Each F ID is a distinct **Part of #93** task with one PR per ID in the
[batch table](@ref rhi-711-batches).
Every F row needs T7 and F01, except F01 itself needs T7. The Needs column
adds file-order dependencies. All F rows have **CMake = no, revision = no**.
T7 owns registration. For ID `Fnn` create `K/shader_layouts/Fnn.json`
(including suffix letters exactly as shown) and its generated
`H/layouts/Fnn.gen.h`. The manifest includes a named parameterized case
`ShaderFamily.Fnn` in T7's `T/rhi_shader_abi_test.cpp` harness, input
overrides, required variants, expected active work, planes and mutation.
Each row gives its specific red → green check. Also mutate one binding or
member and require rejection before publishing a pipeline. All green checks
include both compiler targets, exact ABI and **byte-exact parent/candidate
GL output** under the [common proof](@ref rhi-711-proof), including default,
nondefault, reload, cold and warm cases. Inventory-only programs use an
actual offscreen fixture in the harness. Keep unused programs off the live path.

Stage paths below are relative to S. A bare pair `x` means its vertex and
fragment stages. The first listed user owns a shared stage. Later users edit their
own stages and generated per-program declarations, validating the named
shared input. Edit the named host file and method for packing. Unless a
path is given, `XPass` means `P/XPass.cpp`. `Registry` denotes
`T/render_smoke_test.cpp`, `PipelineProgramSpecs` and its link fixture.
Use the row's size and shared host/stage as its hazard list. `*` in the
last column marks a scene hash or diagnostic source pin under the [ABI contract](@ref rhi-711-abi).
For families without loose values check the absence of an unnecessary block.

| ID and family | Stages | Host | Additional needs | Mutation → exact result | Size and shared files |
| --- | --- | --- | --- | --- | --- |
| F01 God rays | `ssao.vert` + `god_rays.frag` | `GodRaysPass::execute` | T7 | Offset strength to 16 → reject. Set 1 scene/depth at 0/1 and 16-byte block at 2 with UV, visibility, strength offsets 0/8/12. Match occluded, active shafts and disabled. | S, `ssao.vert` * |
| F02 Post | `ssao.vert` + `post.frag` | `P/PostPass.h`, `PostPass::execute` | — | Use 2D LUT → reject. Match identity, graded and scaled output. | S, shared vertex |
| F03 SSAO | `ssao` | `SsaoPass::execute_ssao` | — | Pack 64 vec3 samples tightly → fail. Match kernel, noise and AO. | M, SSAO host |
| F04 GTAO | `ssao.vert` + `ssao_gtao.frag` | `SsaoPass::execute_ssao` | F03 | Zero default slice count → fail. Match radius, steps and rotated AO. | M, SSAO host |
| F05 Blur | `ssao.vert` + `ssao_blur.frag` | `SsaoPass::execute_blur` | F04 | Bind raw depth as AO → fail. Match edge pixels. | S, SSAO host |
| F06 Bilateral | `ssao.vert` + `ssao_bilateral_upsample.frag` | `SsaoPass::execute_blur` | F05 | Shift half texel → fail. Match odd-size depth discontinuity. | S, SSAO host |
| F07 TAAU | `ssao.vert` + `taau_resolve.frag` | `TaauPass::execute` | — | Flip `gl_FragCoord` Y or motion sign → fail. Match asymmetric jitter, history, reset, reprojection and replay. | M, shared vertex * |
| F08 Aerial | `ssao.vert` + `volumetric_lighting.frag` | `AerialPass::execute` | — | Omit fog initializers → fail. Match density 0.00045, range 1600, inscatter 60, warmth 1, ground 0.022, height 70, thickness 52, underwater defaults and froxel mode. | M, shared fragment with F35 |
| F09 Weather | `ssao.vert` + `weather_system.frag` | `SkyboxPass::execute_weather_overlay` | — | Exchange rain and snow → fail. Match both overlays, depth and IDs. | M, sky host |
| F10 Cloud | `ssao.vert` + `cloud_composite.frag` | `SkyboxPass::composite` | F09 | Reverse depth mask → fail. Match reduced dome composite and clear sky. | S, sky host |
| F11 Sky | `skybox` | `SkyboxPass::execute` | F10 | Drop moon gain or LUT default → fail. Match gradient, twilight, night and LUT. | L, sky host * |
| F12 Deferred lighting | `lighting_pass` | `LightingPass::execute` and `prepare_contributions` | — | Shift light array or shadow unit → reject. Match legacy/ladder, studio, contribution outputs and material defaults. | L, lighting vertex * |
| F13 Caustics | `lighting_pass.vert` + `caustics_generator.frag` | `WaterPass::generate_caustics` | F12 | Zero default 512² resolution → fail. Match pattern and phase. | S, water host |
| F14 Lightning | `lightning_overlay` | `LightingPass::execute_lightning_overlay` | F12 | Mispack bolt array stride → fail. Match asymmetric, depth-masked strike and disabled. | M, lighting host |
| F15 Debug | `fullscreen_tri.vert` + `debug_view.frag` | `DebugViewPass::bind_sources` and `inspect_snapshot` | — | Use signed identity or transpose zoom → fail. Match views, single pixel and hatch. | L, fullscreen triangle * |
| F16 Scent | `fullscreen_tri.vert` + `scent_decal.frag` | `GroundDecalPass::execute` | F15 | Offset world origin → fail. Match generated triangle, albedo and IDs. | S, shared vertex |
| F17 Basic | `basic` | Registry | — | Mispack mat3 normal → fail. Match asymmetric model and light. | S, basic vertex |
| F18 Waterfall | `basic.vert` + `waterfall.frag` | `WaterfallPass::execute` | F17 | Omit default scene light/live factor → fail. Match wet/dry and ID planes. | M, Falls * |
| F19 Water | `water` | `WaterPass::execute` and `capture_visibility` | F13 | Swap normal and flow units → fail. Match refraction, depth, visibility and IDs. | M, water host |
| F20 Glass accumulation | `glass_oit` | `GlassOitPass::execute_accum` | — | Change thickness offset → reject. Match accum, reveal, depth and IDs. | M, glass host |
| F21 Glass resolve | `volumetric_lighting.vert` + `glass_oit_resolve.frag` | `GlassOitPass::execute_resolve` | F20 | Swap reveal and accumulation → fail. Match composited alpha. | S, shared vertex with F35 |
| F22 Shadow | `shadow_map` | `ShadowPass::execute`, `GBufferPass::draw_shadow_casters` | — | Omit caster variant → fail. Match conventional depth and leaf mask. | M, caster host |
| F23 Shadow tint | `shadow_tint` | `ShadowPass::execute` | F22 | Exchange tint and thickness → fail. Match multiply and white clear. | S, shadow host |
| F24 Static | `static_asset` | `StaticDrawPass::Render` | — | Pack UV matrix array as scalars → fail. Match cutout, double-sided, authored and ID planes. | M, preview * |
| F25 Plant | `plant_procgen` | `PlantProcgenPass::execute` | — | Swap emissive and material ID → fail. Match wind deformation and marker. | S, plant host |
| F26 Foliage | `foliage` | `FoliagePass::execute` and `capture_vertices` | — | Remove feedback varying or remap corner indices incorrectly → fail. Match both quads, wind, alpha, IDs and actual vertex bytes. | L, Cover * |
| F27 Scatter | `grass_scatter.comp` | `FoliagePass::init_compute` and `dispatch_scatter` | F26 | Truncate 64-bit hash or archetype count → fail. Match ordered counts, compacted blades and indirect command. | L, Cover * |
| F28 Prefix | `grass_compact_prefix.comp` | `FoliagePass::dispatch_scatter` | F27 | Omit work variant or pass 2 → fail. Match three scans, capped offsets, tail and work counters. | M, Cover * |
| F29a Terrain | `g_buffer` | `GBufferPass::geometry_pass_chunks` and `P/FarWorldPassUniforms.cpp`, `Prepare` | F22 | Drop ladder vertex or misalign far record → reject. Match all six combinations, material and ownership boundaries. | L, shared fragment * |
| F29b Instances | `instanced_mesh.vert` + `g_buffer.frag` | `GBufferPass::geometry_pass_static_meshes` | F29a | Zero previous wind time → fail. Match tinted, cutout and motion MRTs across all six combinations. | L, Canopy * |
| F29c Skinning | `skinned_mesh.vert` + `g_buffer.frag` | `GBufferPass::geometry_pass_skinned_meshes` | F29b | Transpose joint matrix → fail. Match weighted joints, motion, depth and six combinations. | M, shared fragment and G-buffer host |
| F30 Tree impostor | `tree_impostor` | `GBufferPass::geometry_pass_static_meshes` | F29c | Drop zero-ID wrapper → fail. Match atlas choice, silhouette, wind, depth and unsupported identity. | M, Canopy * |
| F31a Live billboards | `magical_particles` | `ParticlePass::execute` | — | Include geometry or conflate vertex and instance offsets → fail. Match four corners, streak, lights, IDs and alpha. | L, particles * |
| F31b Retained geometry | `magical_particles.vert` + `magical_particles.geom` + `magical_particles.frag` | Registry | F31a + F35 | Break `VS_OUT` flat member → link rejection. Validate both ID modes and point-to-strip output independently of the live pair. | M, shared pair |
| F32 Hologram | `loading_hologram` | `WorldLoadingVisualizer.cpp`, `UpdateAndRender` | — | Swap view and projection → fail. Match instanced colors and progress. | S, loading host |
| F33 Loading visual | `loading_visual` | Registry | F17 | Exchange scanline and time → fail. Match SDF sample and scanline. | S, Registry |
| F34 File Rml | `rml` | Registry | F33 | Pack texture toggle as a byte → fail. Match transformed colored and textured UI quads. | S, Registry |
| F35 Retained volume | `volumetric_lighting` | Registry | F08 + F21 + F34 | Substitute SSAO vertex → wrong tuple. Match the retained volume pair and fog defaults. | S, Registry and both stages |
| F36a Luminance | `luminance_reduce.comp` | `LuminanceMeterPass::execute` | — | Change storage binding → reject. Match geometric mean and tagged result. | S, compute harness |
| F36b Hi-Z | `hiz_pyramid.comp` | `HizPyramidPass::execute` | — | Floor an odd extent → fail. Match every R32F mip and final texel. | M, compute harness |
| F36c Froxel injection | `froxel_inject.comp` | `FroxelPass::execute_inject` | — | Change cascade stride → fail. Match shadow, tint and scatter slices. | M, froxel host |
| F36d Froxel integration | `froxel_integrate.comp` | `FroxelPass::execute_integrate` | F36c | Reverse image access → reject. Match RGBA16F volume, copy and subsequent aerial sample. | S, froxel host |

### Embedded and adapter programs {#rhi-711-embedded}

Apply the same F task contract, IDs, dependencies, files, mutations and
sizes here. Inventory the actual assembled strings before extraction, including
macro headers, licenses and any concatenated version line. These programs are
additional to the 61 disk stages. Keep CPU and desktop paths usable without
a Vulkan runtime. The U renderer's source of truth is `G/UiPrograms.cpp`,
with three vertex and nine fragment strings. The disk Rml pair has a
different interface.

| ID and family | Source and host to change | Additional needs | Mutation → exact result | Size and hazards |
| --- | --- | --- | --- | --- |
| F37 Atlas bake | `ImpostorBake.cpp`, `G/AtlasBake.cpp`, `CompileBakeProgram` with `kVert` + `kFrag` | 7I | Drop second output → reject. Match albedo, octahedral normals and silhouette. | M, Canopy |
| F38 Transmittance | `SkyAtmosphereLut.ipp`, `G/Atmosphere.cpp`, `build_sky_lut_gpu_init` with `kTransmittanceComputeSrc` | 10K | Alter storage stride → reject. Match full transmittance table. | M, sky strings * |
| F39 Multiscatter | Same files, `build_sky_lut_gpu_init` with `kMultiscatterComputeSrc` | F38 | Reverse predecessor read → fail. Match multiple-scattering values. | M, sky strings * |
| F40 Sky view | Same files, `dispatch_sky_view_gpu` with `kSkyViewComputeSrc` | F39 | Swap sun vector or stale staging range → fail. Match sky table, ambient and deferred copy. | M, sky strings * |
| F41a Rml main | `H/Ui.h`, `G/UiPrograms.cpp`, `G/UiProgram.h`, `G/Ui.cpp`. `Programs::Data::create`, `select`, `set`, `matrix` and `colors`. Main → Color, Texture, Gradient, Creation | U | Omit transform or change 16-stop stride → fail. Match premultiplied text, textured geometry, all gradient modes, creation and DPI/clip. | L, U |
| F41b Rml layers | Same files and entry points. Passthrough → Passthrough, ColorMatrix, BlendMask, DropShadow | F41a | Alias mask and image → fail. Match nested layers, saved mask, offset, stencil, shadow and resolve. | M, U |
| F41c Rml blur | Same files, `Programs::set` and `Canvas::draw`. Blur → Blur | F41b | Change seven taps or four weights → fail. Match ping-pong passes, clamp, resize, layer failure and recovery. | S, U |
| F42 ImGui adapter | `G/ImGuiBackend.cpp`, `G/InspectorImage.cpp`, `ImGuiBackend::initialize` and `render`. Inventory the pinned `imgui_src` input `backends/imgui_impl_opengl3.cpp`. Capture its 450/410-core and 330/130 source choices and generate equivalent private target declarations. Leave upstream sources intact. | U | Exchange projection or scissor origin → fail. Match reset-state callback, viewport, texture, preview and zoom. Distinguish upstream GL state from the engine-owned ABI. | M, U and upstream pin |

For F41a–c keep one tested diff per `ProgramId` within its vertex family.
For F42 validate both GL strings as linked by the pinned upstream renderer
and the private dual-target equivalent with the same fixture. Run U's
`RhiUi.NestedClip`, `ResizeOffsetAndTransform`, `LayersAndFilters`,
`SavedLayerAndMask`, `MenuPreview` and `ImGuiViewport` with
`T/compare_rhi_draws.py --ui` and `UiSmokeTest` screenshots and layout
sidecars. Keep the separate scene comparison without `--ui`.
For fullscreen triangles, billboard corners and foliage explicitly exercise
nonzero first/base vertex and first instance in the mapping to
`gl_VertexIndex` and `gl_InstanceIndex`. Compare raw corner coordinates
and winding. Normalize framebuffer orientation once. Include asymmetric
motion, jitter and reprojection in addition to static color.

## Batch dispatch and shared files {#rhi-711-batches}

The schedule has **104 tasks in 78 batches and an estimated 98 PRs**.
The 50 family PRs cover 36 graphics links, six compute files and eight
embedded or adapter families. Each named batch has one agent. Each slash is a PR cut, with the PRs in a
stack landed left to right. Counts estimate changed files **per PR** including
registration, the detector and the count file when applicable. Split again
at an independently green task boundary if integration pushes a PR past
about 20 files. Keep the two sides of a split around ten files. Take the
first eligible wave after the dependencies in the task rows. W0–W3 of the
tooling stack can run independently of the draw calendar. A wait on D or U
does not stall independent work.

| Batch | Tasks | Principal files and estimated files per PR | Wave | PRs |
| --- | --- | --- | --- | --- |
| Tools | T1 | vendor, lock, staging, licenses (6) | W0 | 1 |
| Inventory | T2 | compiler, registry, source tests (5) | W0 | 1 |
| Compiler | T3 | compiler, sources, tests (6) | W1 | 1 |
| Schema | T4 | reflection, layouts, normalizer (10) | W2 | 1 |
| Cache | T5 | module cache and tests (2) | W2 | 1 |
| Blocks | T6 | generator, block fixture (7) | W3 | 1 |
| Mesh | 7M | Mesh, encoder, comparison harness (16) | W1 | 1 |
| Terrain | 7C / 7D | pool / RP indirect (10 / 10) | W2 / W3 | 2 |
| Small draws | 7N, 7L | plant and decal (13) | W2 | 1 |
| Glass | 7O | OIT targets and draw (10) | W2 | 1 |
| Water | 7H | water and reads (12) | W2 | 1 |
| Cascades | 7S / 7A | shadow and state / authored static (16 / 11) | W4 / W5 | 2 |
| Spray | 7P, 7W | particle and waterfall (17) | W6 | 1 |
| Grass | 7F | foliage, compute handoff (10) | W6 | 1 |
| Atlas | 7I | impostor bake (9) | W6 | 1 |
| Geometry | 7G1 / 7G2 / 7G3 / 7G4 | G-buffer targets / skinning / batches / retirement (13 / 9 / 11 / 17) | W6 / W7 / W8 / W9 | 4 |
| Far | 8U / 8F / 8J | far stores / draw / replay (13 / 16 / 11) | W10 / W11 / W12 | 3 |
| Diagnostics | 8R / 8D, 8B | scan and reads / targets and bundle (8 / 16) | W10 / W11–12 | 2 |
| Inspector | 8V / 8I | debug draw / snapshot (9 / 7) | W13 / W14 | 2 |
| Coverage | 8T, 8Q | coverage, parity and RP (14) | W13 | 1 |
| Sky and loading | 10K, 10L | LUT and loading (15) | W15 | 1 |
| Assets | 10A, 10H | asset and identity (12) | W15 | 1 |
| Stages | 10M / 10X / 10R / 10E | RP storage / textures / stages / exits (11 / 9 / 9 / 10) | W15 / W16 / W17 / W18 | 4 |
| Hosts | 10Q / 10B / 10Y | QA / app / preview (9 / 10 / 6) | W15 / W16 / W17 | 3 |
| Lifecycle | 10C / 10P / 10F | main reads / window / startup (8 / 12 / 11) | W19 / W20 / W21 | 3 |
| Boundary | 10V / 10J / 10I / 10Z | registry / context / probes / zero gate (15 / 17 / 15 / 13) | W19 / W20 / W21 / W22 | 4 |
| Runtime ABI | T7a / T7 | program and cache / integrated inventory (15 / 12) | W23 / W24 | 2 |
| Families | One batch **per ID** in the next table | One manifest, header, stages, host and pinned fixtures (4–12) | S0–S17 | 50 |
| Dual gate | T8 | CI workflow, compiler and policy tests (8) | S18 | 1 |

**Shared-file ownership.** Each PR must build and ratchet on its own.
For concurrently prepared PRs serialize the short integration edits in the
order below. The first listed batch owns conflict resolution for
`C/sources.cmake`, `test/CMakeLists.txt` and `K/raw_gl_baseline.txt` that
wave. Other agents supply their own additions, rerun against the preceding
landed count and include them in their PRs. Keep independent implementation
files separate. No shared cleanup PR or speculative ceiling.

| Wave | Parallel work and exceptions |
| --- | --- |
| W0–W1 | Tools owns vendor. Inventory then Compiler owns `K/compile_shaders.py`. Mesh owns D's device, `tools/static_preview/CMakeLists.txt` and integration files. U owns its own adapters and hands off device changes first if concurrent. |
| W2–W3 | Terrain → Small draws → Glass → Water for integration, then Terrain → Blocks. Terrain owns RP, A and B. Schema owns reflection and compiler tests. Cache uses separate modules. |
| W4–W5 | Cascades owns depth state, A/B, the static manifest and caller handoff. Land the active content lanes before their W6 users. |
| W6–W9 | Geometry → Atlas → Grass → Spray. Geometry owns the preview manifest and `T/canopy_render_test.cpp` after Atlas, and RP in W9. Grass then Spray own disjoint additions in A. Spray owns B. |
| W10–W12 | Far → Diagnostics. Far owns RP. In W11 Far changes A's far checks first, Diagnostics owns the attachment checks and preview manifest. |
| W13–W14 | Coverage → Inspector. Coverage owns RP. Inspector owns A, snapshot types and the U bridge contract. |
| W15–W18 | Stages → Sky and loading → Assets → Hosts where present. Stages owns RP, A and B. Sky and loading owns scene pins. Hosts owns QA/app then static preview. |
| W19–W22 | Lifecycle → Boundary. Lifecycle owns main, window and preview linkage. Boundary owns RP, registry and final zero. W20 changes to `G/GraphicsDevice.cpp` belong to Boundary. |
| W23–W24 | Runtime ABI owns the shared compiler, layouts, program registry, CMake registration, scene harness and source fingerprints. |

Every ID below names **one batch, one task, one PR**. Columns list waves
of independent hosts. The right column serializes the pin writer for
`T/shader_scenes/scenes.json` and any associated diagnostic fingerprints.
A group can move earlier once dependencies and the pin writer are
free. Run unrelated rows concurrently. The Registry writer order is F17, F33, F34, F35, F31b.
F41a–c own the UI encoder while F42 owns ImGui and inspector integration.
A shared shader is read-only after
its first owner except for a coordinated regeneration by that owner.

| Wave | Independent batches | Pin or shared-stage owner |
| --- | --- | --- |
| S0 | — | F01 |
| S1 | F02, F03, F08, F09, F17, F20, F22, F25, F32, F36a, F36b, F36c, F37, F41a, F42 | F26 |
| S2 | F04, F10, F21, F23, F33, F36d, F41b | F27 |
| S3 | F05, F34, F41c | F28 |
| S4 | F06, F35 | F29a |
| S5 | — | F29b |
| S6 | — | F29c |
| S7 | — | F30 |
| S8 | — | F31a |
| S9 | F31b | F07 |
| S10 | — | F11 |
| S11 | — | F12 |
| S12 | F13, F14 | F15 |
| S13 | F16, F19 | F18 |
| S14 | — | F24 |
| S15 | — | F38 |
| S16 | — | F39 |
| S17 | — | F40 |
| S18 | T8 owns CI and coverage closure | — |

## Step 12 readiness checklist {#rhi-711-ready}

- [ ] Record G10 and T8 integration identities, zero census, all dual
  variants and ABI checks, llvmpipe byte comparisons, native correctness
  and visual captures, fallback failure traces, teardown and server hashes.
- [ ] Obtain the **#79 boundary review** while 10 and 11 run. Show the
  private target/header, schema, content, startup and installed dependency
  paths. Check `EngineGameBoundarySourceContract`, engine-only graphical
  and headless startup without game code/content, an installed-only consumer
  and populated client/server/replay compatibility with default-off systems.
  Record the reviewer disposition and gaps. Review is the step 12 dependency.
  Full #79 closure additionally needs its extraction, #74/#75, game-package
  dependencies and independent checkout/install evidence.
- [ ] With both joins and review recorded, start the private Diligent Vulkan
  factory and capability probe. Reuse `cmake/diligent.cmake` and
  `H/Device.cpp`'s `CreateHeadlessDevice` evidence. Verify optional build
  off/on, static links and no header leakage. Then retain one queue and an
  offscreen target, validate reflected physical bindings and unsupported
  device injection with clean validation. No swapchain or selector yet.
- [ ] Keep #96 as a **step 16** dependency with step 15. Track its #93/#95
  dependencies and actual vendor, driver, Windows/Linux/Proton, scene,
  UI, resource and presentation matrix. Leave missing hardware unqualified.
  A successful device probe cannot qualify a tier or change the default.

## Specification discrepancies and owner decisions {#rhi-711-decisions}

The table and subsequent prose do not distinguish early shader preparation
from step 11 landing. The schedule above makes that distinction. The
owner-choice column is satisfied, and the verification paragraph's native
performance requests are deferred. Row 16 lists only 15 under Needs even
though its acceptance requires #96. The device text's four-slot example
predates step 5. The UI shader location changes in U. The shader section's
disk counts are correct but the off-tree inventory also needs the atlas,
sky kernels and ImGui adapter. Step 5 leaves LUT computation and upload in
`SkyAtmosphereLut.ipp`. The combined ladder fallback is a compiler coverage
defect to fix in T2.

No further owner decision blocks this backlog. Keep GL as default. A later
default switch, retirement or SDK adoption is outside these batches. If
the roadmap tracks #93 closure as requiring #96 while #96 itself depends on
#93, record delivery and qualification as separate milestones before closing
either issue.

