# OpenGL GPU capture recipe (issue #1413)

This recipe collects GPU-side evidence for the OpenGL client on the Windows host.
Use RenderDoc or Nsight Graphics for GPU work. PIX cannot capture OpenGL GPU work.
CPU timing in PIX is a separate capture, tracked by issue #1409.

## Scene and run settings

Use the fixed-view scenario and measurement rules in [render benchmarks](render-benchmark.md)
and the concrete commands in [visual baselines](visual-baselines.md). The baseline
pose is `(8,56,8)`, yaw `35`, pitch `-6`. A representative heavy view must actually
contain dense foliage, far LOD and water. Inspect the image, record the world seed,
preset and camera pose, and move to a qualifying view if the baseline pose does not
show all three. Reuse that exact scene and pose across the evidence runs.

For example, launch `luminumbra_client_app.exe` with these arguments, using a fresh
output directory for each run:

```text
--auto-create-world --auto-enter-world --world-preset default --no-audio --no-menu-backdrop --hidden-window --cam-pos 8,56,8 --cam-yaw 35 --cam-pitch -6 --render-benchmark evidence/benchmark.json --render-benchmark-warmup 400 --render-benchmark-frames 240
```

Keep resolution, render scale, TAAU, quality settings, build and driver fixed.
The benchmark has a finite measurement window: arrange the capture trigger before
that window ends. Increase the documented measurement window if needed and record
it. Groups and labels work without benchmark, attribution or timing flags too.

Use `--hidden-window` on a shared host so native runs do not disturb the desktop.
Confirm the hidden run still presents frames: capture tools use buffer swaps to
identify frame boundaries. If the tool cannot see frame boundaries, repeat in a
visible window and state that fallback in the evidence. NVIDIA recommends
fullscreen and vsync off for GPU Trace accuracy; document any departure, including
a hidden window. Disable vsync in the client's graphics settings for that run.

In a separate timestamp run, add `--gpu-pass-timing`. It writes
`logs/gpu-pass-timing.csv` and `logs/gpu-pass-timing-summary.csv`, including per-pass
p50/p99. Keep `logs/gpu-pass-timing.json` with both CSVs so the checker can verify
the renderer. See "Continuous per-pass GPU timing" in [render-benchmark.md](render-benchmark.md)
for statuses, unavailable values and the foliage sub-stage coverage limitation.
These additional queries perturb frame time slightly: keep capture-tool runs and
timing-flag runs separate. Do not set `LUMIN_GL_DEBUG=1` for timing captures: its
synchronous debug callback distorts timing. Capture annotations need no such flag.

Validate timestamp evidence with `python3 tools/perf/check_gpu_pass_timing.py
logs/gpu-pass-timing-summary.csv`.
It rejects measured passes that report only zero durations; captures with no measured
values are unevaluated. Timestamp pairs that do not advance are unavailable.

## RenderDoc frame

1. In **Launch Application**, select the client executable, set its working
   directory to the runtime root, and paste the arguments above. Launch through
   RenderDoc so it injects at startup; its documentation describes **Inject into
   Process** as unreliable for OpenGL.
2. Wait for the heavy scene to settle, then capture one frame with the configured
   capture hotkey. The client's `CaptureHooks` also supports the RenderDoc
   in-application API trigger, but only when RenderDoc is already injected; the
   trigger cannot inject RenderDoc into an ordinary run.
3. Open the frame. The **Event Browser** contains the pass and sub-step groups
   listed below. In the **Resource Inspector**, textures, buffers, programs, VAOs
   and FBOs carry their `glObjectLabel` names.
4. Use the Event Browser's GPU duration timing action to measure individual events
   and grouped passes. Use **Statistics** for frame draw and dispatch counts, and
   the event list for counts within each major group. Count all dispatches inside
   `foliage_prefix` (the prefix scan contains three dispatches).
5. Select the foliage draws and inspect the texture viewer's **Overlay** options.
   **Quad Overdraw** highlights repeated shading of the same pixel quads;
   **Clear before pass** helps isolate the selected pass from earlier work. Keep a
   screenshot with the camera pose and describe the overlay/legend used. A colour
   overlay alone is not a numeric overdraw ratio.

RenderDoc supports OpenGL core profiles from 3.2 through 4.6. The client requests
OpenGL 4.5 core. OpenGL capture/replay overhead makes RenderDoc GPU durations useful
for relative comparisons, not absolute native frame time.

## Nsight Graphics

The NVIDIA User Guide 2026.4 feature matrix (updated 2026-10-27, checked
2026-12-01) gives the following OpenGL support. These are distinct activities;
do not choose Graphics Capture for an OpenGL frame.

| Feature | OpenGL support |
| --- | --- |
| OpenGL Frame Debugger | Yes |
| Dynamic Shader Editing | Yes |
| GPU Trace | Yes |
| Graphics Capture | No; D3D12 and Vulkan only |
| Ray Tracing Inspector, Shader Profiling, Nsight Aftermath | No; D3D12 and Vulkan only |
| Shader Debugger | No; Vulkan only |

The OpenGL Frame Debugger supports OpenGL 4.5 core operations; a core context is
not required. Extension support has three classes: extensions adopted into core,
other fully supported extensions, and partially supported extensions. In
particular, `ARB_bindless_texture` is only partially supported. Before relying on a
Frame Debugger capture, check whether the chosen client path uses bindless textures
and record any incomplete capture state. The current terrain path uses texture
arrays. The 2025.2 release notes explicitly continue OpenGL Frame Debugger support.

For a frame, select **OpenGL Frame Debugger**, configure the same executable,
working directory and arguments, launch, wait for the scene and capture a frame.
Use the event list and resource views to locate the named groups and labels and
count draws/dispatches for foliage, far LOD and water.

GPU Trace supports OpenGL in the current matrix, correcting the older assumption
that it was restricted to D3D12/Vulkan. It requires NVIDIA Turing or newer.
The RTX 5070 Ti is Blackwell; NVIDIA's download page lists Blackwell support,
including GPU Trace. A trace builds a timeline of draws and dispatches from
timestamps and uses performance-monitor sampling for per-unit utilization,
including SM, L2 and VRAM, within a fixed memory budget of about 4 GB.

1. Select **GPU Trace**. Set **Start After** to Manual Trigger, Frame Count,
   Submit Count or Elapsed Time, and set **Max Duration / Limited To** to bound the
   collection. Use the same scene and settings as the other evidence runs.
2. Launch and wait for the HUD to show **Ready** or **Waiting**. Click **Collect
   GPU Trace** or use its configured hotkey, then open the report.
3. Inspect the timeline and L2/VRAM throughput units around the heaviest work.
   Record the unit names, values and time interval; utilization is not itself a
   byte-throughput measurement. Close the application afterwards to free memory.

For accuracy, NVIDIA recommends fullscreen, vsync off and no other GPU work.
The GPU clock is locked to base by default. Record clock settings and background
GPU activity along with any hidden-window fallback.

OpenGL debug groups are visible in RenderDoc and the OpenGL Frame Debugger.
The GPU Trace overview documents NVTX application ranges; it does not promise
KHR_debug ranges. Check whether this run's groups appear as ranges and record the
result. Do not infer per-pass identity solely from an unlabeled trace region.
The engine's `--gpu-pass-timing` table is the authoritative native per-pass number
for the passes it instruments; uninstrumented cells remain uninstrumented.

## Native evidence

| Measurement | Record and source |
| --- | --- |
| Per-pass GPU ms | p50 and p99 from `gpu-pass-timing-summary.csv`; retain the raw CSV and its statuses. Cross-check with the per-pass durations of a single RenderDoc frame or identifiable GPU Trace ranges, recording their different measurement conditions. |
| Draws and dispatches | Per frame from RenderDoc Statistics or the Frame Debugger event list; also count within foliage count/prefix/emit/draw, far LOD and water groups. |
| Foliage overdraw | RenderDoc overlay or Nsight ROP/raster counters when available: a defined ratio, or a screenshot with overlay legend and camera pose. State the method and units. |
| Bandwidth hot spots | Nsight GPU Trace L2 and VRAM throughput units for the heaviest identifiable intervals/passes, with units and interval. RenderDoc has no bandwidth counters; this evidence is Nsight only. |
| Run identity | GPU model, driver version, resolution, TAAU and render scale, build id, world seed/preset, camera pose, exact command line and working-directory convention. |

The minimum bundle contains the original frame capture or trace report, benchmark
JSON and scene image, raw GPU timing CSV and summary from the separate timestamp
run, the count/overdraw/bandwidth observations above, and a text run manifest.
Record unsupported features and unavailable measurements explicitly. Preserve the
original artifacts, not just screenshots of a table.

## CPU-side PIX timing (issue #1409)

PIX covers the CPU timeline and threads of the same scene; it cannot show the
OpenGL GPU work. Collect PIX and GPU capture-tool artifacts in separate runs.
In the timestamp run, add `--frame-attribution-csv --frame-attribution` alongside
`--gpu-pass-timing` to write `logs/frame-attribution.csv` and
`logs/gpu-pass-timing.csv` together. They share frame ids, so CPU attribution and
GPU results can be aligned per presented frame even though GPU results drain
later. The two CSVs can be collected together without running PIX. Keep camera,
scene and settings identical when comparing the separate PIX and GPU captures.

## Group and label reference

Names are stable strings; optional work appears only when it executes. The groups
nest according to execution, rather than forming a flat accounting sum: GBuffer
includes procedural plants, Skybox includes cloud sub-steps, and scatter can run
before the scheduled foliage draw. Do not add nested group durations together.

| Groups | Main label prefixes |
| --- | --- |
| `shadow`, `gbuffer`, `ssao`, `ssao_blur`, `lighting` | `shader.`, `shadow.`, `gbuffer.`, `ssao.`, `lighting.`, `terrain.`, `chunk.`, `static_mesh.`, `skinned_mesh.` |
| `depth_blit_to_lighting`, `opaque_snapshot`, `water`, `skybox`, `particles`, `foliage`, `aerial`, `final_blit` | `shader.`, `water.`, `skybox.`, `particles.`, `foliage.`, `screen_quad.` |
| `froxel_inject`, `froxel_integrate`, `taau_resolve`, `cloud_dome`, `cloud_composite` | `shader.froxel_`, `froxel.`, `taau.`, `cloud_halfres.` |
| `foliage_count`, `foliage_prefix`, `foliage_emit`, `foliage_draw` | `shader.grass_scatter`, `shader.grass_prefix`, `grass.`, `foliage_pass.`; count and indirect draw share `grass.count_and_draw.ssbo` |
| `plant_procgen`, `ground_decals`, `waterfall`, `glass_oit_accum`, `glass_oit_resolve` | `plant_procgen.`, `ground_decal.`, `waterfall.`, `oit.`, `shader.` |
| `god_rays_opaque_snapshot`, `god_rays`, `weather_opaque_snapshot`, `weather_overlay`, `luminance_meter`, `lightning_overlay`, `debug_view` | `shader.`, `luminance_reduce.`, `lighting.`, `debug_view.`, `debug_view_pass.` |
| `far_lod`, `far_water`, `far_world` | `farlod.region.`, `far_volume_gl_backend.`, `far_volume.tile.`; the handoff renderer's draws run inside `far_world` and reuse backend tile resources |
| `UI` (HUD and debug overlay), `rml_ui` (menus and HUD), `world_loading`, `impostor_bake`, `Terrain upload` | `ui.`, `world_loading_visualizer.`, `impostor_bake.`, `mesh.`, `terrain.` |

Registry-owned resources retain their explicit descriptor label, or use
`resource.` plus the registry key. Linked graphics programs receive `shader.` plus
the fragment shader's filename stem, including binary-cache hits and reloads;
all Shader owners use that central name. Compute programs have a
`shader.compute` fallback and semantic labels where their pass supplies one.

## Sources

- [RenderDoc OpenGL support and caveats](https://renderdoc.org/docs/behind_scenes/opengl_support.html)
- [RenderDoc launch and capture quick start](https://renderdoc.org/docs/getting_started/quick_start.html)
- [RenderDoc Event Browser](https://renderdoc.org/docs/window/event_browser.html)
- [RenderDoc Texture Viewer overlays](https://renderdoc.org/docs/window/texture_viewer.html)
- [NVIDIA User Guide appendix: feature matrix and OpenGL support](https://docs.nvidia.com/nsight-graphics/UserGuide/appendix.html), version 2026.4, updated 2026-10-27; facts checked 2026-12-01.
- [NVIDIA GPU Trace overview and workflow](https://docs.nvidia.com/nsight-graphics/UserGuide/gpu-trace-overview.html)
- [NVIDIA Nsight Graphics download and Blackwell support](https://developer.nvidia.com/nsight-graphics)
- [NVIDIA Nsight Graphics 2025.2 release notes](https://docs.nvidia.com/nsight-graphics/2025.2/ReleaseNotes/index.html)
