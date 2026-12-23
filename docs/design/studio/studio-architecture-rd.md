# Luminumbra Studio architecture and R&D blueprint

Status: design proposal for pairing with Carbon. Grounded in `origin/devel` at `aa81264e2b`.

This document separates two things throughout:

- **Exists** means the file, symbol or target is in the tree at that commit.
- **Proposed** means Studio work would add it. Every `luminumbra_studio_*` target, `studio_*.v1` schema
  and `IStudio*` interface is proposed.

Nothing here was built or measured. Data rates are arithmetic, not benchmarks.

## 0. Corrections to the brief

These points differ from the brief and change the design.

| Brief | What the tree has | Consequence |
| --- | --- | --- |
| Shader `SourceHash` contract | No symbol of that name in the renderer, shader or CI paths searched. Three real contracts cover the ground: `ShaderHashContract`, the embedded shader pins in `tools/ci/shader_sources.py`, and `StaticPreviewSourceIdentity` | Section 4.6 designs against those three |
| ImGui docking is a style choice | `vendor/CMakeLists.txt` pins `imgui_src` at `v1.92.1`, which has no docking. `tools/ci/shader_sources.py` pins the same version by regex and the GL backend by SHA-256 | Docking is a dependency change with its own review |
| Diligent D3D12 or Vulkan | `cmake/diligent.cmake` disables D3D12. `Rhi::Backend` has only `Gl` and `Vulkan` | Vulkan is the next backend. D3D12 is a later backend decision |
| Compile the ecotope DAG | `world/EcotopeGraph.h` already implements `luminumbra.ecotope_graph.v1` and compiles to `ecotope.v1` | Studio supplies a canvas, not a compiler |
| LOD 0 to 3 | Static v2 prop bundles carry five levels, LOD0 to LOD4 | The control lists the levels the kit reports |
| `AcousticMaterialTable` as a common library | It lives in `src/luminumbra_client/audio/` | It is pure CPU code, so it can be compiled into a small authoring library |
| `kit_turntable` on both platforms | The CMake target is Linux only | Studio captures through the viewport. The CLI gate stays on Linux |
| Material split wipe | No split-wipe code was found under `src` or `res/shaders` | Section 4.5 builds it from two images with no new shader |

## 1. Executive recommendation

**Build on Stack A. Use one Dear ImGui panel core, hosted twice.** The desktop Studio and the in-game
overlay link the same static libraries and register the same panels. RmlUi keeps the shipping HUD, menus
and game screens. No WebView ships.

World simulation in the desktop app runs in a supervised native worker process. That borrows the one good
idea in Stack C, process isolation, without its browser.

### 1.1 Why this is mostly extraction

The in-game half of Studio largely exists. The developer console already ships these pieces:

| Exists | Location | Role in Studio |
| --- | --- | --- |
| Widget, binding and parameter registry with no ImGui dependency | `src/luminumbra_client/debug/DeveloperWidgetRegistry.h` | Base of the panel module contract |
| Command registry and palette | `debug/DeveloperCommandRegistry.h`, `debug/DeveloperConsole.h` | The command palette |
| Theme C mapped onto every ImGui colour slot, with Lora | `debug/widgets/DeveloperWidgetUi.cpp`, `ui/Theme.h` | The Studio skin |
| Typed parameters, normalisation and undo | `ui/core/Parameter.h` (`UI::Parameter`, `UI::Edits`, `UI::ParameterAccess`) | The property inspector |
| Draft, diff and export | `debug/AuthoringParameters.h` (`ParameterDraft`, `ExportDraft`) | The non-destructive edit seed |
| Kit browsing model with no UI or GPU ownership | `app/KitBrowser.h` | The first Studio tool |
| Backend seam for ImGui and borrowed images | `rendering/rhi/ImGuiBackend.h`, `rendering/rhi/PreviewImage.h` | The viewport to panel path |
| GL-free UI test | `developer_console_imgui_test` | The panel test pattern |

Choosing RmlUi or a WebView would mean rewriting each of these for the editor, then keeping two versions.

### 1.2 Stack comparison

| Criterion | A: ImGui docking | B: RmlUi | C: WebView over IPC |
| --- | --- | --- | --- |
| Viewport composition | The panel samples the viewport texture in the same GL context. No copy | Also possible through a custom element and the engine's render interface | Needs a shared handle or a CPU copy per frame, plus browser compositing |
| Dependencies | Same library. Its pin changes | None new | WebView2 on Windows and WebKitGTK on Linux. Two engines with separate updates |
| Offline build and SBOM | One changed row in `tools/ci/deps-lock.json` and `tools/ci/image/git.lock` | No change | System runtimes that `tools/ci/offline_deps.py` cannot pin as source |
| Windows and Linux parity | One code path | One code path | Two browser engines to qualify |
| Docking, tables, dense inspectors | Native | Must be built. RmlUi 6.1 has no docking or node canvas | Good, from web libraries |
| Node graph and timeline | Custom widgets over `ImDrawList` | Custom elements and geometry | Mature web libraries |
| In-game reuse | Direct. The console already runs this way | Direct, but every developer panel is rewritten | Poor. A game would host a browser |
| Headless tests | CPU-only today | Needs a render interface and documents | Needs a browser harness |
| Diligent move | Replace one backend translation unit | The RmlUi renderer must be ported for the game anyway | Editor UI is unaffected. Frame sharing must be redone per API |
| Typography and motion | Weakest. Needs deliberate design work | Strongest native option | Strongest overall |

**Where Stack A loses.** ImGui has weaker text layout, accessibility and animation than RmlUi. Studio is a
dense tool, so this is acceptable. It is also where Carbon's work matters most: spacing, hierarchy, icons
and state design have to come from a real widget kit, not from recoloured defaults.

**What would change the decision.** Reopen it if screen-reader support becomes a requirement for the
editor, or if the docking release cannot pass the in-game console tests.

### 1.3 Rules for the chosen stack

1. One ImGui context per process image. Native plugins never receive an ImGui pointer.
2. ImGui multi-viewport stays off at first. Detached OS windows add platform code and a second present
   path. Docking inside one window covers the first milestones.
3. ImGui `.ini` files stay disabled, as `main_client.cpp` does today. Layout lives in the workspace schema.
4. No panel includes a GL, Vulkan or Diligent header.
5. RmlUi appears inside Studio only as *content being previewed*, for example a game HUD pack.

### 1.4 The docking repin

This is a self-contained change that lands before any docked layout:

- Move `imgui_src` to a docking build of the same version. Upstream publishes docking builds separately.
  **The exact tag and commit were not verified in this session** and must be confirmed before the change.
- Update `tools/ci/deps-lock.json` and `tools/ci/image/git.lock`.
- Update the version regex and `IMGUI_SHA256` in `tools/ci/shader_sources.py`, after reviewing the
  embedded shader text.
- Regenerate SBOM data with `tools/release/generate_sbom.py` and pass `tools/security/audit_sbom.py`.
- Split the `imgui` target. Today it links GLFW, glad and OpenGL publicly, so nothing can use the core alone.

```cmake
add_library(imgui_core STATIC ...)            # imgui, draw, tables, widgets. No graphics links.
add_library(imgui_glfw_gl3 STATIC ...)        # imgui_impl_glfw and imgui_impl_opengl3
target_link_libraries(imgui_glfw_gl3 PUBLIC imgui_core glfw glad OpenGL::GL)
add_library(imgui INTERFACE)                  # Compatibility name for current consumers
target_link_libraries(imgui INTERFACE imgui_glfw_gl3)
```

## 2. Hybrid model: one core, two hosts

```text
                 luminumbra_studio_core     documents, transactions, schemas, modules
                            |               no ImGui, no GPU, no client library
                 luminumbra_studio_ui       panels, widgets, palette, docking, Theme C
                            |               imgui_core only
          +-----------------+------------------+
          |                                    |
  luminumbra_studio_app                game client host
  own window and loop                  existing window and loop
          |                                    |
  static viewport (in process)         game viewport adapter
  world viewport (worker process)      borrows the live RenderPipeline
```

| | Studio app | In-game overlay |
| --- | --- | --- |
| Entry | `luminumbra_studio` executable | Hotkey, alongside the current F1 hub |
| Window and GL context | Owned by the app | Borrowed from the client |
| Kit and material view | `luminumbra_render_static` in process | `RenderPipeline` through `KitBrowserPanel` |
| World view | Worker process | The live frame behind the panels |
| Documents | Full project editing | Drafts and exports by default |
| Simulation access | Scratch worlds in the worker | Read-only unless the host grants a tool |
| Default workspace | Five modes | Compact overlay |

**Zero duplication rule.** A panel is written once against `IStudioServices`. It asks for a capability, such
as "a viewport that can show kits". A missing capability yields the existing unavailable-with-reason state
from `DeveloperWidgetRegistry`. A panel must not test which host it is in.

**One process, one renderer image.** `tools/static_preview/CMakeLists.txt` keeps `luminumbra_render_static`
independent of the full client library. The Studio app therefore links the static renderer and never
`luminumbra_client`. The game links the client and never the static renderer. The shared libraries link
neither. A CMake closure test enforces this.

**Source location.** Shared code belongs in `src/luminumbra_studio/`, not `tools/studio/`. The client is
built from `src`, and `tools` is optional behind `LUMINUMBRA_BUILD_TOOLS`. Putting shared code in `tools`
would make the game depend on the tools tree. The executable, worker and desktop viewport stay in
`tools/studio/`.

## 3. Process model and determinism isolation

### 3.1 In process or worker

| | In process | Supervised worker |
| --- | --- | --- |
| Used for | Kits, materials, finishes, LODs, CPU previews | Worlds, replay, Luau evaluation, acoustics |
| Libraries | `luminumbra_render_static` and authoring libraries | `luminumbra_client`, `luminumbra_common` |
| Frame path | GPU texture, no copy | Async readback, shared memory, texture upload |
| Failure | Takes down the app | The app shows the last frame and restarts the worker |
| Cancellation | Cooperative | Can be killed at a deadline |

The worker is the right boundary for worlds for three reasons:

- `luminumbra_client` cannot share an image with the static renderer.
- `LuaState` states that it has no instruction or memory budget. A bad script must be killable.
- A crash in world generation must not lose unsaved documents.

`Luminumbra::SessionHost` is too narrow to be the whole worker. It offers create, tick, hash and save, but
no rendering or editing. It is the right tool for the headless determinism checks in section 3.3.

**Cost of the frame path.** A 1920 by 1080 RGBA8 frame is 8.3 MB. At 60 frames per second that is about
500 MB/s for each full copy. This is workable for one world view, and it adds latency. Shared GPU handles
are a later optimisation behind the same interface, once Vulkan is the active backend.

### 3.2 `studio_ipc.v1`

The persistent viewport already defines an authenticated wire in `tools/blender/authoring/viewport/WIRE.md`.
That contract is frozen, with fixed limits and static content only. Studio gets a **new** protocol that
reuses its rules and does not edit it.

| Property | Rule |
| --- | --- |
| Transport | Inherited private duplex pipes. No socket or network endpoint |
| Framing | Magic `LSI1`, header length `u32`, payload length `u64`, HMAC-SHA256, canonical JSON header, raw payload |
| Key | Per launch, passed in the child environment and removed after reading |
| State | Full state with a monotonic revision. Never deltas |
| Pixels | Shared memory slots with leases. The pipe carries slot, extent, format and digest |
| Bounds | Header 1 MiB. Extent limited to 4096 per axis. Larger payloads use files with a digest |
| Failure | Any malformed, stale or unauthenticated record ends the session. The app starts a new worker |

Record kinds are `hello`, `state`, `frame`, `pick`, `job`, `progress`, `result`, `refusal` and `stop`.
`hello` exchanges build commit, dirty flag, `kAuthorityRulesRevision` (25 at this commit), and
`kTerrainMesherRevision`. A mismatch refuses the session, because a preview from different rules is misleading.

```json
{
  "schema": "luminumbra.studio_ipc.v1",
  "kind": "state",
  "sequence": 41,
  "document_revision": 118,
  "view": { "id": "world.main", "width": 1600, "height": 900, "camera_revision": 77 },
  "scene": { "kind": "world", "preset": "default", "seed": "424242", "overlay_digest": "<sha256>" },
  "debug": { "view": "off", "far_lod": true }
}
```

JSON-RPC was rejected. Its request and reply shape suits calls. A viewport needs the latest state to win and
stale frames to drop.

### 3.3 Hard invariants

Each invariant names the check that proves it.

| ID | Invariant | Proof |
| --- | --- | --- |
| I1 | Studio libraries contain no game names, game schemas or game content paths | Extend `tools/ci/test_engine_game_boundary.py` to the Studio roots |
| I2 | Studio never opens a shipping save for writing | Worker receives a scratch save root. A test makes a fixture save read-only and hashes it before and after |
| I3 | Opening, docking or using presentation panels leaves the world hash unchanged | Twin run: same seed and ticks, overlay closed and overlay exercised, equal hashes |
| I4 | Studio preferences do not enter simulation identity | Workspace data stays outside the simulation config hash, as developer preferences do now |
| I5 | Simulation never reads a Studio value | `luminumbra_common` must not link or include Studio. Closure test |
| I6 | Studio cannot add to sealed SDK targets | `luminumbra_sdk_dependencies(check)` already fails on late changes |
| I7 | An export is a function of its document and inputs only | Export twice from different directories and compare bytes |
| Inv-8 | A preview never edits a source file | Watch-root digest before and after a preview session |
| I9 | Generated files carry no time, user name or absolute path | Schema plus a text scan in the export test |

**In-game authority.** The overlay defaults to read-only against the live session. Changing simulation state
needs a capability granted by the host, and only in a local developer session. A granted edit marks that
session as **tainted**. A tainted session refuses normal save and offers "save as scratch". Existing console
commands such as `time scale` keep their current behaviour until this policy is agreed.

### 3.4 Game-free by default

Studio starts with an empty project and synthetic engine fixtures. A game appears only as data:

```json
{
  "schema": "luminumbra.studio_project.v1",
  "id": "example",
  "engine": { "authority_rules_revision": 25 },
  "packs": [
    { "path": "packs/example-kit", "manifest_sha256": "<sha256>" }
  ],
  "roots": { "ecotopes": "data/ecotopes", "materials": "data/materials" },
  "workspace": "studio/workspace.json"
}
```

Packs go through existing admission: `ModManifest::Parse`, `ModDependencySolver`, and the kit manifest
checks. Studio offers no way to skip a failed check.

### 3.5 Authoring layer, transactions and undo

```text
 source file  ->  document  ->  transactions  ->  preview overlay  ->  viewport
 (digest A)      (in memory)    (undo journal)    (revisioned)         (never saved)
                      |
                      +--> Save    writes the project source, only if the file is still at digest A
                      +--> Export  writes a derived artifact under the project output directory
```

- **Document.** Canonical JSON plus a source digest and a revision. A schema validator is attached to its type.
- **Transaction.** A named list of patch operations with inverses. It applies completely or not at all.
- **Coalescing.** A slider drag becomes one entry. `UI::Edits::Set` already has this rule through `continuing`.
- **Journal.** Bounded by entries and bytes. The current `UI::Edits` limit is 128 entries and has no redo.
  The Studio stack adds redo, multi-field commands and cross-document commands.
- **Preview overlay.** An immutable snapshot of accepted documents, keyed by revision. Viewports consume it.
- **Lease.** A presentation override records the baseline and restores it on release, including after an
  exception. Time of day, weather and exposure use this.
- **Conflict.** If the file changed on disk, Save stops and shows both versions. Clean documents reload.
- **Recovery.** The journal is written to user data. It is never placed next to sources.

An invalid draft keeps the last valid preview. `EcotopePreview::applyGraphs` already behaves this way.

| Domain | Live preview | Save target | Must not touch |
| --- | --- | --- | --- |
| World preset | Scratch world system | Preset JSON | Saved worlds |
| Terrain brush | Scratch session in the worker | `terrain_patch.v1` (proposed) | Region files |
| Ecotope | `EcotopePreview` | `ecotope_graph.v1`, compiled `ecotope.v1` | Placement state |
| Material | Static renderer inputs | Material JSON | Compiled kits |
| Environment | Renderer overrides under lease | Lookdev preset (proposed) | World clock |
| Acoustics | Worker model | Acoustic JSON | Mixer defaults |

## 4. Viewport and rendering integration

### 4.1 What the static renderer already does

`StaticRenderer::Render` draws the G-buffer, lighting, optional glass and post pass. The result lands in a
registry-owned RGBA16 texture named `studio.display`. Only then does it call `glReadPixels`. **The image we
need already exists on the GPU before the readback.**

Three details block embedding today:

- The constructor creates its own hidden window and calls `glfwInit` and `glfwTerminate`.
- A process-wide flag allows one instance.
- The public result is CPU pixels.

### 4.2 Borrowed-context addition

Add a second public class beside `StaticRenderer`. Leave the capture API and its output bytes unchanged.

```cpp
// include/luminumbra/rendering/StaticViewport.h  (proposed)
// BorrowedImage has its own header so studio_core can use it alone.
namespace Luminumbra::Rendering {

using LoadGraphicsProc = void* (*)(const char* name);

struct BorrowedImage {
    std::uint64_t native = 0;      // Backend token. Only the ImGui adapter interprets it.
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint64_t generation = 0;  // Changes when the target is recreated.
    bool origin_bottom_left = true;
};

class StaticViewport final {
public:
    // The caller's context is current and stays current on this thread.
    StaticViewport(const std::filesystem::path& resource_root, LoadGraphicsProc load);
    ~StaticViewport();
    StaticViewport(const StaticViewport&) = delete;
    StaticViewport& operator=(const StaticViewport&) = delete;

    // No readback. The image is valid until the next call for the same slot.
    BorrowedImage Render(std::uint32_t slot,
                         const RenderViewDescription& view,
                         const StaticDrawSnapshot& draws,
                         const StaticRenderOptions& options);
};

} // namespace Luminumbra::Rendering
```

Implementation rules:

- Split the current `Impl` into a window owner and a pass owner. `StaticRenderer` uses both. `StaticViewport`
  uses only the second.
- Pass the loader explicitly. The shared library has its own private glad and GLFW copies, so it must not
  assume that its GLFW knows about the app's window.
- Save and restore the GL state it changes. This includes framebuffer, viewport, program, bindings, masks
  and `glClipControl`, which the static renderer sets to a zero-to-one depth range.
- Give each slot its own display target. Two slots support the split wipe.
- Prove exclusivity by context, not by process.

This edit changes the preview source digest. That is the intended result of
`StaticPreviewSourceIdentity`, not a regression.

### 4.3 Frame order in the Studio app

```text
1. Poll input, file watcher and worker messages
2. Apply accepted transactions, publish one overlay revision
3. Render dirty viewports into their textures
4. Build ImGui panels. Viewport panels draw the borrowed images
5. Draw gizmos and overlays into the panel draw list
6. ImGuiBackend::render, then swap
```

A viewport renders only when its camera, document, extent or animation changed. An idle Studio waits for
events instead of spinning. The panel flips the V coordinate because the GL image has a bottom-left origin.

### 4.4 Viewport adapters

| Adapter | Built from | Used by | Notes |
| --- | --- | --- | --- |
| `StaticViewportHost` | `StaticViewport` | Studio app | Kits, materials, finishes, LODs |
| `WorkerViewportHost` | `studio_ipc.v1` | Studio app | Worlds, weather, landmarks, replay |
| `GameViewportHost` | `RenderPipeline`, `PreviewImage` | In-game overlay | Uses the live frame |

`GameViewportHost` uses existing seams. `PreviewImage::redirect` points the final blit at an offscreen target,
and `ImGuiBackend::image` converts it for a panel. The full-screen overlay needs neither, because the live
frame is already behind it.

One constraint is easy to break. `test_authored_static_draws_are_fed_only_by_the_developer_kit_browser`
permits exactly one caller of `set_authored_static_draws` under `src`: `KitBrowserPanel.cpp`. The game adapter
must delegate to that file. It must not call the pipeline itself.

### 4.5 Driving the tools

| Tool | Mechanism |
| --- | --- |
| **Camera** | Orbit, fly and turntable controllers produce a `RenderViewDescription`. `RenderView::Validate` accepts symmetric perspective and axis-aligned orthographic views, with a maximum of 4096 per axis |
| **Gizmos** | Projected on the CPU and drawn with `ImDrawList`. No program, no GL object, no render graph node. They are not depth tested. Hidden parts are dimmed using one asynchronous depth sample at the pivot |
| **Picking, world** | `DebugViewPass` already has a frozen pixel inspector that returns a draw identity, albedo, normal and depth for one coordinate. `DiagnosticDrawTable` resolves the identity. Studio requests it on click |
| **Picking, static** | CPU ray against part bounds, then triangles. A kit is small enough for this, and it needs no new render target |
| **Forced LOD** | `KitBrowser::ForceLod`. The list comes from the loaded kit |
| **Finish view** | `KitViewControls::finish` and `KitBrowser::FinishColor` |
| **Debug views** | `DebugViewPass::identity_mode_names` feeds one menu for the world view. The static view offers only modes it supports |
| **Split wipe** | Render A and B into two slots. Draw each image clipped at the divider. No shader change. Cost is two renders when either side changes |
| **Turntable** | An animated yaw in the live view. Evidence capture runs `StaticRenderer` with the same inputs, so the PNG does not depend on window size or UI scale |

World picking uses `GBufferDiagnosticCapture`, whose diagnostic targets have a real cost. It runs on demand,
never every frame. A pick returns the revision it was taken at. The UI drops a result whose revision is stale.

A split wipe in the live world is valid only while paused. Otherwise the two halves show different ticks.

### 4.6 Contracts that Studio must keep

**Frame attribution.** `test/rendering/test_frame_attribution_wiring.py` reads production sources, so a tidy
refactor can break it. The relevant cases are:

| Test case | Rule for Studio |
| --- | --- |
| `test_ui_group_covers_hud_menus_and_debug_overlay` | The overlay draws through the existing `ImGuiBackend::render` call inside the `UI` group in `main_client.cpp` |
| `test_every_gl_allocation_has_an_object_label` | New GL objects under `rendering` need labels. Shared Studio code creates none |
| `test_every_program_creation_has_a_live_startup_prewarm_or_exemption` | Shared Studio code creates no programs |
| `test_cached_presentations_end_at_every_swap` | The overlay adds no swap |
| `test_new_queries_are_opt_in_and_keep_the_nonblocking_ring` | The profiler reads existing timers. It adds no blocking query |
| `test_authored_static_draws_are_fed_only_by_the_developer_kit_browser` | See section 4.4 |

**Shader identity.** There are three separate contracts:

1. `ShaderHashContract` limits sine-based noise hashes in `res/shaders`. Studio adds no shader there.
2. `tools/ci/shader_sources.py` pins embedded UI shader sources. Only the docking repin touches it.
3. `StaticPreviewSourceIdentity` binds preview evidence to its inputs. `StaticViewport` joins that input list.

Studio's shader panel calls `reload_all_shaders` and `reload_shader`. It shows the returned
`ShaderReloadReport`. It never writes shader source.

**Render graph.** `RenderGraph.h` is header-only CPU code. The inspector calls `plan_frame` with the frame's
facts and draws the `live`, `idle` and `pruned` nodes. Studio adds no node.

### 4.7 Truthful telemetry

Every value carries its source, age and quality. The UI must show the difference.

| Value | Source | Required label |
| --- | --- | --- |
| Per-pass GPU time | `RenderPassFrameStats` | Two frames late. "Unavailable" when `gpu_timers_supported` is false |
| CPU stages | `frame_stage_trace`, `FrameRecorder` | Measured |
| Video memory | `RuntimeRenderStats::estimated_vram_bytes`, `allocation_ledger` | **Estimated**, tracked allocations only |
| Texture pool | `texture_pool_meter` | Measured pool occupancy |
| Graph state | `frame_pruned_passes`, `RenderGraphPlan` | Exact |
| Software renderer | Renderer string | "Software renderer. Timings are not performance evidence" |

```cpp
enum class SampleQuality : std::uint8_t { Exact, Measured, Estimated, Unavailable };

struct TelemetrySample {
    double value = 0;
    std::uint64_t frame = 0;
    SampleQuality quality = SampleQuality::Unavailable;
    std::string_view unit;
    std::string_view reason;   // Required when unavailable.
};
```

A missing sample is a gap in the plot. It is never drawn as zero.

### 4.8 Moving to Diligent

Panels, documents and gizmos do not change. The following work is needed:

- A Vulkan `ImGuiBackend` implementation behind the same header.
- `BorrowedImage::native` carries a backend token. The adapter turns it into a descriptor.
- Explicit layout transitions before the panel samples a viewport.
- Deferred destruction. A retired target stays alive until its last frame completes.
- Optional shared memory handles for the worker view.

The surface should request a backend and show the effective one. A Vulkan request must fail with a reason. It
must not fall back to OpenGL silently.

## 5. Authoring pipelines

Every pipeline follows the same path: open, validate, edit, preview, compile, compare, then save or export.

### 5.1 World and terrain

**Exists.** `WorldGenViewer` keeps a separate `SHIELD_WorldSystem` for previews, with parameters, undo and
export. `LandmarkVolumes` provides `protect_radius`, `protect_cone`, `frame`, `attract` and `allows_prop`.
`PrepareTerrainVoxelEdit`, `EditTerrainVoxel` and `PublishTerrainVoxelEdits` edit terrain.

**Studio view.** Layers for height, caves, water, collision and far LOD. The far layer carries a standing
notice: far LOD omits caves and edits.

**Landmarks.** Volumes are drawn as handles. They are published through `FoliagePass::set_landmark_volumes`
and affect presentation only. Changing them alters neither saves nor authority hashes. `attract` accepts at
most 4096 candidates, so the inspector validates before preview.

**Brushes.** Studio records intent, not voxels:

```json
{
  "schema": "luminumbra.terrain_patch.v1",
  "base": {
    "preset_sha256": "<sha256>",
    "seed": "424242",
    "authority_rules_revision": 25,
    "terrain_mesher_revision": 1
  },
  "operations": [
    { "op": "dig",  "center_mm": [12000, 64000, -8000], "radius_mm": 3000 },
    { "op": "fill", "center_mm": [12000, 64000, -8000], "radius_mm": 1500 }
  ],
  "expected": { "terrain_sub_hash": "<hash>" }
}
```

- Coordinates are integer millimetres. Order is significant.
- The worker replays the list on a fresh scratch world and records the terrain sub-hash.
- Import refuses a different base. It never tries to move edits onto new terrain.
- Undo rebuilds from a checkpoint. A fill is not the inverse of a dig.
- `TerrainEditRoster` already demonstrates dig, fill, paint, save, reload and hash comparison. It is the model
  for the test.

No shipping code consumes this manifest today. Turning a patch into world content needs a separate engine
decision and possibly a rules revision.

### 5.2 Ecotope and biome graph

**Exists.** `EcotopeGraph` has nine node kinds: Pool, Density, Requires, Excludes, Falloff, CultureFilter,
PassOrder, FieldWrite and RuleOutput. It provides `FromJson`, `FromEcotopeJson`, `toJson`, `compileToIr` and
`irHash`. Layout is a sidecar that compilation ignores.

```text
ecotope.v1 JSON --FromEcotopeJson--> graph --compileToIr--> ecotope.v1 IR --> EcotopePreview
Luau source -----LowerLuau---------> ecotope.v1 JSON (one way)
```

Rules for the canvas:

- Moving a node must not change `irHash`. This is the first test to write.
- Limits come from the header: 1024 nodes, 4096 edges, 256 comments and 256 KiB.
- **Luau is one way.** A graph cannot regenerate the author's source. Opening a `.luau` file shows a
  read-only graph. "Fork to graph" creates a new document and leaves the script alone.
- An invalid graph keeps the last good preview and marks the failing node.

**Heatmap.** `EcotopePreview::sites` and `layers` give the accepted sites. The panel bins them on the CPU by
ecotope or pass. This shows *accepted placements for this seed and region*. It is not a probability field, and
the legend must say so. A seed sweep can show variation as a separate view.

**Custom nodes.** A node pack supplies macros that expand to the nine existing kinds. It cannot add
evaluation semantics. New semantics belong in the engine compiler with a schema change.

### 5.3 Props, materials and Blender

**Exists.** `KitBrowser`, `asset_processor`, `kit_turntable.py`, `physical_materials.json` and the Blender
5.2.5 LTS tools under `tools/blender`. The project rule is that only immutable manifests and GLB files cross
from Blender. The engine has no live Blender dependency.

```text
Blender 5.2.5 -> export + receipt -> staging directory
   -> StudioLiveWatcher (stable digest) -> asset_processor (child process)
   -> validation -> new immutable KitBrowser snapshot -> viewport
```

- The watcher reacts to a completed receipt, not to a GLB that is still being written.
- Compilation writes to a new content-addressed directory. The old kit stays visible until the new one passes.
- `KitResidency` limits apply: 16 kits, 512 MiB per kit and 1 GiB in total. Refusals show the diagnostic.
- A "send to Blender" action launches the configured executable with an explicit file. Studio checks for the
  5.2.5 pin and refuses evidence from other versions.
- Studio never publishes a kit or edits `parts-library/pins.json`.

**Materials.** Two concepts must stay visibly separate:

| | Physical material | Render finish |
| --- | --- | --- |
| Source | `data/common/physical_materials.json` | Kit manifest and texture bindings |
| Owns | Friction, density, sounds, acoustics, wetness, burn, break energy, albedo band | Maps, factors, finish class |
| Loader | `PhysicalMaterialRegistry` | Kit loaders and `StaticMaterialPlanes` |
| Risk | Can affect simulation | Presentation |

A physical material edit is a draft until exported. The inspector marks fields that can affect simulation. An
albedo outside the material's declared luminance band is a warning on the material sphere.

### 5.4 Atmosphere, lighting and acoustics

**Lighting.** `RenderPipeline` exposes time of day and hold, season, moon, exposure, volumetrics, weather,
clouds and snow. Studio drives these through one lease. `app/AuthoringTools.h` already models an environment
preview. A lookdev preset stores these values with a schema. It is not world state.

Reference views matter more than sliders. A lookdev board renders one camera at dawn, noon, dusk and night,
in clear and storm conditions. Each tile stores its inputs, so it can be reproduced.

**Acoustics.** The panel uses `AcousticMaterialTable`, `AudioPropagationSystem` and `EnvironmentalAudioModel`.

| View | Shows |
| --- | --- |
| Material bands | Absorption, scattering and transmission at low, mid and high |
| Occlusion ray | Source, listener, hits and the resulting per-band path |
| Reverb probe | Parameters chosen by the environment model at the listener |

The current reverb is a delay-based proxy. The UI must call it **"reverb proxy"** and must not show an
impulse response or RT60 that the engine does not compute. The panel should also flag a disagreement between
the acoustic values in `physical_materials.json` and `acoustic_materials.json`. Whether they should be merged
is an engine question.

Analysis works without an audio device. `NullAudioManager` supports headless tests.

### 5.5 Mods, Luau, replay and qualification

**Mods.** The editor runs `ModManifest::Parse`, `Validate` and the dependency solver on each change. It shows
tier, residency and the reason for each refusal. Native plugins need an expected SHA-256 and an explicit trust
grant. Studio displays the hash and never fills in trust for the user.

**Luau console.** `LuaState` has no execution or memory budget, and `SimScriptHost` fuel counts commands but
cannot interrupt a VM. The console therefore runs in the worker with a deadline. A timeout kills the worker.
Results show the returned number, diagnostic and staged commands. The in-game overlay offers manifest
inspection only until a bounded VM exists.

**Replay.** `ReplayStream` stores a forward stream in the `LREC1` format. It has no random access.

- Playing forward applies recorded input on a scratch world.
- Scrubbing back restores the nearest checkpoint and simulates forward.
- Checkpoints are temporary worker data. They are never written into the replay.
- The timeline marks verified ticks, estimated positions and the first hash divergence.

**Qualification.** The runner starts the existing Python tools. `tools/qualify/native_plan.py` defines plans,
jobs, observations and states. Studio renders those results and does not reinterpret a verdict.

- A run records its command, build identity and receipt path.
- "Not run", "refused" and "failed" are different states.
- Native capture jobs must pass `--hidden-window`.
- Closing Studio asks whether to stop a running job.

## 6. Extension and configuration contracts

### 6.1 Panel modules

```cpp
namespace Luminumbra::Studio {

struct PanelDescriptor {
    std::string id;                       // "kits.browser". Stable and namespaced.
    std::string title;
    std::string category;
    std::vector<std::string> required;    // Capability names, for example "viewport.static".
    std::vector<Client::UI::Parameter> parameters;
    bool allowed_in_game = false;
};

class IStudioPanelModule {
public:
    virtual ~IStudioPanelModule() = default;
    virtual const PanelDescriptor& Describe() const = 0;
    virtual void Attach(IStudioServices& services) = 0;
    virtual void Draw(PanelFrame& frame) = 0;     // Only called while visible.
    virtual void Detach() noexcept = 0;
};

class IViewportOverlayExtension {
public:
    virtual ~IViewportOverlayExtension() = default;
    virtual std::string_view Id() const = 0;
    virtual bool Supports(ViewportKind kind) const = 0;
    virtual void Draw(const ViewportOverlayContext& context, OverlayDrawList& out) = 0;
    virtual std::optional<GizmoResult> Interact(const GizmoInput&) { return std::nullopt; }
};

} // namespace Luminumbra::Studio
```

- Registration seals at startup, as developer definitions do now.
- Duplicate IDs and bindings are refused with both owners named.
- `OverlayDrawList` offers lines, polygons, points and labels in world space. It hides ImGui and the renderer.
- A gizmo returns a proposed change. The host turns it into a transaction, so all gizmos get undo.
- First-party panels use this contract with no private access.

### 6.2 Property reflection

`UI::Parameter` covers booleans, integers, doubles and strings with ranges, choices and units. Studio extends
it with a descriptor. It does not replace it.

```cpp
enum class PropertyDomain : std::uint8_t { Presentation, Content, Simulation };

struct PropertyDescriptor {
    Client::UI::Parameter parameter;
    std::string pointer;               // JSON pointer in the owning document.
    PropertyDomain domain = PropertyDomain::Presentation;
    std::string editor;                // "slider", "colour", "curve", "asset", "bands".
};
```

Descriptors are generated from the JSON schemas in `docs/schemas`, with a small editor-hint file beside each.
The schema remains the authority for validity. An unknown editor hint falls back to a plain field.

### 6.3 Extension tiers

| Tier | Mechanism | Can do | Cannot do |
| --- | --- | --- | --- |
| Data | Manifest in a pack | Presets, workspaces, material sets, graph macros | Run code |
| Luau tool | Sandboxed tool host (proposed) | Panels from properties, overlays, commands on open documents | File, network, simulation or UI library access |
| Native C ABI | Trusted plugin with hash and grant | Custom panels, overlays, importers | Pass C++ objects or call ImGui |
| First party | C++ module | Everything above | Break the core dependency rules |

The Luau host needs new work: an instruction interrupt, a memory cap and per-tool globals. `LuaState` must not
be reused for it.

The C table follows `include/luminumbra/abi/body_feature.h`:

```c
#define LUM_STUDIO_API_MAJOR 1u
#define LUM_STUDIO_API_MINOR 0u
#define LUM_STUDIO_PANEL_REGISTER_PROC "luminumbra_studio_panel_register_v1"

typedef struct LumStudioPanelDesc {
    uint32_t struct_size;
    uint16_t api_major;
    uint16_t api_minor;
    const char* id;
    const char* title;
    const char* properties_json;   /* Property descriptors, UTF-8 */
    uint32_t properties_size;
} LumStudioPanelDesc;

typedef struct LumStudioPanelTable {
    uint32_t struct_size;
    void* user;
    int32_t (*changed)(void* user, const char* pointer, const uint8_t* value, uint32_t size);
    int32_t (*overlay)(void* user, uint8_t* commands, uint32_t capacity, uint32_t* written);
    void (*detach)(void* user);
} LumStudioPanelTable;
```

Studio plugins use client residency (`residency = 0`). A host that is not Studio returns null for the
procedure name, so the same plugin still loads in a game. Native code is trusted, not sandboxed. The UI must
say that. There is no native hot reload.

### 6.4 `studio_workspace.v1`

```json
{
  "schema": "luminumbra.studio_workspace.v1",
  "id": "props",
  "extends": "studio.default",
  "theme": { "id": "C", "density": "compact", "ui_scale": 1.0 },
  "layout": {
    "split": "horizontal", "ratio": 0.22,
    "first": { "tabs": ["kits.browser", "project.files"] },
    "second": {
      "split": "horizontal", "ratio": 0.72,
      "first": {
        "split": "vertical", "ratio": 0.75,
        "first": { "tabs": ["viewport.main"] },
        "second": { "tabs": ["console.log", "jobs.list"] }
      },
      "second": { "tabs": ["inspector.properties"] }
    }
  },
  "keymap": [
    { "command": "palette.open", "chord": "Ctrl+K", "scope": "global" },
    { "command": "viewport.frame_selection", "chord": "F", "scope": "viewport" }
  ],
  "toolbars": [
    { "id": "viewport.main", "items": ["gizmo.move", "gizmo.rotate", "view.wipe"] }
  ],
  "panels": { "kits.browser": { "show_finish": true } }
}
```

Resolution order, later wins: engine default, mode preset, pack, project, user.

- Merging is by key. `layout` is replaced as a whole.
- An unknown panel keeps its slot and shows the missing ID. It is not deleted on save.
- Users save only their differences.
- A pack may suggest bindings but cannot override a user binding.
- The file has no paths, secrets or trust grants.
- Themes accept only the existing `ui/Theme.h` roles.
- `DockLayout.cpp` is the only file that uses ImGui's internal dock builder.

**Input.** The overlay registers through `UiInputService`, so the game does not also receive the keys.
`Ctrl+K` is a proposed binding. It must pass the existing conflict check in `DeveloperBindings`.

## 7. Modules and CMake targets

### 7.1 Layout

```text
src/luminumbra_studio/
  CMakeLists.txt
  core/      Document.h  DocumentStore.h  CommandStack.h  Module.h  Services.h
             Workspace.h  Telemetry.h  Watcher.h  Property.h
  ui/        StudioShell.h  Palette.h  DockLayout.h  Inspector.h  NodeCanvas.h  Timeline.h
  panels/    kits/  materials/  world/  ecotope/  environment/  acoustics/  mods/  profiler/
src/luminumbra_client/app/
  StudioOverlayHost.{h,cpp}        GameViewportHost and service bindings
include/luminumbra/
  abi/studio_panel.h
  rendering/BorrowedImage.h        Plain data. The core never includes the renderer
  rendering/StaticViewport.h
tools/studio/
  CMakeLists.txt
  app/       main.cpp  AppWindow.{h,cpp}
  viewport/  StaticViewportHost.{h,cpp}  WorkerViewportHost.{h,cpp}
  worker/    main.cpp  WorldJobs.{h,cpp}
  ipc/       StudioProtocol.{h,cpp}
  package/   manifest.json  package.py
test/studio/
docs/schemas/   studio-workspace.v1, studio-project.v1, terrain-patch.v1
```

### 7.2 Targets

| Target | Kind | Links | Must not link |
| --- | --- | --- | --- |
| `luminumbra_studio_core` | STATIC | `nlohmann_json`, `Luminumbra::ModuleContracts`, `luminumbra_commands` | ImGui, GL, client, static renderer |
| `luminumbra_studio_ui` | STATIC | `luminumbra_studio_core`, `imgui_core` | GLFW, GL, client, static renderer |
| `luminumbra_studio_panels` | STATIC | `luminumbra_studio_ui`, authoring libraries | Client, static renderer |
| `luminumbra_studio_ipc` | STATIC | `luminumbra_studio_core` | ImGui, GL |
| `luminumbra_studio_viewport` | STATIC | `luminumbra_render_static`, `luminumbra_studio_ipc` | `luminumbra_client` |
| `luminumbra_studio_app` | EXE, output `luminumbra_studio` | panels, viewport, `imgui_glfw_gl3` | `luminumbra_client` |
| `luminumbra_studio_worker` | EXE | `luminumbra_client`, `luminumbra_studio_ipc` | ImGui panels, static renderer |

```cmake
option(LUMINUMBRA_ENABLE_STUDIO "Build the Studio application and worker" OFF)

add_library(luminumbra_studio_core STATIC ...)
target_include_directories(luminumbra_studio_core PUBLIC "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(luminumbra_studio_core
    PUBLIC nlohmann_json::nlohmann_json Luminumbra::ModuleContracts luminumbra_commands)
luminumbra_configure_first_party_target(luminumbra_studio_core)

if(LUMINUMBRA_ENABLE_STUDIO)
  if(NOT LUMINUMBRA_ENABLE_STATIC_PREVIEW)
    message(FATAL_ERROR "Studio requires LUMINUMBRA_ENABLE_STATIC_PREVIEW=ON")
  endif()
  add_executable(luminumbra_studio_app ...)
  set_target_properties(luminumbra_studio_app PROPERTIES OUTPUT_NAME luminumbra_studio)
  target_link_libraries(luminumbra_studio_app PRIVATE
      luminumbra_studio_panels luminumbra_studio_viewport imgui_glfw_gl3)
  luminumbra_configure_first_party_target(luminumbra_studio_app)
endif()
```

The shared libraries build with the client and do not depend on the Studio option.

### 7.3 Extraction order

Move code without changing behaviour. Leave forwarding headers so current includes and the source-reading
tests keep working.

| Now | Moves to | Obstacle |
| --- | --- | --- |
| `ui/core/Parameter.h`, `ui/Theme.h` | `core` | None expected. Both are light headers |
| `debug/DeveloperWidgetRegistry.*`, `DeveloperCommandRegistry.*`, `AuthoringParameters.h` | `core` | Check each include first |
| `debug/DeveloperConsole*.cpp`, `debug/widgets/DeveloperWidgetUi.*` | `ui` | The edge dock is replaced by docking |
| `app/KitBrowser.*` | `panels/kits` | Uses client content and rendering types. Its static snapshot types need a neutral home |
| `app/KitBrowserPanel.*` | Split. View to `panels/kits`, adapter stays | The adapter must keep its path for the attribution test |
| `rendering/rhi/gl/ImGuiBackend.cpp` | Stays. Also compiled for the app | It references debug and preview types, so split out the core functions |

`KitBrowser` is the riskiest move. If its dependencies resist, the first milestone compiles its sources into
the app-side viewport library, following the way `luminumbra_render_static` compiles production units.

### 7.4 Interfaces

```cpp
namespace Luminumbra::Studio {

using DocumentId = std::uint64_t;
using Revision = std::uint64_t;

// ---- Documents -----------------------------------------------------------
struct Diagnostic {
    enum class Severity : std::uint8_t { Info, Warning, Error } severity;
    std::string pointer;
    std::string message;
};

struct DocumentSnapshot {
    DocumentId id = 0;
    Revision revision = 0;
    std::string schema;
    std::string source_sha256;                      // Digest when opened or last saved.
    std::shared_ptr<const nlohmann::json> value;    // Immutable.
};

enum class SaveResult : std::uint8_t { Saved, Unchanged, Conflict, Invalid, IoError };

class StudioDocumentStore {
public:
    std::optional<DocumentId> Open(const std::filesystem::path& path, std::vector<Diagnostic>& out);
    DocumentSnapshot Snapshot(DocumentId id) const;
    std::vector<Diagnostic> Validate(DocumentId id) const;
    SaveResult Save(DocumentId id);                 // Temporary file, flush, atomic replace.
    bool Dirty(DocumentId id) const;
};

// ---- Transactions --------------------------------------------------------
struct PatchOperation {
    enum class Kind : std::uint8_t { Add, Remove, Replace } kind;
    std::string pointer;
    nlohmann::json before;
    nlohmann::json after;
};

struct StudioCommand {
    std::string label;                              // Shown in the undo list.
    std::string merge_key;                          // Empty means never merge.
    std::vector<std::pair<DocumentId, PatchOperation>> operations;
};

class StudioCommandStack {
public:
    struct Limits { std::size_t entries = 1024; std::size_t bytes = 64u << 20; };
    explicit StudioCommandStack(StudioDocumentStore& documents, Limits limits = {});
    bool Execute(StudioCommand command, std::vector<Diagnostic>& out);   // All or nothing.
    void EndMerge();                                                     // On mouse release.
    bool Undo();
    bool Redo();
    Revision Current() const noexcept;
};

// ---- Viewports -----------------------------------------------------------
enum class ViewportKind : std::uint8_t { Static, World, LiveGame };

struct ViewportCapabilities {
    bool forced_lod = false;
    bool finish_view = false;
    bool identity_pick = false;
    bool world_debug_views = false;
    std::uint32_t slots = 1;
};

struct ViewportRequest {
    std::uint32_t slot = 0;
    Rendering::RenderViewDescription view;
    Revision overlay = 0;
    std::string debug_view;                         // Empty means the normal image.
};

struct ViewportImage {
    Rendering::BorrowedImage image;
    Revision overlay = 0;                           // What the pixels actually show.
    bool stale = false;
    std::string unavailable;                        // Reason, when there is no image.
};

struct PickResult {
    Revision overlay = 0;
    std::string object;
    std::optional<std::array<double, 3>> position;
};

class IStudioViewportHost {
public:
    virtual ~IStudioViewportHost() = default;
    virtual ViewportKind Kind() const noexcept = 0;
    virtual ViewportCapabilities Capabilities() const = 0;
    virtual ViewportImage Render(const ViewportRequest& request) = 0;    // Never blocks on a worker.
    virtual std::uint64_t RequestPick(std::uint32_t slot, int x, int y) = 0;
    virtual std::optional<PickResult> TakePick(std::uint64_t ticket) = 0;
};

// ---- File watching -------------------------------------------------------
struct FileChange {
    std::filesystem::path path;
    std::string sha256;                             // Empty when removed.
};

class StudioLiveWatcher {
public:
    struct Options {
        std::chrono::milliseconds settle{250};      // Size and digest must be stable this long.
        std::size_t max_files = 8192;
    };
    StudioLiveWatcher(std::vector<std::filesystem::path> roots, Options options);
    std::vector<FileChange> Poll();                 // Called on the UI thread.
};

} // namespace Luminumbra::Studio
```

The watcher starts as a portable scan of size and modification time, with a digest on change. Native
notification APIs can be added later as a hint that triggers a scan. They drop events under load, so they
cannot be the source of truth.

**Threads.** One UI and GL thread. File scans, digests and validation run on workers and return immutable
results. Panels never wait.

## 8. Roadmap

Each milestone ends with something usable. Milestones are ordered by risk, not by date.

### 8.1 M0: vertical slice

**Outcome.** A standalone window shows a real kit rendered by `luminumbra_render_static`. The Kit Browser and
Material inspector drive it. The same Kit Browser panel opens in the game overlay.

| Issue | Scope | Depends on |
| --- | --- | --- |
| S0.1 | Docking repin and `imgui_core` split. In-game console unchanged | None |
| S0.2 | `StaticViewport` borrowed-context API | None |
| S0.3 | Extract parameter, theme, registry and command code into `core` and `ui` | S0.1 |
| S0.4 | Document store and command stack | S0.3 |
| S0.5 | App shell: window, docking, palette, Theme C, `studio_workspace.v1` loader | S0.1, S0.3 |
| S0.6 | Kit Browser panel split, with static and game adapters | S0.2, S0.3 |
| S0.7 | Material inspector: read `physical_materials.json`, edit a draft, export | S0.4, S0.6 |
| S0.8 | Headless smoke test and dependency closure test | S0.5, S0.6 |

S0.1 and S0.2 are independent and should start together. S0.2 carries the most technical risk.

**M0 excludes** worlds, the worker, node graphs, plugins and packaging.

### 8.2 M1 to M4

| Milestone | Outcome | Main issues |
| --- | --- | --- |
| **M1: Props and overlay** | Full kit workflow and a useful in-game overlay | Watcher and `asset_processor` jobs. Split wipe. LOD and finish tools. Turntable evidence. Blender round trip. Profiler and graph panels. Twin-hash test |
| **M2: Worlds** | Worker-backed world view | `studio_ipc.v1`. Worker supervision. World camera, picking and debug views. Landmark handles. Terrain patches. Environment lease |
| **M3: Graphs and extension** | Ecotope canvas and third-party tools | `NodeCanvas`. Heatmap. Acoustics panel. C ABI table. Bounded Luau tool host. Mod validation |
| **M4: Complete Studio** | Five modes and portable packages | Replay timeline. Qualification runner. Session recovery. Workspace editor. Windows and Linux archives with SBOM and notices |

**Packaging.** Archives contain the app, worker, `luminumbra_render_static`, shaders, fonts, fixtures, licences
and an SBOM. They contain no game pack. A packaged build must start from a read-only directory whose path has
spaces and non-ASCII characters. The project currently publishes source only, so releasing binaries needs an
owner decision.

### 8.3 Test contracts

Each test is written first and shown to fail for the stated reason.

| Test (proposed) | Red before | Green after | Lane |
| --- | --- | --- | --- |
| `StudioDependencyClosure` | A probe that links the client into `studio_ui` is accepted | The probe is refused and real targets pass | CPU |
| `StudioCommandStack` | A failing second operation leaves the first applied | Document bytes match the original. Undo then redo is byte-identical | CPU |
| `StudioSaveConflict` | An external edit is overwritten | Save returns `Conflict` and the file is unchanged | CPU |
| `StudioWorkspaceRoundTrip` | An unknown panel is lost on save | It is preserved | CPU |
| `StudioPanelsImGui` | A panel missing a capability crashes or appears blank | It shows the reason | CPU, `imgui_core` only |
| `StudioViewportSoftwareGL` | A corrupted clip or framebuffer state survives a render | State is restored. The texture has kit coverage | llvmpipe |
| `StudioViewportMatchesCapture` | Two paths disagree | Texture readback equals `StaticRenderer` for the same inputs | llvmpipe |
| `StudioAppSmokeSoftwareGL` | No executable | Loads a fixture, selects a part, edits, undoes, captures and exits with 0 | llvmpipe |
| `StudioOverlayHashNeutral` | A panel that writes simulation state goes unnoticed | A planted write is caught. Normal use gives equal hashes | Headless and llvmpipe |
| `StudioIpcRefusals` | A stale or altered record is accepted | Each control is refused | CPU |
| `EcotopeLayoutHashNeutral` | A layout change that alters IR is missed | `irHash` is unchanged | CPU |
| `TerrainPatchReplay` | Reordered operations are accepted as equal | Order is enforced and two replays match | CPU |

**Headless smoke.** The software GL tests reuse `run_software_gl.py` with Xvfb on Linux. Windows CI already
stages Mesa llvmpipe, and a GL skip there is a hard failure. Studio follows the same rule.

```sh
luminumbra_studio --smoke test/studio/fixtures/m0-smoke.json --hidden-window \
  --require-software-renderer --output build/studio-smoke
```

The smoke script is a list of commands from the public command registry. It tests what a user can invoke, with
no test-only paths. It writes `result.json`, a capture and the final workspace. Assertions use structure,
coverage and document bytes. llvmpipe timings are never used as a performance result.

### 8.4 Risks

| Risk | Early signal | Mitigation |
| --- | --- | --- |
| GL state leaks between the static renderer and ImGui | Wrong clipping or a blank UI after a viewport render | Build S0.2 first with a hostile-state test |
| Docking repin changes the in-game console | `developer_console_imgui_test` or UI review differs | Land S0.1 alone |
| `KitBrowser` pulls in the client | Closure test fails | Compile its units into the viewport library until types are split |
| The attribution test rejects moved code | Failure on a file path | Move in small steps. Keep adapters at their current paths |
| World frames feel slow through the worker | Input-to-image latency in the profiler | Render at panel size, drop stale frames, then add shared handles |
| Two UI systems drift visually | Theme C differs between HUD and tools | Both read `ui/Theme.h`. Carbon owns one token sheet |
| Studio becomes a second engine | Panels gain their own compilers or loaders | Panels call engine code. Reviews reject duplicate parsers |
| Plugin API freezes too early | First-party panels need private access | Publish the ABI in M3, after our own panels have used the contract |

## 9. Key decisions

1. **ImGui docking is the shared tool UI.** RmlUi stays for shipping game UI. No WebView.
2. **One core with two hosts.** The app and the overlay register the same panels.
3. **Shared code lives in `src/luminumbra_studio`.** Only desktop code lives in `tools/studio`.
4. **Kits render in process with no copy.** `StaticViewport` exposes the texture that already exists.
5. **Worlds run in a worker.** It uses a new protocol. The Blender viewport wire stays frozen.
6. **Edits are transactions on documents.** Previews are overlays. Saves check the source digest.
7. **The overlay is read-only for simulation by default.** Granted edits taint the session.
8. **Gizmos and split wipe need no shader or render graph change.**
9. **Telemetry states its quality.** Estimates and gaps are visible.
10. **Extensions describe UI as data.** No plugin receives an ImGui or renderer pointer.

## 10. Questions for Carbon

1. **Density.** What row height, type scale and spacing should the inspector use? The console uses Lora Medium
   at 16 px today. Does dense numeric data need a second typeface, and which licensed font?
2. **Overlay footprint.** Should the in-game overlay open as edge drawers around the live frame, or as the
   docked layout with a transparent centre?
3. **Entry points.** F1 opens the current hub. Should `Ctrl+K` open the palette directly, with F1 kept for the
   full overlay?
4. **Edit states.** We need distinct visuals for draft, saved, exported, conflicting and tainted. Which of
   these deserve persistent chrome?
5. **Simulation warning.** How should a field that can affect simulation look, without making every inspector
   seem dangerous?
6. **Telemetry quality.** What visual language separates exact, measured, estimated and unavailable values
   without relying on colour alone?
7. **Node canvas.** Should the ecotope graph read left to right by data flow, or top to bottom by pass order?
8. **Split wipe.** Is a draggable divider enough, or are side-by-side and blink comparison needed in M1?
9. **Mode switching.** Are the five modes top-level tabs, or workspace presets reached from the palette?
10. **Icons.** The widget registry already has an icon field. Who supplies the set, and under what licence?

Questions 1, 2 and 4 block M0 visual work. The rest can wait for M1.

## 11. Open engine questions

- Which docking tag and commit do we pin?
- Should tainting also apply to existing console commands that change simulation?
- Will the engine ever consume `terrain_patch.v1` as shipped content?
- Should the two acoustic material sources be merged?
- When do Vulkan surface work and shared handles become available to Studio?
- Will Studio ship as a binary, given the current source-only policy?
