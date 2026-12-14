# Production rendering backend proposal {#rendering-backend-proposal}

**Decision pending owner review.** This is the rendering part of #72 and the first
increment of #93. Only the study and first two passes are authorized here. OpenGL 4.5 core
remains the shipping path. The Diligent wording in #1414 describes a possible
implementation of its profiling requirements. It does not select a backend.

## Evidence and decision

At integration tip `c4aeb1be00` (0.3.3-dev), the five files in
`src/luminumbra_client/rendering/rhi/` total 259 lines including comments.
`RhiBackend` parses `LUMIN_RHI`. The benchmark can record the variable but the
shipping client never calls the selector. `Device.cpp` creates, queries and releases
a headless Diligent device. The optional IDs in `RhiResource.h` do not route a draw.
`cmake/diligent.cmake` pins DiligentCore 2.5.6, disables D3D12 and defaults off.
The enabled CI configuration links test targets for software GL/Vulkan bring-up
and calibration-cube parity. There is no shipping Diligent link, retained device,
production swapchain, scene or UI proof.

The call-site census below starts at **3,650** across 61 client files, including
3,462 in 52 C++ translation units. Major concentrations are RenderPipeline (372),
RmlUi GL3 (273), Foliage (221), FarWorldReplayGl (208), DebugView (187), GBuffer
(156), FarVolumeGlBackend (152), ImpostorBake (140) and Lighting (127). The
migration must cover replay, diagnostics, previews and startup as well as passes.

**Recommendation for approval** — implement one native Vulkan 1.3 path for
Windows and Linux, following the GL migration. Keep GL selectable and recoverable
through qualification. One explicit API lets the same SPIR-V, resource states,
presentation logic, traces and SDK adapters serve both native platforms. Direct
command-buffer access matters for reconstruction and latency. The Diligent pilot
saves some device work but leaves the bulk of this engine's migration intact.
Native Vulkan puts allocation, synchronization, driver workarounds and recovery
on this team and forgoes PIX GPU capture. If day-one PIX GPU evidence or a
Windows-only integration is mandatory, revisit this choice before funding a
second production implementation. No performance advantage has been measured.

### Alternatives and support matrix

Primary sources reviewed 2026-12-14. The links describe upstream capabilities.
The repository pin, packaged SDK, toolchain, device features, OS, driver and
actual measurements each need separate verification.

| Route | Windows | Linux native and Proton | Cost and risk for this engine |
|---|---|---|---|
| Complete [Diligent](https://github.com/DiligentGraphics/DiligentEngine) | Vulkan and potentially D3D12 behind the same resource and pipeline API | Native Vulkan. Exercise the Windows build separately under [Proton](https://github.com/ValveSoftware/Proton) | Reuse factory tests, PSOs, resource bindings and [state transitions](https://github.com/DiligentGraphics/DiligentCore/blob/master/Graphics/GraphicsEngine/interface/DeviceContext.h). Must still port every pass and window, reconcile state tracking after [native recording](https://github.com/DiligentGraphics/DiligentCore/blob/master/Graphics/GraphicsEngineVulkan/interface/DeviceContextVk.h), qualify the pin or review an upgrade, and solve existing MinGW/DXC and shared-library build constraints. Enabling two APIs still doubles driver-facing tests. |
| Native [Vulkan](https://docs.vulkan.org/guide/latest/versions.html) | GLFW surface and Vulkan WSI | Native X11/Wayland surfaces where available. Test Windows Vulkan through Wine/Proton separately | Share one renderer. Require dynamic rendering and synchronization2, check actual features and surface support. Own descriptor pools, pipeline cache compatibility, allocation, barriers and validation. Older devices can fall back to GL. |
| Native D3D12 alone | DXGI, explicit command lists, descriptor heaps, [resource barriers](https://learn.microsoft.com/en-us/windows/win32/direct3d12/using-resource-barriers-to-synchronize-resource-states-in-direct3d-12), DXIL and PIX | Keep GL for native Linux. [vkd3d-proton](https://github.com/HansKristian-Work/vkd3d-proton) translates Windows D3D12 to Vulkan and has its own extension and driver floor | Strong Windows diagnostics. A Windows-only explicit backend splits the native baseline and adds translation-specific latency, shader and presentation qualification. |
| D3D12 alongside Vulkan | DXGI path plus Vulkan path | Vulkan native, test both Windows APIs through Proton | Covers PIX and native Linux. Two explicit device, cache, shader, query, failure and SDK paths plus GL. Justify with an essential feature or measured gap first. |

For #96 keep separate rows for each API and **NVIDIA, AMD and Intel**, split by
Windows native, Linux native (record compositor/window system), and Windows build
under Proton (record Proton and translation versions). For each record adapter,
driver, feature bits, memory budget/peak, resolution, quality, frame and present
mode, scene/seed, UI, resize and recovery results, capture IDs, CPU/GPU p50 and
p99, drops and VRAM pressure. Include integrated as well as discrete adapters.
Currently these hardware rows are **unqualified**. Set tiers only after measuring
native, uninjected runs. Software raster, translated and tool-injected results have
separate labels. A vendor name never enables an optional feature.

For the proposed Vulkan baseline query and enable
[dynamic rendering and synchronization2](https://docs.vulkan.org/refpages/latest/refpages/source/VkPhysicalDeviceVulkan13Features.html).
Check [multiDrawIndirect and drawIndirectFirstInstance](https://docs.vulkan.org/refpages/latest/refpages/source/VkPhysicalDeviceFeatures.html)
and the draw count limit before batching terrain. Split oversized batches.
Where possible use equivalent individual draws on devices without batching.
Foliage vertex evidence uses GL transform feedback today. Probe
[VK_EXT_transform_feedback](https://docs.vulkan.org/refpages/latest/refpages/source/VK_EXT_transform_feedback.html)
and its limits, or validate an instrumented storage-buffer path separately.
Unsupported diagnostic capture must leave ordinary foliage playable.

### Capture tools and optional SDKs

| Evidence | API support and integration consequence |
|---|---|
| Frame inspection | [RenderDoc](https://github.com/baldurk/renderdoc) covers GL core and Vulkan on Windows/Linux and D3D12 on Windows. Preserve the injected trigger and inspect named draw, dispatch and resource events. |
| GPU profiling | [Nsight Graphics 2026.4](https://docs.nvidia.com/nsight-graphics/UserGuide/appendix.html#feature-support-matrix) lists GPU Trace on GL, Vulkan and D3D12, with Graphics Capture on Vulkan and D3D12. Verify activity, GPU and driver on the host. Use [Radeon GPU Profiler](https://gpuopen.com/rgp/) for supported AMD Vulkan/D3D12 runs. Retain engine timestamps and RenderDoc for Intel. |
| PIX | [GPU capture](https://learn.microsoft.com/en-us/windows/pix/get-started/take-captures) requires D3D12 work and early capturer availability. Gate the [programmatic trigger](https://learn.microsoft.com/en-us/windows/pix/get-started/programmatic-capture) in `CaptureHooks` on the actual API and successful start. GL/Vulkan stay unsupported even with an injected DLL. [Timing captures](https://learn.microsoft.com/en-us/windows/win32/direct3dtools/pix/articles/timing-captures/pix-timing-captures) are separate evidence. |
| NVIDIA | [Streamline integration](https://github.com/NVIDIA-RTX/Streamline/blob/main/docs/ProgrammingGuide.md) targets Windows. Evaluate [DLSS SR/DLAA](https://github.com/NVIDIA-RTX/Streamline/blob/main/docs/ProgrammingGuideDLSS.md) and Reflex on D3D12 and Vulkan independently. Check the [Reflex changes](https://github.com/NVIDIA-RTX/Streamline/blob/main/changelog.txt) and [VK_NV_low_latency2](https://docs.vulkan.org/refpages/latest/refpages/source/VK_NV_low_latency2.html) before device and swapchain creation. |
| AMD | [FSR SDK 2.4](https://gpuopen.com/learn/amd-fsr-sdk-2-4-rx-6000-ryzen-apus/) adds Vulkan upscaling and frame generation alongside DX12. Distinguish integrated DLLs, ML eligibility and analytical fallback. [Anti-Lag 2](https://gpuopen.com/anti-lag-2/) lists Vulkan and DX support with driver requirements. Probe each separately. |
| Intel | [XeSS-SR](https://github.com/intel/xess/blob/main/doc/xess_sr_developer_guide_english.md) exposes D3D12 and Vulkan interfaces. [XeSS-FG](https://github.com/intel/xess/blob/main/doc/xess_fg_developer_guide_english.md) specifies DX12 and XeLL prerequisites. SR availability alone proves neither. |

For #97 and #99 record the exact licensed release, redistribution terms, OS/ABI,
API, adapter, driver, extension and runtime feature-query results before enabling
anything. Windows DLL support cannot establish native Linux or Proton support.
No SDK is required for raster play. Missing, refused or failed plugins yield the
existing native/TAAU and ordinary pacing paths with a reason. No new SDK ships
with the fullscreen changes.

A backend-private adapter may borrow the device, queue, command list, images,
views, current states and frame token for one bounded call. Request extensions
before creation, declare reads/writes, invalidate cached bindings on return,
reconcile final states and keep inputs alive through completion. Never expose
native objects to gameplay. Provide jitter and reset flags, current and previous
transforms, motion-vector units, reversed depth, render/output sizes, exposure,
linear color and masks. Resolve before UI and keep HUD-free color. Gate temporal
quality on rigid/skinned history, disocclusion and camera-cut tests. Gate frame
generation separately on history, latency, UI composition and swapchain ownership.
Pace before sampling input and mark simulation, submission and present with one
frame ID. Record requested and effective SDK, model, preset, quality and pacing
mode. Measure rendered frame time, displayed FPS and input-to-photon latency
separately. Preserve fixed ticks, input authority and replay.

## Layer contract

All interfaces are client-private under `rendering/rhi/`. The common engine and
server consume no graphics headers, native pointers or GPU-derived decisions.
`RenderContext` and `RenderResourceHandles.h` remain the typed pass boundary.
The following is the target contract. The first two passes need an immediate fullscreen
draw, borrowed resources, binding validation and its capabilities.

`rhi/GraphicsDevice.h` exposes the first subset. On the context thread,
`current_device().graphics().draw_fullscreen(...)` consumes both spans before
returning. Four fragment texture slots describe the encoder's current limit.
The GL implementation checks the ordered sampler names, dimensions, units and
required handles against the bound shader's declared layout before changing
state. Loose uniform values still use the existing shader setters. The pass
owns the reloadable shader and borrows the target, textures and shared quad.
God Rays unbinds the snapshot and depth after drawing. Aerial leaves its
bindings in place, explicitly binding an empty 3D slot in analytic mode. Both
restore the prior depth and blend enables, leave the new blend factors and
viewport, and finish on texture unit zero with the default framebuffer. The
shader reference and shared quad ID are transitional imports for slices 2–3.

1. **Device and queues.** Create on the window/render thread. Return either a
   live device and immutable capability snapshot or a classified failure. Expose
   one graphics queue supporting compute and copies first. Optional dedicated
   compute/transfer queues require measured benefit and explicit dependencies.
   Report requested/effective backend, adapter, driver, API, limits, per-format
   usages, alignments, sample counts, present modes, timestamp bits and period,
   memory budget, debug support, software status and optional-feature refusal
   reasons. Distinguish hardware support, enabled features and layer limits.
2. **Recording.** Begin frame with a slot and acquired image. A single-writer
   encoder records debug regions, barriers, rendering scopes, pipeline and
   descriptor binds, viewport/scissor, draws, dispatches, copies and queries.
   Finish once. Submit ordered lists with waits, signal completion values and
   return a submission token. GL executes eagerly on the current context. Keep
   existing stage order, early exits, first-use attribution and frozen replay.
   No new worker recording, frame graph reordering or per-draw allocation.
3. **Resources.** Describe buffers by size, usage, memory class and stride.
   Textures carry dimension, extent, format/color space, mip/layer/sample counts
   and usages. Separate immutable sampler filtering, wrap, comparison and border
   state from typed views selecting aspect, mip/layer or byte range. Check
   bounds, alignment, supported formats and alias conflicts. Registry-owned
   persistent/history resources and frame transients are distinct from borrowed
   imports. Replace legacy names incrementally with device/slot/generation IDs.
   Reject stale and cross-device access. Retire owned objects and dependent
   descriptors after the last queue token, release views before storage and
   never delete imports. Resize invalidates history and rebuilds attachments.
4. **Bindings and pipelines.** Immutable layouts specify set, binding, type,
   count, stage visibility and required or optional status. Validate missing,
   duplicate, out-of-range and dimension/type mismatches before submission.
   Map sets to disjoint per-class GL slots, Vulkan sets or D3D12 root tables.
   Write per-frame ranges only after retirement. Pipeline keys include shader
   hashes and entry points, defines, layout revision, vertex input, topology,
   raster, depth/stencil, blend, attachment formats and samples. Keep GL program
   binaries separate from device-native PSO caches. Key the latter by backend,
   adapter, driver and API cache identity too. Reject corrupt or stale entries,
   rebuild from source and publish atomically within a byte budget.
5. **Rendering and hazards.** Declare attachment views, extent, load, clear,
   store, resolve and read-only depth. GL binds the existing FBO and preserves
   inherited state. Vulkan can use dynamic rendering and D3D12 can bind render
   targets directly. Maintain lower-left GL semantics, zero-to-one reversed
   camera depth, conventional shadow depth, winding and sRGB conversions.
   Normalize viewport orientation once per backend. Track stage, access,
   layout and queue owner per range. Encode transitions for attachment to
   sampled, storage write to indirect/vertex read, each Hi-Z mip, transfer,
   readback and present. Map to precise GL memory barriers/fences, Vulkan
   synchronization2 or D3D12 transitions/UAV barriers. Require release/acquire
   plus queue waits on ownership changes. Never sample a live writable target.
6. **Presentation and failure.** Use [GLFW surfaces](https://www.glfw.org/docs/latest/vulkan_guide.html)
   and query [WSI](https://docs.vulkan.org/spec/latest/chapters/VK_KHR_surface/wsi.html)
   formats, color spaces, present support and modes. Match the current swap
   interval where possible. Bound frames in flight, wait for image acquisition,
   signal render completion before present and recycle present semaphores only
   after consumption. Skip zero extent, rebuild on out-of-date, schedule refresh
   on suboptimal and reconstruct a lost surface. Device loss stops submissions,
   drops pending samples, logs the cause and invalidates device generations.
   Rebuild resources from CPU descriptions. On initialization failure or failed
   recovery, tear down safely and retry once with a fresh GL window/context
   and restored UI/input bindings. Never wait forever on a lost fence. If GL
   also fails, stop with both diagnostics. Activate selection only after tested
   fallback. A request cannot silently masquerade as the effective API.

Keeping GL costs a second program/cache path, driver and state testing, duplicate
resource-transition mappings, GL-specific window recreation and parity checks on
every change. Keep one pass implementation and asset inventory. Avoid new
GL-only features. Retirement needs an owner decision following measured coverage,
failure telemetry and a supported recovery alternative.

### Timing and debug continuity

Preserve the pass IDs, debug hierarchy, object names and CSV/JSON contracts of
the [GPU capture recipe](gpu-capture-recipe.md), including `god_rays` and
`aerial`. Keep CPU submission and GPU elapsed clocks separate. Timestamp the same
boundaries with a four-presentation ring keyed by presentation and attribution
frame. Read only ready results without waiting. Reject unusable pairs and handle
valid counter width and wrap. Disabled timing issues no queries. Software or
unsupported gives `unavailable`, late slots give `dropped`. Exclude missing
values from p50/p99. Never synthesize zero.

GL keeps `BenchmarkGpuQueries` and KHR_debug. For Vulkan use
[query pools and timestampPeriod](https://docs.vulkan.org/spec/latest/chapters/queries.html),
queue valid bits, availability and [debug-utils labels](https://docs.vulkan.org/refpages/latest/refpages/source/VK_EXT_debug_utils.html).
For D3D12 resolve timestamp heaps to readback memory, wait for completion before
CPU access and convert with [per-queue frequency](https://learn.microsoft.com/en-us/windows/win32/direct3d12/timing).
Use [PIX events](https://learn.microsoft.com/en-us/windows/pix/winpixeventruntime/winpixeventruntime-overview)
and object names. Diligent would use [timestamp/duration queries](https://github.com/DiligentGraphics/DiligentCore/blob/master/Graphics/GraphicsEngine/interface/Query.h)
and context debug groups. Verify actual capture visibility. Never subtract
timestamps across queues. Add the selected API recipe with the first measured
frame, including marker inspection and unsupported capture tests.

## Shader build and UI

There are **61 desktop GLSL 450 core stages** in `res/shaders/` (22 vertex,
32 fragment, six compute and one geometry), two shared GLSL inputs and two
separate HLSL reflection pilots. The embedded RmlUi shaders are additional.
Keep the desktop compile/link gate in `tools/ci/compile_shaders.py` and
runtime reflection, including reload rollback. The existing Slang pilot is
useful comparison evidence only.

1. Extend the explicit inventory with an entry point, interface locations,
   layout ID, target environments and permutations per program. Use the same
   include expansion, generated constants, define insertion, stage pairing and
   source map as runtime. Cover diagnostic IDs, ladder, their valid combinations,
   feedback varyings, compute and geometry. Inventory embedded shaders before
   extraction. Unknown files, missing variants, stage link failures and stale
   exceptions fail the gate. Keep the legacy `magical_particles.geom` link
   check distinct from the live instanced vertex/fragment pair. Test corner
   generation with nonzero base vertex and instance offsets when mapping
   `gl_VertexID` to `gl_VertexIndex`. Check `gl_FragCoord` orientation with
   asymmetric motion, jitter and reprojection fixtures.
2. Add a build-only [glslang](https://github.com/KhronosGroup/glslang) tool and
   matched [SPIRV-Tools](https://github.com/KhronosGroup/SPIRV-Tools) and headers
   with reviewed immutable revisions, checksums, license records and offline
   source delivery in the vendor build. Record tool identities in artifacts.
   Compile migrated variants with `-V --target-env vulkan1.3`, run
   `spirv-val --target-env vulkan1.3`, and keep GL validation in desktop mode.
   Do not require GL SPIR-V ingestion on 4.5.
3. Define explicit locations and set/binding pairs. Set 0 holds frame/view
   data, 1 pass inputs and outputs, 2 material textures and samplers, 3 draw
   data. Use a shared manifest for explicit GL binding remaps and Vulkan
   declarations. For God Rays reserve set 1 bindings 0 and 1 for scene and
   depth, 2 for a `std140` block with sun UV at byte 0, visibility at 8,
   strength at 12. Move loose non-opaque uniforms to generated blocks one
   program at a time. Populate defaults explicitly, including shader-only fog
   initializers. Pin matrix major order, 32-bit boolean representation, padding
   and [block offsets](https://docs.vulkan.org/guide/latest/shader_memory_layout.html)
   with static assertions. Align dynamic ranges to device limits.
   Use `std430` for storage and keep push constants optional.
4. Reflect SPIR-V with pinned [SPIRV-Cross](https://github.com/KhronosGroup/SPIRV-Cross)
   into a GL-free schema. Compare stage IO, resource class, dimension, array
   size, set, binding, block size, offsets, strides and outputs with
   `PassShaderLayouts`, host ABI and linked GL reflection. Require active
   coverage or an explicit optional declaration. Add negative mutations for
   dimension, binding and padding. For D3D12 additionally translate to HLSL,
   remap registers/spaces and samplers, compile and validate DXIL with
   [DXC](https://github.com/microsoft/DirectXShaderCompiler) and compare
   reflection before adoption. Budget for translation exceptions.
5. Cache modules by expanded bytes, defines, stage, entry point, compiler and
   validator versions, flags, target and layout hash. Rebuild on mismatch and
   replace only whole validated pipelines at a frame boundary. Preserve the
   last good generation on bad edits. Test cold, warm, corrupt and changed
   include cases separately from `ProgramBinaryCache`.

Keep RmlUi's `RenderInterface` callbacks, input plumbing and ownership. In
`ui/gl3/RmlUi_Renderer_GL3.cpp` preserve upstream notices while moving geometry,
uploads and texture releases to typed registry slots. Translate the existing
transform, viewport offset and flipped scissor once. Preserve premultiplied
blending, stencil clip operations, nested layers, MSAA resolves, gradients,
filter cache, blur ping-pong, masks and failure behavior. Rebuild size-dependent
targets on resize, retire uploads after use and redraw fonts and textures after
reset. Use equivalent shader variants for the embedded GL 330 strings. Keep the
UI after scene reconstruction at output resolution, with the same debug group
and timing. Cover menu/HUD, clipping, DPI, filters and transparent compositing.
Migrate the separate ImGui debug adapter and preview hosts before any backend
switch.

## Verification and landing order

For every GL restructuring change build parent and candidate with the same
compiler, flags, assets and Mesa version. Under Xvfb with `-noreset` and
`LIBGL_ALWAYS_SOFTWARE=1`, verify llvmpipe, run `ShaderSceneSoftwareGl` with
`LUMINUMBRA_SHADER_SCENES=ON` and a hidden-context fixture that **executes
the changed path**. Match seed, camera, extent, exposure, history, warm-up and
feature flags. Save raw attachments and compare dimensions, formats and every
byte. A disabled effect, skipped test or approximate image score cannot pass.
Include on/off, resize, internal scale, legacy/ladder and replay where relevant.
Compare state after return and GL errors. Record matching headless server smoke,
record and replay hashes, including replay of the parent stream.

For the fullscreen passes run `pass_context_test --gtest_filter=RhiFullscreen.*` under the
same Xvfb server settings. Use `--gtest_output=xml:passes.xml` in each run and
compare the renderer and the full RGBA8 readback properties (`disabled`,
`shafts`, `haze`, `occluded`, `froxel`) independently of test run times.
The first comparison uses the active fixture with the original pass objects
as the reference. Run `RawGlCallBudget` and `RawGlCallBudgetFixtures` via CTest.

Match pass IDs, order, scope counts, frame joins, ring availability and dropped
sample semantics with `RenderMeasurementGpuQueries` and attribution tests.
Repeat fixed native runs with timing off/on, report distributions and overhead
with the [measurement protocol](render-benchmark.md). Investigate regressions
against repeated baseline variability. Numeric GPU durations need real hardware.
New APIs also require a composed frame trace, approved cross-driver error bounds
per attachment, resource/queue validation, menu and HUD captures, lifecycle and
fallback injection. GL refactors retain the byte-exact rule.

`python3 -B tools/ci/check_raw_gl.py` counts lexical calls in client C/C++
sources, headers and inline files, including direct GLAD calls and entry points
passed to `AttributedGl`. Exclude only `rendering/rhi/gl/` relative to the
client. Ignore comments and literals. Count sites once in source, including
conditional branches, without expanding macros. Keep the checked-in count equal
to the measured tree and lower it with removals. History checks use the last
two revisions of the ceiling. Pass `--base-ref` with an integration revision
that contains the baseline for a full branch comparison. Source archives can
only check the shipped ceiling. Review indirection and third-party adapters
separately. The two fullscreen passes remove 43 sites for a remaining **3,607**.

Each row below includes the preceding GL checks while GL is changing. Rows with
multiple passes or subsystems are repeated **once per named pass or subsystem**,
each with a separate diff and active fixture. Paths are relative to client
rendering unless qualified. Dependencies denote prerequisites, independent
repetitions can land separately. Only row 1 is implemented here.

| Slice | Needs | Owner backend choice first | Files and work | Additional detector and acceptance |
|---|---|---|---|---|
| 1 | Existing GL | No | `rhi/`, `passes/GodRaysPass`, `passes/AerialPass`, client manifest and raw-call gate | Active additive/alpha draws, lifecycle, invalid bindings, capability and ratchet fixtures. Preserve distinct cleanup and timing scopes. |
| 2 | 1 | No | `RenderResourceRegistry`, `RenderResourceHandles`, `rhi/gl/` import and generation table, starting with lit scene | Registry ownership tests reject stale, duplicate release and foreign handles. Imports survive reset. |
| 3 | 2 | No | `Shader`, `ShaderReflection`, `PassShaderLayouts`, `ProgramBinaryCache` move GL implementations and adopt programs | Per-layout mutation, reload and cold/warm cache tests keep last good program. |
| 4 | 3 | No | `GpuFrameArena`, `AsyncReadbackRing`, `BenchmarkGpuQueries`, `GlDebugOutput`, `PassGlHelpers` one service at a time | Wrap, reuse, unavailable query and marker balance tests. No blocking reads. |
| 5 | 3, 4 | No | `FinalBlitPass`, SSAO, TAAU, lighting, sky, post and LUT draws | Scale, history reset, depth, LUT and presentation captures match. |
| 6 | 4 | No | Luminance, Hi-Z, froxel and foliage compute in dependency order | Readback, odd mip extents, storage-to-sample and indirect draw reference checks. |
| 7 | 5, 6 | No | `Mesh`, pools, shadows, G-buffer, static, foliage, impostor, plant, decal, particle, water, waterfall and glass passes | Per-pass indexed/indirect, skinning, reversed depth, blend and occlusion fixtures. Coordinate with active pass lanes. |
| 8 | 7 | No | Far upload, far draws, replay, `DebugViewPass`, terrain coverage, readback and diagnostics | Ladder coverage, ownership, replay rollback and inspector outputs match. |
| 9 | 3, 4, 5 | No | RmlUi geometry, textures, clipping, layers, filters, then ImGui and previews | UI smoke captures, resize, nested clip, filter and viewport tests. |
| 10 | 8, 9 | No | Remaining `RenderPipeline` stages, loading, asset, QA, startup, window and presentation adapters | Ratchet reaches zero, complete GL scene/UI, fallback seam and teardown tested. |
| 11 | 3, 10 | No | `vendor/CMakeLists.txt`, `tools/ci/compile_shaders.py`, reflection schema, then one shader family per change | Pinned offline dual compilation and ABI parity for every variant. GL uniform migration remains byte-exact. |
| 12 | 10, 11, decision and boundary review (#79) | **Yes** | Selected device factory and capability probe, then one queue and offscreen target in a private adapter | Optional build, unsupported-device injection and clean validation. No runtime selection yet. |
| 13 | 12 | **Yes** | Selected query/marker adapter, `CaptureHooks`, capture recipe, then fullscreen pipeline | First recorded draw has named markers, correct timestamps and truthful capture status (#1414). |
| 14 | 13 | **Yes** | Selected resource, descriptor, barrier, compute and indexed command implementations in separate changes | Replay each migrated fixture, validate hazards, compare attachments and per-pass evidence. |
| 15 | 14 | **Yes** | Swapchain, resize, device loss, UI restore and selector in that order | Inject failures and verify single GL retry, composed scene/UI trace and no SDK dependency. |
| 16 | 15 | **Yes** | Qualification fixtures, capability settings and optional adapters individually | #96 hardware matrix and owner release decision before changing default. #97 and #99 require separate SDK review. |

Before registry work, authorize the next GL-only scope, confirm whether zero
legacy calls should gate the first new device, and identify the native
evidence hosts and GL support horizon. The backend choice can remain open
through shader migration. Before device implementation decide the API, minimum device floor,
whether PIX GPU capture is mandatory, the required OS and SDK combinations,
and who maintains fallback and hardware qualification.
