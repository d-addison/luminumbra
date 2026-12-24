# GPU capture recipe

Record the API that actually submitted the frame, the adapter and the driver.
The shipping client runs OpenGL. The other recipes require a build that submits
the same scene through that API. The Vulkan backend runs whole passes in tests only,
so it cannot produce a comparable frame yet. See
the rendering backend documentation in `docs/` for backend bring-up status.

Use one capture tool at a time. The ready marker
`luminumbra.capture.ready:<scenario>:<tool>` identifies a capture opportunity.
Only a successful begin and end bracket counts as an in-app capture. Check the
artifact before reporting results.

## OpenGL

Launch through RenderDoc or use the Nsight OpenGL Frame Debugger as described
below. Inspect KHR_debug groups and object names. PIX cannot capture OpenGL GPU
work, even with its capturer loaded. Use a separate PIX run for CPU timing.

## Vulkan with RenderDoc or Nsight Graphics

Enable [Vulkan debug utilities](https://docs.vulkan.org/guide/latest/extensions/VK_EXT_debug_utils.html)
in the adapter. Launch through RenderDoc, capture a settled frame and save the
`.rdc`. Expand the command buffer labels and check object names against the
group reference below. On NVIDIA hardware repeat in Nsight Graphics using
Graphics Capture, then collect a separate GPU Trace for queue timing.
Trigger Nsight from the tool. PIX GPU requests return an unsupported marker.

`capture_frame` in `rhi/diligent/FrameProfiler.h` brackets one headless frame. It
submits earlier work, starts the capture, records the frame, waits for the GPU and
ends the capture. `FrameProfiler` turns the engine's ordinary debug groups into
Vulkan markers and timestamps and writes the same report files as OpenGL. Diligent
does not expose the driver version, so record it from the driver's own tool.

### Recorded hardware run {#vulkan-hardware-run}

`rhi/diligent/VendorRuns.inc` lists each GPU vendor and the evidence of its recorded
run. The capability report calls every vendor without evidence `untested`. That is
the state of AMD and Intel, and it stays that way until someone runs these steps on
such a card. A software driver never counts.

These steps are for Windows with an NVIDIA card, in the MSYS2 UCRT64 shell. Install
the Vulkan SDK first and set `VULKAN_SDK`, because it supplies the validation layer.
The tests open only a hidden window. Run the test programs directly and do not start
the client.

```sh
cmake --preset release -DLUMINUMBRA_ENABLE_DILIGENT=ON
cmake --build --preset release --target rhi_vulkan_rewrite_test rhi_vulkan_pass_test -j 4
mkdir -p evidence
nvidia-smi --query-gpu=name,driver_version,memory.used --format=csv > evidence/gpu.csv
export LUMINUMBRA_VULKAN_VENDOR=0x10DE
find build/release -name 'rhi_vulkan_*_test.exe'
R=$(find build/release -name rhi_vulkan_rewrite_test.exe)
P=$(find build/release -name rhi_vulkan_pass_test.exe)
"$R" --gtest_output=xml:evidence/rules.xml
"$P" --gtest_output=xml:evidence/passes.xml
grep -E 'capability_report|gl_renderer|worst_level' evidence/passes.xml
```

`LUMINUMBRA_VULKAN_VENDOR` makes every rendering test fail unless the live Vulkan
adapter has that PCI vendor id and is not a software driver. Use `0x1002` for AMD and
`0x8086` for Intel. Without the variable the tests accept any adapter.

Expected results:

- Both programs exit with 0 and skip nothing.
- `capability_report` names the NVIDIA card with `vendor: NVIDIA (0x10DE)`,
  `kind: discrete` and `effective: vulkan`. It says `hardware status: untested`
  until the run is recorded.
- `gl_renderer` names the same card, so the two backends were compared on it.
- Every rendering test loads the validation layer and fails on any message from it. If
  the layer is missing, the tests fail and say so.
- The `worst_level` values are the largest differences from OpenGL in 8-bit steps. The
  tests hold the limits.

The images are 16 by 8 pixels. Most of the memory is what the two drivers reserve for
one OpenGL context and one Vulkan device. Expect a few hundred MB at most. That is an
estimate, so note the real figure from `nvidia-smi` during the run.

To record a passing run, put the date, card, driver version and place of the evidence
in the vendor's row of `VendorRuns.inc`. This records the passes that the tests cover,
not a composed frame.

## D3D12 with PIX or Nsight Graphics

On Windows launch the D3D12 build through PIX for GPU capture before device
creation. Capture one frame and inspect PIX events and named resources. For
[programmatic capture](https://learn.microsoft.com/en-us/windows/pix/get-started/programmatic-capture),
pass the active D3D12 API and a writable capture directory to `BeginFrameCapture`.
Submit the frame and call `EndFrameCapture`. If the injected GPU capturer exposes
both triggers, check the requested `.wpix` file. Otherwise capture from PIX.
For a second view use Nsight Graphics Capture or RenderDoc in a fresh process.

## AMD Radeon GPU Profiler (RGP)

On a supported AMD GPU and driver, connect the Vulkan or D3D12 process in
[Radeon Developer Panel](https://gpuopen.com/manuals/rdp_manual/capture/).
Trigger a profile from the panel, open it in RGP and correlate queue events
and barriers with the named passes. Archive the profile with the timing run.
The engine provides a marker for this external workflow. OpenGL is unsupported.

## Scene and run settings

Use the fixed-view scenario and measurement rules in [render benchmarks](render-benchmark.md)
and the concrete commands in [visual baselines](visual-baselines.md). The baseline
pose is `(8,56,8)`, yaw `35`, pitch `-6`. A representative heavy view must actually
contain dense foliage, far LOD and water. Inspect the image, record the world seed,
preset and camera pose, and move to a qualifying view if the baseline pose does not
show all three. Reuse that exact scene and pose across the evidence runs.

Use the Windows x64 release build of `luminumbra_client_app.exe`. Set the working
directory to the runtime root containing the assets and writable `logs/`.
Close any previous run and archive its logs
before repeating the test. Start with these arguments for a fixed view outside
the benchmark, leaving the HUD enabled for the UI check.

```text
--auto-create-world --auto-enter-world --world-preset default --no-audio --no-menu-backdrop --hidden-window --cam-pos 8,56,8 --cam-yaw 35 --cam-pitch -6
```

Keep the same world, resolution, render scale, TAAU, quality settings, build and
driver. Confirm the seed and actual view after loading. Use a saved copy of the
same world if creation gives a different seed. Let streaming and shader warmup
settle. On a shared host keep the window hidden and trigger from the capture
tool. Check that it sees buffer swaps. If the tool needs focus or a visible
window, arrange an interactive run without `--hidden-window` and record the change.
Disable vsync and frame caps in the client for measurements.

For a finite reference run, create an empty `evidence/` directory and append
the following arguments. Save the screenshot to verify the pose. Capture before
the measurement window ends or use the interactive launch above.

```text
--render-benchmark evidence/benchmark.json --render-benchmark-warmup 400 --render-benchmark-frames 240 --render-benchmark-screenshot evidence/original.ppm
```

## Native CPU and GPU timing

Compare the same pass names and presentation range across APIs. Keep the four
CSV files and the `luminumbra.gpu_pass_timing.v1` JSON sidecar together. The
historical `gl_renderer` key holds the device identity for every adapter.
Record the active API separately in the run manifest.

Run the same view without an injected tool. Add `--gpu-pass-timing` for per-pass
timing. Add `--frame-attribution-csv` if you also want the main-loop buckets.
Neither needs the benchmark. Leave `LUMIN_GL_DEBUG` unset because its synchronous
callback changes submission cost. Debug groups and object labels work with
timing disabled. Exit normally so the summaries are written.

- `logs/pass-attribution.csv` pairs inclusive CPU submission time and GPU elapsed
  time in milliseconds for each observed pass and presentation. The two clocks
  measure different work and can overlap. The `frame` column identifies the swap,
  even when query results arrive several frames later. Join `attribution_frame`
  to `frame` in `logs/frame-attribution.csv` when present. It is empty on boot
  and nested swaps and when the frame recorder is off.
- `logs/pass-attribution-summary.csv` gives per-pass p50 and p99 for each clock,
  with sample counts. Each distribution uses up to 65,536 samples from the
  entire process, including warmup. For steady-state results also report the
  selected swap range and compute percentiles over its numeric rows separately.
  Optional stages can open a scope and submit no draws. Use the capture to
  distinguish those from costly work. Never sum parent and child durations.
- A four-presentation ring checks availability before each read. Unresolved
  slots at reuse or exit are `dropped`. Unsupported queries and software GL
  (including llvmpipe) give `unsupported`. In both cases GPU time is
  `unavailable` and completed CPU intervals remain usable. Repeated or
  incomplete intervals within a swap cannot certify a single duration. A
  frozen clock also gives no usable GPU value. Keep missing values out of
  percentiles. Record the counts so a run with sparse data is apparent.
- The two original `gpu-pass-timing*.csv` files retain the
  [benchmark-compatible subset](render-benchmark.md). Their `not_instrumented`
  foliage columns are available in the paired report as `foliage_count`,
  `foliage_prefix` and `foliage_emit`. Validate the compatibility export
  with `python3 -B tools/perf/check_gpu_pass_timing.py logs/gpu-pass-timing-summary.csv`.
  Keep `logs/gpu-pass-timing.json` with both CSVs so the checker can verify
  the renderer.
  The checker rejects all-zero measurements and calls an empty run unevaluated.
  Review the additional paired columns separately.

For native overhead, repeat the finite reference run with identical CPU
attribution flags and alternate the GPU timing flag off and on across at least
three pairs. Archive each run before restarting. Report the paired changes in
frame p50/p99, resolution, sample counts and dropped rows. Keep tool-injected
runs separate. No Windows GPU or driver overhead was measured for this recipe.

For a headless CPU cost check, run the release test executable with
`render_measurement_test timing-overhead`. It measures 2,000 presentations
with timing off and then on. Each presentation exercises 47 pass slots with
immediately available fake timestamps. The measurement includes CPU clocks,
query bookkeeping, percentile sampling and buffered CSV output. It excludes
setup, summary generation, driver calls and GPU execution.

On the shared Linux host (GCC 13.3, Release), the median of three run p50s
was 0.08 µs off and 13.83 µs on per presentation. The median p99 was 0.10 µs
off and 170.31 µs on. Timing-on p99 ranged from 61 to 461 µs. Use these
figures only for the synthetic CPU workload.

## RenderDoc frame

1. In **Launch Application**, select the client executable, set its working
   directory to the runtime root, and paste the arguments above. Launch through
   RenderDoc so it injects at startup. Its documentation describes **Inject
   into Process** as unreliable for OpenGL.
2. Wait for the heavy scene to settle, then capture one frame with the configured
   capture hotkey (normally F12), or trigger the capture from the host UI.
   Save the resulting `.rdc`. The client's `CaptureHooks` API trigger requires
   RenderDoc to be injected in advance.
3. Open the frame. The **Event Browser** contains the pass and sub-step groups
   listed below. In the **Resource Inspector**, textures, buffers, programs, VAOs
   and FBOs carry their `glObjectLabel` names.
4. Use the Event Browser's GPU duration timing action to measure individual events
   and grouped passes. Use **Statistics** for frame draw and dispatch counts, and
   the event list for counts within each major group. Count all dispatches inside
   `foliage_prefix` (the prefix scan contains three dispatches).
5. Select the foliage draws and inspect the texture viewer's **Overlay** options.
   Use **Quad Overdraw (Draw)** on the ground cover or instanced tree draw.
   **Quad Overdraw (Pass)** can include other GL draws sharing the same targets.
   Record the event ID, camera pose and overlay legend with the screenshot.
   A colour overlay alone cannot establish a numeric overdraw ratio.

RenderDoc supports OpenGL core profiles from 3.2 through 4.6. The client requests
OpenGL 4.5 core. Use replay durations for relative comparisons. Capture and
replay overhead affects the measured times.

## Nsight Graphics

The [NVIDIA 2026.4 feature matrix](https://docs.nvidia.com/nsight-graphics/UserGuide/appendix.html#feature-support-matrix)
was checked on 2026-12-14. Select the activity for the installed version.
The table describes documented support. This recipe has not been exercised
on the Windows host. Record the actual tool and driver versions and any
unavailable activities, counters or missing marker ranges.

| Feature | OpenGL support |
| --- | --- |
| OpenGL Frame Debugger | Yes |
| Dynamic Shader Editing | Yes |
| GPU Trace | Yes |
| Graphics Capture | No, D3D12 and Vulkan only |
| Ray Tracing Inspector, Shader Profiling, Nsight Aftermath | No, D3D12 and Vulkan only |
| Shader Debugger | No, Vulkan only |

For a frame, choose **OpenGL Frame Debugger** in the connection dialog.
Use the same executable, working directory and arguments. Launch, confirm the
connection and capture a frame in the settled view. Trigger from Nsight because
the engine only detects Nsight injection. Inspect event state, resources and
draws/dispatches for foliage, far LOD and water. Save the available report or
screenshots before disconnecting. The debugger covers GL 4.5 core operations
and has partial support for `ARB_bindless_texture`. Record any missing state.

Use a separate **GPU Trace** session for performance sampling. NVIDIA lists
Turing or newer as a requirement. Verify that the installed version offers this
activity for the OpenGL process on the RTX 5070 Ti.

1. Select **GPU Trace**. Set **Start After** to Manual Trigger, Frame Count,
   Submit Count or Elapsed Time, and set **Max Duration / Limited To** to bound the
   collection. Use the same scene and settings as the other evidence runs.
2. Launch and wait for the HUD to show **Ready** or **Waiting**. Click **Collect
   GPU Trace** or use its configured hotkey, then open the report.
3. Inspect the timeline and L2/VRAM throughput units around the heaviest work.
   Record the unit names, values and time interval. Keep utilization percentages
   distinct from bytes per second. Close the application afterwards to free memory.

For accuracy, NVIDIA recommends fullscreen, vsync off and no other GPU work.
The GPU clock is locked to base by default. Record clock settings and background
GPU activity along with any hidden-window fallback.

Check the debug groups in both frame debuggers. NVIDIA documents NVTX
application ranges for GPU Trace. I could not verify that this activity
displays KHR_debug ranges. Record whether the groups appear in the trace.
Leave unlabeled regions unattributed unless you can identify their work.
Use the engine's paired timing report for native per-pass durations.

## Native evidence

| Measurement | Record and source |
| --- | --- |
| Per-pass GPU ms | p50 and p99 from `pass-attribution-summary.csv`. Retain the raw CSV and statuses. Cross-check with the per-pass durations of a single RenderDoc frame or identifiable GPU Trace ranges, recording their different measurement conditions. |
| Draws and dispatches | Per frame from RenderDoc Statistics or the Frame Debugger event list. Also count within foliage count/prefix/emit/draw, instanced meshes, far LOD and water groups. |
| Foliage overdraw | RenderDoc overlay or Nsight ROP/raster counters when available. Record a defined ratio or a screenshot with overlay legend and camera pose. State the method and units. |
| Bandwidth hot spots | Nsight GPU Trace L2 and VRAM throughput units for the heaviest identifiable intervals/passes, with units and interval. Mark bandwidth unavailable if counters or range attribution are missing. |
| Run identity | GPU model, driver version, resolution, TAAU and render scale, build id, world seed/preset, camera pose, exact command line and working-directory convention. |

The minimum bundle contains the original frame capture or trace report, benchmark
JSON and scene image, paired CPU/GPU CSV and summary from the separate timestamp
run, the count/overdraw/bandwidth observations above, and a text run manifest.
Record unsupported features and unavailable measurements explicitly. Preserve the
original artifacts alongside any screenshots.

## CPU-side PIX timing

Use PIX for the CPU timeline and threads of the same scene. Collect PIX and GPU
capture-tool artifacts in separate runs.
On OpenGL, even with the PIX GPU capturer injected, the client emits an unsupported
diagnostic and a capture-ready marker. Compare the CPU trace with submission
time, streaming and present waits from the matching scenario. Separate processes
have independent frame counters. Align them by scene and measurement window.

## Group and label reference

Optional groups appear when the corresponding scopes run. GBuffer includes
procedural plants, Skybox includes cloud sub-steps, and scatter can run before
the scheduled foliage draw. Do not add nested group durations together.
Look for post-processing under `final_blit`. The `particles` capture group
corresponds to the `particle` timing row.

| Groups | Main label prefixes |
| --- | --- |
| `shadow`, `gbuffer`, `ssao`, `ssao_blur`, `lighting` | `shader.`, `shadow.`, `gbuffer.`, `ssao.`, `lighting.`, `terrain.`, `chunk.`, `static_mesh.`, `skinned_mesh.` |
| `terrain`, `instanced_static_mesh`, `tree_impostors`, `authored_mesh`, `skinned_mesh` | `terrain.`, `static_mesh.instance_matrices`, `static_mesh.instance_surfaces`, `tree_impostors.`, `skinned_mesh.joint_palette` |
| `depth_blit_to_lighting`, `opaque_snapshot`, `water`, `skybox`, `particles`, `foliage`, `aerial`, `final_blit` | `shader.`, `water.`, `skybox.`, `particles.`, `foliage.`, `screen_quad.` |
| `froxel_inject`, `froxel_integrate`, `taau_resolve`, `cloud_dome`, `cloud_composite` | `shader.froxel_`, `froxel.`, `taau.`, `cloud_halfres.` |
| `foliage_count`, `foliage_prefix`, `foliage_emit`, `foliage_draw` | `shader.grass_scatter`, `shader.grass_prefix`, `grass.`, `foliage_pass.`. Count and indirect draw share `grass.count_and_draw.ssbo` |
| `plant_procgen`, `ground_decals`, `waterfall`, `glass_oit_accum`, `glass_oit_resolve` | `plant_procgen.`, `ground_decal.`, `waterfall.`, `oit.`, `shader.` |
| `god_rays_opaque_snapshot`, `god_rays`, `weather_opaque_snapshot`, `weather_overlay`, `luminance_meter`, `lightning_overlay`, `debug_view` | `shader.`, `luminance_reduce.`, `lighting.`, `debug_view.`, `debug_view_pass.` |
| `far_lod`, `far_water`, `far_world` | `farlod.region.`, `far_volume_gl_backend.`, `far_volume.tile.`. The handoff renderer's draws run inside `far_world` and reuse backend tile resources |
| `UI` (HUD and debug overlay), `rml_ui` (menus and HUD), `world_loading`, `impostor_bake`, `Terrain upload` | `ui.`, `world_loading_visualizer.`, `impostor_bake.`, `mesh.`, `terrain.` |

For instanced static meshes, inspect the 32-byte rows in
`static_mesh.instance_surfaces`. Attribute 7 holds the RGB tint. Attribute 9
holds the signed paint shift, dirt and edge wear at byte offset 12. Attributes
10 and 11 read normalized byte triples at offsets 24 and 27 for age, neglect,
burn, flood line, damage and flags. All four advance once per instance.
Authored draws use `u_propVariation`, `u_propStory` and `u_propMarks`. The
last component of `u_propMarks` is the placement's world height in metres.

Registry-owned resources retain their explicit descriptor label, or use
`resource.` plus the registry key. Linked graphics programs receive `shader.` plus
the fragment shader's filename stem, including binary-cache hits and reloads.
All Shader owners use that central name. Compute programs have a
`shader.compute` fallback and semantic labels where their pass supplies one.

## Sources

- [RenderDoc OpenGL support and caveats](https://renderdoc.org/docs/behind_scenes/opengl_support.html)
- [RenderDoc launch and capture quick start](https://renderdoc.org/docs/getting_started/quick_start.html)
- [RenderDoc Event Browser](https://renderdoc.org/docs/window/event_browser.html)
- [RenderDoc Texture Viewer overlays](https://renderdoc.org/docs/window/texture_viewer.html)
- [NVIDIA User Guide appendix: feature matrix and OpenGL support](https://docs.nvidia.com/nsight-graphics/UserGuide/appendix.html), version 2026.4, updated 2026-10-27.
- [NVIDIA GPU Trace overview and workflow](https://docs.nvidia.com/nsight-graphics/UserGuide/gpu-trace-overview.html)
- [NVIDIA OpenGL Frame Debugger workflow](https://docs.nvidia.com/nsight-graphics/UserGuide/frame-debugger-overview.html)
- [NVIDIA Nsight Graphics release notes](https://docs.nvidia.com/nsight-graphics/ReleaseNotes/index.html)
