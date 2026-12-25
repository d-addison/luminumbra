# Production rendering backend proposal {#rendering-backend-proposal}

**Owner decision.** Diligent over Vulkan is the first production backend
planned behind Luminumbra's thin RHI. The owner approved continuing the GL-only
migration for #93. Steps 1–6 and 9 are complete. OpenGL 4.5 core remains the
shipping path. This plan covers the rendering work in #72 and the profiling
requirements in #1414.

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

The choice sets the target for step 12's device and capability work after
steps 10–11 and the #79 boundary review. GL stays the shipping default through
qualification. Changing it is a later release decision.

**Why Diligent over Vulkan on Windows and Linux?** The
goals are power (access to modern GPU features and room to tune) and modularity
(add or replace an implementation without rewriting passes). Both libraries
expose the four features below. Diligent has the lowest expected cost to a
playable frame because it supplies device and swapchain factories and we
already exercise its device creation in CI. We can reuse the command code
for D3D12 later. Native Vulkan offers more direct control and a simpler
MinGW dependency list, but no profile yet justifies building all the resource
and synchronization machinery ourselves.

### Decision table

A **first playable frame** means a running scene with input, UI and presentation
on the new path (step 15). Every choice still pays for the same GL pass, shader,
replay and UI migration. Costs below estimate **additional engineering** after
that common work. Both library options start on Vulkan. The ceiling row describes
what the team can tune. No comparative frame times or performance ceiling have
been measured. Capture support follows the actual API and host, as detailed below.

| Criterion | Diligent behind our RHI | NVRHI behind our RHI | Native Vulkan 1.3 | Native D3D12 + Vulkan |
|---|---|---|---|---|
| Engineering to first playable frame | Lowest expected. Extend the pilot and integrate bindings, window and recovery. | Medium. Reuse the library's command and resource code. Create devices and presentation ourselves. | High. Own allocation, descriptors, barriers, queues and presentation. | High for the first API, highest for both. Two shader targets and two implementations to validate. |
| Long-term performance ceiling | Tune layouts and transitions within Diligent. Deeper changes may require native calls or a library change. | Own queue setup and choose manual barriers. Library controls command translation and uploads. | Direct control of allocation, scheduling and extensions on both OSes. | Same direct control plus separate tuning per API. Maintain both paths. |
| Ray tracing and mesh shaders | Optional pipeline types for both | Ray tracing and meshlet pipelines | KHR ray tracing and EXT mesh shaders | DXR and mesh shader tiers on D3D12, Vulkan extensions on Vulkan |
| Async compute and bindless | Multiple queue contexts and indexed resource arrays | Optional compute queue and bindless descriptor tables | Compute queues and descriptor indexing | D3D12 compute queue and descriptor heaps, plus the Vulkan path |
| Debugging and GPU capture | RenderDoc and Nsight. PIX only with D3D12 enabled later. | RenderDoc and Nsight. PIX only on the D3D12 path. | RenderDoc and Nsight, no PIX GPU capture. | RenderDoc and Nsight on both, PIX on D3D12. |
| Windows MinGW / MSYS2 risk | Medium for static Vulkan with existing workarounds. High for D3D12. | Elevated for Vulkan without a UCRT64 build here. High for D3D12. | Lower. UCRT64 packages headers and loader. | High. Also prove DirectX headers, linking, DXIL tools and deployment. |
| Adding a second backend | Reuse pipeline and command code for D3D12. Add DXIL, window integration and qualification. | Reuse command and binding code for D3D12. Add device, DXGI, DXIL and qualification. | A second API needs a full adapter. Share passes, layouts and fixtures. | Both APIs funded up front. A third still needs an adapter. |

NVRHI is attractive if we need to control native device and queue creation
while sharing command code across APIs. If PIX GPU capture becomes essential,
prioritize Windows D3D12 through the chosen library. Reserve a native Vulkan
or D3D12 prototype for a required integration the library cannot support or a
bottleneck isolated by repeated traces. Compare it on the same device with
the same assets, quality, pass markers and [measurement protocol](render-benchmark.md)
before funding a second implementation.

### Alternatives and support matrix

Primary sources reviewed 2026-12-14. The links describe upstream capabilities.
The repository pin, packaged SDK, toolchain, device features, OS, driver and
actual measurements each need separate verification.

| Route | Windows | Linux native and Proton | Cost and risk for this engine |
|---|---|---|---|
| [Diligent](https://github.com/DiligentGraphics/DiligentEngine) | Vulkan first. D3D12 is available upstream but disabled here. | Native Vulkan. Exercise the Windows build separately under [Proton](https://github.com/ValveSoftware/Proton). | Reuse factory tests and the library's [device and swapchain creation](https://github.com/DiligentGraphics/DiligentCore/blob/v2.5.6/Graphics/GraphicsEngineVulkan/interface/EngineFactoryVk.h), pipeline states, resource bindings and [state transitions](https://github.com/DiligentGraphics/DiligentCore/blob/v2.5.6/Graphics/GraphicsEngine/interface/DeviceContext.h). Verify the [pinned feature flags and queues](https://github.com/DiligentGraphics/DiligentCore/blob/v2.5.6/Graphics/GraphicsEngine/interface/GraphicsTypes.h), native interop, resize and recovery before relying on them. |
| NVIDIA [NVRHI](https://github.com/NVIDIA-RTX/NVRHI/blob/648f745142a929a1a61c91799a3be1f6969bbcf8/README.md) | Vulkan 1.3 and D3D12. Older revisions included D3D11. | Native Vulkan. Qualify the Windows paths under Proton separately. | Reuse command lists, pipelines, uploads and validation. No GL backend or local pilot. Supply the native device, queues and [swapchain and image wrappers](https://github.com/NVIDIA-RTX/NVRHI/blob/648f745142a929a1a61c91799a3be1f6969bbcf8/doc/Tutorial.md) for each API. |
| Native [Vulkan](https://docs.vulkan.org/guide/latest/versions.html) | GLFW surface and Vulkan WSI | Native X11/Wayland surfaces where available. Test Windows Vulkan through Wine/Proton separately | Share one renderer. Require dynamic rendering and synchronization2, check actual features and surface support. Own descriptor pools, pipeline cache compatibility, allocation, barriers and validation. Older devices can fall back to GL. |
| Native D3D12 alone | DXGI, explicit command lists, descriptor heaps, [resource barriers](https://learn.microsoft.com/en-us/windows/win32/direct3d12/using-resource-barriers-to-synchronize-resource-states-in-direct3d-12), DXIL and PIX | Keep GL for native Linux. [vkd3d-proton](https://github.com/HansKristian-Work/vkd3d-proton) translates Windows D3D12 to Vulkan and has its own extension and driver floor | Strong Windows diagnostics. A Windows-only explicit backend splits the native baseline and adds translation-specific latency, shader and presentation qualification. |
| D3D12 alongside Vulkan | DXGI path plus Vulkan path | Vulkan native, test both Windows APIs through Proton | Covers PIX and native Linux. Two explicit device, cache, shader, query, failure and SDK paths plus GL. Justify with an essential feature or measured gap first. |

On MSYS2, UCRT64 packages the [Vulkan development tools](https://packages.msys2.org/groups/mingw-w64-ucrt-x86_64-vulkan-devel)
and [DirectX headers](https://packages.msys2.org/packages/mingw-w64-ucrt-x86_64-directx-headers).
Production linking and packaging remain unproven. Our `cmake/diligent.cmake`
forces MinGW detection under Ninja, avoids the ATL-dependent DXC path, adds
a GCC include workaround and excludes shared targets with link failures.
Start with the static Vulkan libraries and offline shaders. If the pin fails
the UCRT64 or Linux GCC build, binding or capture checks, compare the cost of
a reviewed upgrade with a native Vulkan adapter before porting more work.

#### NVRHI integration and maintenance

The revision reviewed for this study is [`648f745`](https://github.com/NVIDIA-RTX/NVRHI/commit/648f745142a929a1a61c91799a3be1f6969bbcf8).
[Donut](https://github.com/NVIDIA-RTX/Donut) illustrates how a host framework
provides window and device management. Here Luminumbra would do that work.

- **Porting GL passes.** Replace GL programs, loose uniforms and implicit texture units
  with pipeline layouts, buffers and binding sets. Port compute, indirect draws,
  readback and embedded UI shaders too. The [programming guide](https://github.com/NVIDIA-RTX/NVRHI/blob/648f745142a929a1a61c91799a3be1f6969bbcf8/doc/ProgrammingGuide.md)
  covers ray tracing and meshlet pipelines, compute queues and bindless layouts.
  Bindless tables leave resource lifetime, transitions and safe descriptor
  updates to the application.
- **State and escape hatches.** Automatic barriers operate within a command
  list. Supply entry and exit states across lists or use `keepInitialState`
  for a known round trip. Manual mode requires explicit states and
  `commitBarriers()`. A private adapter can borrow native handles with
  `getNativeObject()`. Reconcile resource states and call
  [`clearState()`](https://github.com/NVIDIA-RTX/NVRHI/blob/648f745142a929a1a61c91799a3be1f6969bbcf8/include/nvrhi/nvrhi.h)
  before resuming NVRHI recording. Clearing bindings alone cannot repair a
  missing barrier.
- **Shaders.** NVRHI accepts compiled binaries. [ShaderMake](https://github.com/NVIDIA-RTX/ShaderMake)
  can drive DXC over HLSL variants to SPIR-V for Vulkan and DXIL for D3D12.
  Match its register shifts to NVRHI's Vulkan binding offsets. First try the
  existing step 11 GLSL-to-SPIR-V plan with separate texture and sampler
  bindings. Verify reflected layouts and rendered output before budgeting
  an HLSL conversion. ShaderMake is optional.
- **Build.** Upstream lists C++17 and GCC 8, and its [CI workflow](https://github.com/NVIDIA-RTX/NVRHI/blob/648f745142a929a1a61c91799a3be1f6969bbcf8/.github/workflows/build.yml)
  builds on Ubuntu and Windows. Linux GCC has upstream support. The Windows
  job does not exercise MSYS2 MinGW. Prove a static Vulkan-only build with
  `NVRHI_WITH_DX12=OFF` on UCRT64/Ninja and Linux GCC through link and first
  draw. Check D3D12 separately against the documented Windows SDK requirement
  (10.0.22621.0 or newer) and the offline DXC toolchain.
- **Upkeep.** The [MIT license](https://github.com/NVIDIA-RTX/NVRHI/blob/648f745142a929a1a61c91799a3be1f6969bbcf8/LICENSE.txt)
  requires retaining the copyright and permission notice. Review dependencies
  separately. Updates arrive as commits, including a [June interface bump](https://github.com/NVIDIA-RTX/NVRHI/commit/c1d3f40a589b980322195a051130f005d83d4143),
  [October changes](https://github.com/NVIDIA-RTX/NVRHI/commit/2e21b39c1eddd9661cf6728b165c132412708869)
  and [D3D11 removal on November 12, 2026](https://github.com/NVIDIA-RTX/NVRHI/commit/c045162c06c48f44fb9dcaf031cce888d109415d).
  There were [no published GitHub releases](https://github.com/NVIDIA-RTX/NVRHI/releases)
  at review. Pin a commit, review API and ABI changes and rebuild consumers
  together. D3D11 would require maintaining an older revision.

#### Hardware and feature qualification

For #96 keep separate rows for each implementation and API on **NVIDIA, AMD
and Intel**, split by Windows native, Linux native (record compositor/window
system), and Windows build under Proton (record Proton and translation
versions). For each record adapter,
driver, feature bits, memory budget/peak, resolution, quality, frame and present
mode, scene/seed, UI, resize and recovery results, capture IDs, CPU/GPU p50 and
p99, drops and VRAM pressure. Include integrated as well as discrete adapters.
Currently these hardware rows are **untested**. Set tiers only after measuring
native, uninjected runs. Software raster, translated and tool-injected results have
separate labels. A vendor name never enables an optional feature.

For Vulkan check [ray tracing](https://docs.vulkan.org/guide/latest/extensions/ray_tracing.html),
[mesh shaders](https://docs.vulkan.org/refpages/latest/refpages/source/VK_EXT_mesh_shader.html),
[descriptor indexing](https://docs.vulkan.org/guide/latest/extensions/VK_EXT_descriptor_indexing.html)
and [queue families](https://docs.vulkan.org/guide/latest/queues.html) independently.
Vulkan 1.3 alone guarantees neither the full set nor concurrent execution.
For D3D12 check [DXR](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ns-d3d12-d3d12_feature_data_d3d12_options5)
and [mesh shader](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ns-d3d12-d3d12_feature_data_d3d12_options7)
tiers, [descriptor ranges](https://learn.microsoft.com/en-us/windows/win32/direct3d12/resource-binding-in-hlsl)
and [compute queue synchronization](https://learn.microsoft.com/en-us/windows/win32/direct3d12/multi-engine).
Measure actual overlap before moving work off the graphics queue.

For native Vulkan 1.3 query and enable
[dynamic rendering and synchronization2](https://docs.vulkan.org/refpages/latest/refpages/source/VkPhysicalDeviceVulkan13Features.html).
Library adapters must provide equivalent rendering and hazard handling through
their supported API. On all Vulkan paths check
[multiDrawIndirect and drawIndirectFirstInstance](https://docs.vulkan.org/refpages/latest/refpages/source/VkPhysicalDeviceFeatures.html)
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

### Pluggable backend architecture

**Select once at startup.** The client reads [`LUMIN_RHI`](engine-guide.md) before
creating the window. It recognizes `gl`/`opengl` and `vk`/`vulkan`
case-insensitively. Unknown values resolve to GL with a warning; when it is unset
the saved graphics setting decides, and that defaults to GL. A Vulkan request is
refused with its reason and falls back to GL until step 15 is done. Keep those aliases and map `vulkan` to the build's chosen Vulkan
implementation. When multiple adapters are built, extend the parser with
explicit choices such as `diligent-vulkan`, `nvrhi-vulkan`, `native-vulkan`
and `native-d3d12`. These names are proposals. Log the request, effective
implementation, API and any reason for fallback. If the requested adapter was
omitted from the build or fails to initialize, use the single GL retry below.
Switching by request requires a restart.

**Use one interface.** A client-private factory table maps a choice to one
compiled adapter and its window requirements. Only the selected adapter owns
the active device, queues, resource table, caches and presentation. Include
the implementation and its version in cache keys and benchmark records so
two Vulkan adapters cannot be confused. Passes submit the same typed
resources, layouts and intended reads and writes through
`Device` and `CommandEncoder`. For example, the same God Rays draw becomes
a Diligent pipeline and resource binding on a device context, an NVRHI
pipeline and binding set on a command list, or a Vulkan pipeline and descriptor
sets on a native command buffer. Each implementation translates hazards once.
When the library tracks transitions, the adapter supplies boundary states and
queue dependencies and avoids issuing duplicate barriers.

**Negotiate per device.** Check surface support, formats, limits and required
raster, compute and copy operations. For Diligent compare advertised adapter
features with those enabled on the created device. For NVRHI check the native
device and queues we supply, then call `queryFeatureSupport` on the wrapper.
Native Vulkan queries physical device features and queue families before
enabling the requested subset. D3D12 checks feature tiers. Reject a missing
requirement with a reason. Publish optional capabilities only where the
device, adapter and shaders all support them. The renderer can fall back to
raster, indexed draws, bounded bindings or one queue when ray tracing, mesh
shaders, bindless or async compute are unavailable. Passes use capabilities
for these choices. Reserve backend identity for diagnostics.

**Keep native calls private.** Only the backend and its SDK or capture bridges
may touch native objects under the bounded borrowing rules above. For example,
obtain a [Diligent Vulkan command buffer](https://github.com/DiligentGraphics/DiligentCore/blob/v2.5.6/Graphics/GraphicsEngineVulkan/interface/DeviceContextVk.h)
for each call, invalidate changed bindings with `InvalidateState()` and rebind
before resuming. Return resources in agreed states or update the tracker.
Keep library headers and object types, native handles, driver heap indices,
API state enums and backend switches out of passes, UI and shared engine
code. To add a backend, implement the contract in a private adapter,
register its factory and run the same fixtures against the unchanged passes.

### Device and command contract

`rhi/GraphicsDevice.h` exposes the first subset. On the context thread,
`current_device().graphics().draw_fullscreen(...)` consumes both spans before
returning. The GL encoder supports 16 fragment texture slots.
The GL implementation checks the ordered sampler names, dimensions, units and
required handles against the bound shader's declared layout before changing
state. Loose uniform values still use the existing shader setters. The pass
owns the reloadable shader and borrows the target, textures and shared quad.
God Rays unbinds the snapshot and depth after drawing. Aerial leaves its
bindings in place, explicitly binding an empty 3D slot in analytic mode. Both
restore the prior depth and blend enables, leave the new blend factors and
viewport, and finish on texture unit zero with the default framebuffer.

Step 2 routes the lit target, color, opaque snapshot and shared depth through
typed registry handles. The two fullscreen draws also use checked handles for
the G-buffer depth, borrowed lookup tables, volume and quad. The GL adapter
resolves device, slot, generation, kind and sampled dimension before issuing
commands. A successful resize publishes new generations together. Allocation
failure leaves the previous group live. On context reset the registry retires
owned targets before their attachments and invalidates every handle. Borrowed
objects stay with their owners and can be imported again with fresh handles.
Direct GL passes still use the legacy bindings in `rhi/gl/LegacyResources.h`
until their respective migration steps.

Step 3 gives each graphics or compute program a move-only `Rhi::Program`
owner. The fullscreen commands borrow a `ProgramHandle`. The immediate GL
adapter checks its device, slot, kind and generation before changing state.
It keeps the native program, first-use state, uniform locations, reflection
and declared layout together. A successful reload retires the old handle.
A failed compile, link or layout check leaves the live generation intact.
Both source links and binary hits go through the same layout checks. The GL
cache rejects damaged or incompatible entries and retries from source.
The key, file format and cache counters are unchanged.

Pass declarations and reflection share engine sampler types. The GL adapter
translates native types and performs the driver queries. Unmigrated direct
bindings can still borrow names through `Shader::Id()` and use compute
parameter locations. These are temporary until the corresponding pass moves
to the encoder. Shader compilation still uses the existing runtime sources.

Step 4 moves uploads, asynchronous readbacks, timestamps, driver diagnostics
and pass markers behind the RHI. The GL adapter owns mappings, fences and
query objects. Arena allocations carry checked buffer handles. Legacy passes
lend a buffer and its byte extent for each copy. The ring rejects retired
handles and invalid ranges, and never publishes a partial submission.
Both storage paths poll fences with zero timeout. A missing fence cannot
authorize reuse. A busy arena can use bounded overflow storage, while a busy
readback ring skips the submission. The same-frame sky LUT caller still
has its own bounded polling deadline for capture and replay. Its publication
policy is independent of the ring.

`BenchmarkGpuQueries` and pass timing use checked timestamp handles. Each
endpoint must be ready before the adapter caches its value. A late benchmark
sample stays unavailable at checkpoint, wrap or shutdown. Presentation
timing retains the existing dropped and unsupported statuses. Scoped markers
keep the same names and timing callbacks even without driver debug support.
Direct GL passes still use a temporary native label bridge. The UI adapter now owns its labels.
The standalone static preview links the same marker and label implementation.

Step 5 adds checked draws for the sky cube and fullscreen geometry, including
the reduced-resolution cloud composite. The pass supplies the target, extent,
geometry, program, ordered textures and state. The encoder consumes all
parameters in the call, including indexed lighting values. It validates sparse
texture units, view dimensions and handle generations before binding or
clearing. The window is an explicit presentation destination. A retired
preview target cannot redirect a blit or a graded draw to the window.

The deferred draw can copy reversed-Z depth and write a second diagnostic
attachment. TAAU resolves at output size, then copies to the internal lighting
extent with nearest filtering. Only an accepted live resolve advances history.
The final blit retains linear scaling. The post draw samples the same scene and
3D look LUT. SSAO noise, the environment BRDF and the look LUT use registry
storage. Sky scattering LUT generation stays on the existing compute path.
Pass timers still bracket the same work in the pipeline.

Step 6 adds a checked compute dispatch to the encoder, with a GL adapter for
luminance metering, Hi-Z reduction, froxel injection and integration, and
the foliage count, prefix and emit queries. A dispatch declares its samplers,
storage images, buffers and constants in a layout that must cover each linked
input exactly once. It names the next use of every written resource. A
rejected dispatch leaves bindings, counters and the command stream untouched.
Storage images and buffers are owned by the adapter. A fullscreen draw can
sample a compute-owned image when the registry has no entry for it, which is how
the froxel volumes reach aerial rendering and capture.

Luminance copies the reduction into the asynchronous ring. Hi-Z exposes each
written mip to the next reduction, including odd edge texels. It stays off
by default. Froxel injection makes the scatter volume visible to integration,
which makes its output visible to sampling. Foliage counts groups, scans
three times and emits blades in order. The final barrier covers vertex fetch,
indirect arguments, storage and copies. Benchmark windows snapshot their own
command counts asynchronously and reject an unavailable result at reporting.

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
6. **Presentation and failure.** For Vulkan use [GLFW surfaces](https://www.glfw.org/docs/latest/vulkan_guide.html)
   or the library's window bridge and query [WSI](https://docs.vulkan.org/spec/latest/chapters/VK_KHR_surface/wsi.html)
   formats, color spaces, present support and modes. Check the equivalent DXGI
   settings on D3D12. Match the current swap interval where possible.
   Bound frames in flight, wait for image acquisition,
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
and object names. Diligent would use [timestamp/duration queries](https://github.com/DiligentGraphics/DiligentCore/blob/v2.5.6/Graphics/GraphicsEngine/interface/Query.h)
and context debug groups. For NVRHI use command list markers and
[timer queries](https://github.com/NVIDIA-RTX/NVRHI/blob/648f745142a929a1a61c91799a3be1f6969bbcf8/doc/ProgrammingGuide.md).
Poll before reading since `getTimerQueryTime()` can block, then reset before
reuse. Verify actual capture visibility. Never subtract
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
3. Define explicit locations and logical set/binding pairs. Set 0 holds frame/view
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
   dimension, binding and padding. For a D3D12 adapter additionally translate to HLSL,
   remap registers/spaces and samplers, compile and validate DXIL with
   [DXC](https://github.com/microsoft/DirectXShaderCompiler) and compare
   reflection before adoption. Budget for translation exceptions.
5. Cache modules by expanded bytes, defines, stage, entry point, compiler and
   validator versions, flags, target and layout hash. Rebuild on mismatch and
   replace only whole validated pipelines at a frame boundary. Preserve the
   last good generation on bad edits. Test cold, warm, corrupt and changed
   include cases separately from `ProgramBinaryCache`.

### What was built instead {#rhi-shader-departure}

The Vulkan backend departs from items 2–5 above. **The rewriter stays, and the uniform
migration was not done.** The OpenGL shader files still declare loose uniforms, and no byte
of them changed. `VulkanGlsl` still turns each OpenGL text into Vulkan GLSL, with sets,
bindings and a uniform block of its own, while the game runs.

What moved to the build is the compilation. `luminumbra_vulkan_modules` puts every text
together as the client does: the programs and variants of `tools/ci/shader_programs.json`,
the terrain culling variants, the foliage measurements, and the shaders embedded in C++. It
rewrites each text, compiles it with the glslang inside the pinned DiligentCore, validates it
with that copy of SPIRV-Tools for Vulkan 1.1, and writes `bin/vulkan.modules`. The key of a
module is the SHA-256 of its stage and rewritten text, so a module never stands in for a
shader that has changed.

- **Reason:** a uniform block in the shared sources changes the program that OpenGL
  compiles, and OpenGL has to stay unchanged until parity is proven. The tests against OpenGL
  already cover the rewriter for each family. Two hand-kept declarations of each uniform
  would add a way to differ and remove none.
- **Cost:** the client still carries the rewriter and hashes each text when it loads. The
  rewriter chooses the bindings, so no reviewed file lists them.
- **Stale file:** the CTest `RhiVulkanModuleFile.MatchesTheShaders` compares the file with
  the shader sources. It names each text that is new, changed or gone.
- **Missing module:** a developer build compiles the shader in play and logs a warning with
  its name. A packaged build (`LUMINUMBRA_PACKAGED_RUNTIME`), or any build with
  `LUMIN_VULKAN_MODULES=require`, refuses it. Without a usable file Vulkan does not start
  there, and the client logs the reason and uses OpenGL. Packaging fails if the file is absent.
- **Releases:** the release workflow does not set `LUMINUMBRA_ENABLE_DILIGENT`, so a
  released game has no Vulkan backend and no module file today.

The rest of the original plan, a block per program shared by both backends, can start when
OpenGL no longer has to stay byte-exact.

Step 11 keeps the same GL and Vulkan artifacts for all choices. Validate the
chosen adapter's physical bindings against the logical manifest in steps 12–13.
Diligent accepts [SPIR-V bytecode](https://github.com/DiligentGraphics/DiligentCore/blob/v2.5.6/Graphics/GraphicsEngine/interface/Shader.h)
and can [remap bindings at pipeline creation](https://github.com/DiligentGraphics/DiligentCore/blob/v2.5.6/Graphics/GraphicsEngineVulkan/src/PipelineStateVkImpl.cpp).
Check the resulting signature. For NVRHI check register offsets and sampler
separation. For native Vulkan use the declared sets directly. Only a D3D12
target needs the DXIL step. Keep all remaps private to the adapter and shader
tools so one pass layout drives every path.

Step 9 keeps RmlUi's `RenderInterface` callbacks and filter cache in
`ui/gl3/RmlUi_Renderer_GL3.cpp`. Each callback token identifies geometry
or a texture retained by an `Rhi::Ui::Canvas`. The adapter checks the buffer, geometry, program,
target and sampled handles before indexed submission. Geometry outlives a
frame, so it uses the frame service's buffer handles with dedicated storage.
The release callbacks retire those handles. The embedded GL 330 stages and
uniform locations live in `rhi/gl/UiPrograms.cpp`. The system and file
interfaces no longer include a second renderer.

The callback converts top-left scissor bounds once. Layers share stencil,
resolve MSAA before sampling, and retain premultiplied blending, gradient
stops, blur, color matrices, drop shadows and masks. A failed layer balances
its push and pop without drawing into its parent. Resize releases the layer
stack and its postprocess targets. The `rml_ui` group and UI timing stay
after scene reconstruction at output resolution. A context reset must
rebuild fonts and textures and redraw the menu and HUD at the current DPI.

`rhi/ImGuiBackend.h` isolates the pinned ImGui renderer. The GL adapter
borrows the diagnostic snapshot and zoom images from `DebugViewPass`
for the current frame. `rhi/PreviewImage.h` owns the terrain slice, world
preview and cached menu backdrop through separate registries. A successful
world preview resize replaces color, depth and framebuffer together.
Only the adapter resolves the legacy offscreen destination for
`RenderPipeline`. Backdrop capture and restore are GPU copies.

## Verification and landing order {#rhi-verification-and-landing}

Use the [implementation batches for steps 7, 8, 10 and 11](@ref rhi-steps-7-11-tasks)
for the parallel tooling work, per-pass evidence and step 12 handoff.
The owner has signed off on steps 12–16. The technical prerequisites remain,
including the #79 boundary review for step 12 and #96 for step 16.
Native correctness and visual checks remain in scope. Native timing,
profiling and performance comparisons move to v0.8.0.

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

For step 5 use `--gtest_filter='RhiFullscreen.*:RhiDraw.*'` with the same
fixture on each revision. Run
`python3 -B test/rendering/compare_rhi_draws.py reference.xml candidate.xml`
to check the renderer and all named attachments. Each new value records
dimensions, format, component type and the full byte string. Cover all four AO qualities and
blurs, accumulation and reset at unequal internal and output sizes, copied
depth, lighting, analytic and LUT sky, weather, lightning, reduced clouds,
window presentation, scaled preview and both identity and graded look LUTs.
Retire and reimport the same native object to check that old handles refuse
submission before changing bindings, counters or history.

For step 6 run `rhi_compute_test` and `hiz_pyramid_test` under the same Xvfb
settings. They cover luminance readback, odd mip extents, froxel injection and
integration, the foliage prefix command and blade order, layouts that miss or
repeat a linked input, and invalid bindings that must leave state untouched.

For step 9 run `ui_smoke_test` with
`--gtest_filter='UiSmokeTest.Captures*:RhiUi.*:RmlRendererLayerFailure.*'`
and a separate XML output per build. Use the step 5 fixtures with their
original renderer bindings as the reference. Copy the `screenshots/` directory
from `test-artifacts/ui/` beside each run's XML. Run
`python3 -B test/rendering/compare_rhi_draws.py --ui ref/ui.xml new/ui.xml`
to compare ten PNGs, ten layout sidecars and seven RGBA8 attachments byte
for byte, including the scaled ImGui viewport.
The clipping fixture combines scissor, set, intersection and inverse stencil.
Also run the world preview and CPU-only developer console tests.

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
separately. The two fullscreen passes removed 43 sites in step 1, leaving
**3,607**. Moving the 41 registry storage calls into `rhi/gl/` in step 2
left **3,566** across 58 files. Step 3 removes 142 more sites from the
census, leaving **3,424** across 56 files. Integration removed 6 hot query
sites, leaving **3,418**. Step 4 removes another 89 sites, leaving **3,329**
across 51 files. Step 5 removes 321 more sites, leaving **3,008** across
46 files. Step 6 removes 77 sites from the step 4 tree, leaving **3,252**.
The integration of steps 5 and 6 leaves **2,931** across 43 files, after routing
the software-renderer probe through the timestamp backend. Step 6.5 then removes
the 76 foliage sites, leaving **2,855** across 43 files. Step 9 removes the two RmlUi
renderers, the terrain viewer and world preview, and menu backdrop storage and
copies, leaving **2,456** across 39 files.

Each row below includes the preceding GL checks while GL is changing. Rows with
multiple passes or subsystems are repeated **once per named pass or subsystem**,
each with a separate diff and active fixture. Paths are relative to client
rendering unless qualified. Dependencies denote prerequisites, independent
repetitions can land separately. Rows 1–10 are implemented: no raw GL call is left
outside `rhi/gl/`. Row 11 is partial: the
[build compiles every Vulkan shader](#rhi-shader-departure), but no uniform was migrated.

Rows 12–14 exist behind `LUMINUMBRA_ENABLE_DILIGENT`, in
`src/luminumbra_client/rendering/rhi/diligent/`. OpenGL stays the default. With
`LUMIN_RHI=vulkan` the client runs on Vulkan. If it cannot, it logs why and uses OpenGL:

- Row 12 is implemented. `DeviceProbe` judges adapters and `DeviceVk` creates one
  headless device with one graphics queue. The tests fail on any message from the
  Khronos validation layer.
- Row 13 is implemented. `FrameProfiler` feeds `GpuTimestamps` to the shared profiling
  session, and `CaptureHooks` marks the frames that `docs/gpu-capture-recipe.md` captures.
- Row 14 is implemented, and checked on a software driver only. Compute, occlusion,
  lighting, sky, temporal, G-buffer, terrain,
  shadow, foliage, far world, static, water, particle, glass, decal, atlas, post and UI
  commands run on Vulkan. Each family has a test against OpenGL. Terrain and
  far tiles that the depth pyramid hides are culled there too, and `LUMIN_HIZ_STATS` counts
  their triangles. The vertex stage reports where sampled plants put their vertices,
  where OpenGL uses transform feedback. Diagnostic captures work. The geometry stage of the
  particles, which only a test switches on, is refused. The debug views, the parity and
  coverage captures, the far world replay, and reading uniforms back for the benchmark
  report and the debug panel also run on Vulkan, each with a test. The client comparison
  with a software driver uses the legacy distant land, so the ladder terrain still needs a
  run on a card. No scene compares a filled HUD: `noon-hud` shows only the version badge.
- Row 15 is partial. `Window` shows an image through a swap chain, follows the size of
  the window and waits while it is minimized. The client reads
  the backend request, and `Startup` already retries once with OpenGL and restores the
  UI and input. A lost device stops submissions, hands out no pending sample and never
  starts a wait. The client then saves, leaves and starts itself again on OpenGL, once,
  because OpenGL reports no loss. Captures and hidden runs end with an error instead.
  `PassResources` gives compute and graphics programs, storage images and buffers, and
  the textures, depth buffers and targets of the resource registry to the Vulkan device
  when it is the one in use. It also takes float uploads, clears the transparency masks and
  holds the screen quads, the sky dome, the meshes of the terrain and the water, and the
  scene textures: terrain, models, characters, materials and fields. The sky tables and the
  readback ring also live there. So do the baked atlases of distant trees and the far
  terrain driver. Nothing in production uses the per-frame arena, which stays on OpenGL.
- Row 16 is partial. Capability reports, the vendor list and the qualification fixture
  `tools/qualify/native_backend.py` exist. No card has a recorded run, and the fixture's
  image limits wait for approval.
- `VulkanGlsl` rewrites the OpenGL sources in memory. The modules of row 11 are compiled
  from its output, so it stays.

A result on a software driver does not stand in for a hardware run.
`docs/gpu-hardware-run.md` describes that run. A vendor without a recorded run is
**untested**.

| Step | Needs | Owner backend choice first | Files and work | Additional detector and acceptance |
|---|---|---|---|---|
| 1 | Existing GL | No | `rhi/`, `passes/GodRaysPass`, `passes/AerialPass`, client manifest and raw-call gate | Active additive/alpha draws, lifecycle, invalid bindings, capability and ratchet fixtures. Preserve distinct cleanup and timing scopes. |
| 2 | 1 | No | `RenderResourceRegistry`, `RenderResourceHandles`, `rhi/gl/` import and generation table, starting with lit scene | Registry ownership tests reject stale, duplicate release and foreign handles. Imports survive reset. |
| 3 | 2 | No | `Shader`, `ShaderReflection`, `PassShaderLayouts`, `ProgramBinaryCache` move GL implementations and adopt programs | Per-layout mutation, reload and cold/warm cache tests keep last good program. |
| 4 | 3 | No | `GpuFrameArena`, `AsyncReadbackRing`, `BenchmarkGpuQueries`, `GlDebugOutput`, `PassGlHelpers` one service at a time | Wrap, reuse, unavailable query and marker balance tests. No blocking reads. |
| 5 | 3, 4 | No | `FinalBlitPass`, SSAO, TAAU, lighting, sky, post and LUT draws | Scale, history reset, depth, LUT and presentation captures match. |
| 6 | 4 | No | `rhi/Compute.h`, GL adapter, luminance, Hi-Z, froxel and foliage compute | Compare asynchronous readbacks, odd mip edges, storage-to-sample barriers, blade order and all indirect command words. |
| 7 | 5, 6 | No | `Mesh`, pools, shadows, G-buffer, static, foliage, impostor, plant, decal, particle, water, waterfall and glass passes | Per-pass indexed/indirect, skinning, reversed depth, blend and occlusion fixtures. Coordinate with active pass lanes. |
| 8 | 7 | No | Far upload, far draws, replay, `DebugViewPass`, terrain coverage, readback and diagnostics | Ladder coverage, ownership, replay rollback and inspector outputs match. |
| 9 | 3, 4, 5 | No | RmlUi geometry, textures, clipping, layers, filters, then ImGui and previews | GL complete. UI smoke, resize, nested clip, filters, masks and viewport captures match step 5. |
| 10 | 8, 9 | No | Remaining `RenderPipeline` stages, loading, asset, QA, startup, window and presentation adapters | Ratchet reaches zero, complete GL scene/UI, fallback seam and teardown tested. |
| 11 | 3, 10 | No | `vendor/CMakeLists.txt`, `tools/ci/compile_shaders.py`, reflection schema, then one shader family per change | Pinned offline dual compilation and ABI parity for every variant. GL uniform migration remains byte-exact. |
| 12 | 10, 11, decision and boundary review (#79) | **Yes** | Selected device factory and capability probe, then one queue and offscreen target in a private adapter | Optional build, unsupported-device injection and clean validation. No runtime selection yet. |
| 13 | 12 | **Yes** | Selected query/marker adapter, `CaptureHooks`, capture recipe, then fullscreen pipeline | First recorded draw has named markers, correct timestamps and truthful capture status (#1414). |
| 14 | 13 | **Yes** | Selected resource, descriptor, barrier, compute and indexed command implementations in separate changes | Replay each migrated fixture, validate hazards, compare attachments and per-pass evidence. |
| 15 | 14 | **Yes** | Swapchain, resize, device loss, UI restore and selector in that order | Inject failures and verify single GL retry, composed scene/UI trace and no SDK dependency. |
| 16 | 15 | **Yes** | Qualification fixtures, capability settings and optional adapters individually | #96 hardware matrix and owner release decision before changing default. #97 and #99 require separate SDK review. |

### How the choice changes the steps

**Steps 1–11 stay common.** Finish the GL work in 1–10, including the zero
raw-call gate, then the shared shader inventory and validation in 11.
The table below shows what changes in steps 12–16. The dependencies and
acceptance criteria above still apply.

| First implementation | 12–13 — device and first measured draw | 14–15 — commands and playable frame | 16 — qualification |
|---|---|---|---|
| Diligent over Vulkan | Prove the static build, retain the device and context, check shader remaps, queries and debug groups. | Map layouts to resource signatures, use context transitions and integrate the Vulkan swapchain factory, recovery and selection. | Qualify the pinned library on Vulkan. Adding D3D12 later needs its own build, DXIL and API checks. |
| NVRHI over Vulkan | Pin NVRHI, create the native device and queues, wrap them, verify bindings, timers and markers. | Map binding sets and per-list states, create the swapchain and wrap its images, synchronize present and restore after loss. | Qualify the library and host integration together, including lifetime and queue validation. |
| Native Vulkan 1.3 | Create the device, validation, query pools, labels and first SPIR-V pipeline directly. | Implement allocation, descriptors, synchronization2, recording, WSI and recovery. | Qualify Vulkan across both OSes and inspect native traces. |
| Native D3D12 + Vulkan | Run 12–13 per API. Add DXIL reflection, root signatures, timestamp heaps and PIX events for D3D12. | Run 14–15 per API. Add D3D12 heaps, barriers, fences, DXGI and device removal handling alongside Vulkan. | Run both matrices, including separate Windows and Proton evidence and D3D12 PIX capture. |

For a later implementation repeat 12–16 behind the same contract, reusing the
pass fixtures and extending step 11's tooling only for new shader targets.
Choosing the first implementation leaves SDK adoption and GL retirement open.
