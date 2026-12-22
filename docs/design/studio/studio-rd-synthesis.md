# Luminumbra Studio: synthesis, live architecture and delivery plan

Status: **APPROVED** (owner alignment locked 2026-12-22). Source facts were audited against the current `devel` tree on 2026-12-22.

> **Locked Owner Decisions (2026-12-22 Alignment Session):**
> 1. **Product & Target Games:** Target **five core archetypes** — (1) Open-world survival/exploration, (2) **GTA 6 / Crysis / Arma-scale high-fidelity open-world action, combined-arms & First-Person Shooters (FPSs)** (16+ km streaming worlds & sightlines, physical destruction, vehicles/traversal, crisp low-latency 1st/3rd-person combat), (3) Co-op continuing-host worlds, (4) Systemic RPGs/world-builders, and (5) **Garry's Mod-style ultra-extensible physics, scripting & richly modded sandboxes** (5 declared mod tiers, live Luau/plugin iteration, community-built gamemodes & tools). Explicit non-goals remain: no Blender/Maya/DAW replacement, no single-shard MMO, no mobile/console/web/macOS in this milestone, no live editing public servers, and no auto-merging agents.
> 2. **Visual Craft & Hardware Baseline:** Push visual quality **toward photorealism** (GTA 6 / Crysis-grade high-fidelity PBR, dense micro-detail, physically grounded reflections/GI/volumetrics/contact shadows, raster reference + hybrid RT), accepting a heavier GPU/VRAM baseline (RTX 3060 12 GB entry-recommended; RTX 5070 12 GB / 5070 Ti 16 GB creator/ultra) rather than anchoring fidelity down to GTX 1060 6 GB.
> 3. **Schedule:** **Start Studio W0+ after Milestone #6 (`v0.7.0 — Rendering foundation`, Vulkan backend) lands**, targeting the Vulkan RHI backend directly to avoid throwaway GL-to-Vulkan viewport rework.
> 4. **Native Plugin Live Reload:** Add versioned `serialize_state` / `deserialize_state` callbacks to the **C Plugin ABI** (`LS-13`) so trusted native plugins hot-swap **in-place** inside the isolated worker (failing closed to `SessionCheckpoint` restore if deserialization fails or a plugin omits state hooks).
> 5. **AI-Forward Agent Autonomy:** Agents may **auto-accept cosmetic patches** under a semantic lease when **both Tier 0 (engine invariants) AND Tier 1 (local VLM critique) pass**, with one-key rollback always preserved; **human approval remains mandatory** for VQ Promotion -> PR and for all SimData/authority/script/plugin edits.
> 6. **Distribution:** Ship **unsigned preview Studio binaries** (Linux x64 + Windows x64, SHA-256 digests, separate from the game download) first, moving to signed releases later.

This document joins the [architecture blueprint](studio-architecture-rd.md), the [UX design](studio-design.md),
external live-orchestrator bridge requirements, and industry research. Where earlier notes disagree
with the source tree, this document follows the source. The machine-readable plan is `studio-taskgraph.json`.

## Summary

**Recommendation:** build one authoring core with two hosts, a standalone Studio app and an in-game overlay.
Use Dear ImGui docking for both. Run full game sessions in a supervised worker process. Let agents reach
Studio only through an opt-in bridge that stages, previews and rolls back typed patches.

| Topic | Verdict |
| --- | --- |
| Interface | Dear ImGui docking for all Studio UI. RmlUi stays the player UI and is something Studio previews. |
| Viewport | A new `StaticViewport` renders in the host's GL context. `StaticRenderer` stays the capture API. |
| Channel wipe | A scissor around the existing `debug_view` draw. It becomes *idle* when off; it cannot be pruned. |
| Agent A/B | Two retained images clipped by the UI. No render-graph change. |
| Checkpoint | Does not exist. Build a correct one first, then make it fast. Under 5 ms is a target, not a fact. |
| Bridge | Studio connects out to Banso on loopback. The engine never opens a listener. |
| Far preview | `ComputeFarEditedAffectedSet` works before saving. It counts bricks and tiles, not bytes. |
| Cave collision | Multilayer collision already exists in source. The overlay draws it. |

Three things cost more than the earlier documents assume:

1. **Session checkpoints.** State is spread across many owners, and no rollback API exists.
2. **Agent frame capture.** `AsyncReadbackRing` copies buffers only, so textures need a new path.
3. **Live scripts and native plugins.** No contract preserves their state across a swap.

**What was not checked.** Nothing was built, run or timed. Banso endpoints and ports come from the Banso input,
not from its source. The mock-up was searched for engine claims, not reviewed line by line. Existing GitHub
milestones and issues could not be read, so overlap must be checked before issues are created.

## 1. Answers to the technical questions

The brief groups the questions into six. `studio-design.md` lists eleven in its section 9, although its
introduction says eight. The six answers below cover the architecture; the table after them closes the other five.

### 1.1 One interface toolkit, or two?

**Verdict: Dear ImGui docking for Studio and the overlay. RmlUi for shipping player UI only.**

- `vendor/CMakeLists.txt` pins Dear ImGui `v1.92.1`, which has no docking. A pinned docking commit is needed.
- The `imgui` target links GLFW, glad and OpenGL. Split out a GL-free `imgui_core` so panels can be tested
  without a context. `test/CMakeLists.txt` already compiles the core sources this way for one test.
- `rendering/rhi/ImGuiBackend.h` already supports renderer-only setup: `initialize(GLFWwindow* window = nullptr)`.
  Its `image(const PreviewImage&)` returns a texture reference that is valid for the frame.
- Leave multi-viewport off in the game client. Detached windows belong to the standalone app.
- RmlUi documents appear in Studio as preview content. They never host Studio controls.

### 1.2 Can `debug_view` split the viewport, and does Agent A/B need a graph hook?

**Verdict: the channel wipe is a small change. Agent A/B needs no graph change.**

*Channel wipe.* `RenderPipeline::execute_stage_debug_view` already does no GL drawing when the mode is `None`.
When on, it sets a full viewport and calls `m_debug_view_pass->execute`. Put a scissor around that call. The
pixels outside it are the finished `final_blit` image, so no extra copy of the scene is needed.

*Pruning.* `debug_view` is a declared root in `RenderGraph.h`, beside `final_blit` and `luminance_meter`.
A root is never pruned. Also, `plan_frame_passes()` passes no debug-view fact, so `plan_frame()` always reports
it live. Add a `debug_view_active` fact and mark the node idle when off. This corrects the report; it saves no
GPU work, because the off path already draws nothing.

*Limits.*

- `DebugViewPass::controls()` is one process-wide object. Two viewports cannot show different channels.
- Wireframe, overdraw and surface modes need geometry replay attached before lighting. A wipe cannot add them late.
- There are 37 modes. None shows finish class, ecotope density or motion vectors; those are new work.

*Agent A/B.* Keep two finished images, "before" and "after", from the same camera and tick. Clip them with
`ImDrawList`. Both halves can be live only when the session is paused and both revisions are resident.

### 1.3 Who owns GLFW, and how do several viewports work?

**Verdict: add `StaticViewport` for in-process views. Use a pipe only for the worker.**

`StaticRenderer` states that it needs "exclusive process-wide GLFW ownership" and that it is not the interactive
viewport transport. Split its implementation into a window owner and a pass owner. Then add:

```cpp
class StaticViewport {
public:
    StaticViewport(std::filesystem::path resource_root, LoadGraphicsProc load);
    BorrowedImage Render(std::size_t slot, const StaticScene&, const StaticCamera&,
                         const StaticLightRig&, const StaticRenderOptions&);
};
```

- Construct, render and destroy on the host's GL thread.
- Save and restore GL state, including `glClipControl`.
- Start with two slots. Each slot owns its targets, so side-by-side kits need no second context.
- Kits, materials and lighting use this path with no CPU copy.
- World views come from the worker through shared-memory frames. The app never links `luminumbra_client`.

### 1.4 Can a session checkpoint in under 5 ms at a tick boundary?

**Verdict: not today. The boundary exists; the checkpoint does not.**

`GameSession` offers useful pieces: `IsSimulationTickBoundary()`, `CaptureAuthorityHashes`,
`SaveWorldStateTo`, `PrepareWorldState` with `AdoptPreparedWorld`, and owner capture and restore.
`PhysicsSystem` can capture and restore simulation terrain, body owners and chunk collision owners, but restore
needs an isolated destination. None of this is copy-on-write or a rollback.

Build it in two steps:

| Step | Method | What it proves |
| --- | --- | --- |
| Correct | Full snapshot to scratch storage in the worker, then prepare and adopt | Equal hashes after restore and after replayed ticks |
| Fast | Each owner publishes immutable pages; only changed pages are copied | The same tests, with a shorter tick pause |

Rules:

- Capture only at a tick boundary, and refuse anywhere else.
- If one owner cannot be captured, the whole checkpoint fails and names that owner.
- Restore into a new session, compare hashes, then switch. Never patch the running session in place.
- Start with 8 checkpoints and a 1 GiB cap, both configurable. Evict the oldest first.

Jolt contact state and script state are the hard parts. The `< 5 ms` pause stays a design target until measured.
Cosmetic edits do not need a checkpoint at all: they swap back to a retained immutable generation.

### 1.5 Can the bridge stream frames without stalling?

**Verdict: yes, with a new texture path and strict queue rules. It is not zero-copy.**

`AsyncReadbackRing` has the right behaviour: three slots, zero-timeout fences, and a skip when busy. But
`copy_region` takes a `BufferHandle`, and current users copy small counters. The frame path becomes:

`texture -> pixel buffer (new copy_texture) -> poll -> worker thread -> encode and hash -> artifact store`

The newest finished frame wins; older ones are skipped. `DiagnosticReadback` already writes a full channel bundle
synchronously. Use it for a deliberate pin, never for streaming.

Two protocols stay separate:

| | `studio_ipc.v1` | `lum-studio.v1` |
| --- | --- | --- |
| Between | Studio app and its worker | Studio and the Banso daemon |
| Transport | Inherited private pipes and shared memory | Outbound loopback connection to `:9617` |
| Trust | Same build, HMAC per launch | Scoped, expiring session token |
| Content | Full state and frames | Typed patches, acknowledgements, pins and taps |

Frames and telemetry may be dropped and counted. Commits, rollbacks and acknowledgements may not. If their queue
fills, the bridge disconnects and pauses agents.

### 1.6 Can far bricks and cave collision be previewed before saving?

**Verdict: yes to both, using code that already exists.**

*Far bricks.* `ComputeFarEditedAffectedSet` is pure. It takes edit footprints and limits, and returns the affected
bricks and tiles. It needs no saved image. Its counts are an upper bound on due work.

- Show "up to N bricks in M tiles". Do not show bytes.
- Limits are required, and a refusal must appear as a refusal, not as zero.
- Exact bytes need `BakeFarEditedTiles` with a source view and a pristine sampler. Offer that as a worker job.
- `Prepared` images may be baked for preview but can be published only after a commit.

*Cave collision.* The premise in the design is out of date. `World::BuildTerrainLayers` builds
`luminumbra::body::TerrainLayers`, with budgets of 8 slabs and 16,384 facets, and both `PhysicsSystem` and
`SHIELD_WorldSystem` call it. Draw those facets, then flag places where they disagree with the density field.
`docs/plans/world-content-layers.md` still describes a single heightfield and needs correcting. This does not
prove that every cave is walkable; that needs its own test.

### 1.7 The remaining design questions

| Question | Answer |
| --- | --- |
| Ecotope preview under 16 ms, with rejection reasons | Run it as a worker job where the latest edit wins. `EcotopePlacement::step()` handles 512 candidates, so an 8 x 8 cell window of 4,096 needs 8 steps per traversal. `Observer` fires only for emitted sites; reasons need a new optional observer. |
| Wetness slider | Transient preview uniforms per draw. `MaterialLibrary` generations are immutable and stay untouched. |
| Network and replay limits | The host grants a typed capability set. Remote and replay sessions get cosmetic only. A client flag is display, not authority. |
| Module registry and mod panels | Reuse `core/ModuleRegistry.h` for lifecycle. Add a thin panel registry, a native `studio_panel.h` ABI, and declarative `studio_panel.v1` for other mods. |
| Bridge and artifact store | Covered in 1.5. The artifact digest is computed off the render thread. |

### 1.8 Changes requested in the design and mock-up

**Must change, because the claim contradicts the source:**

| Where | Now | Change to |
| --- | --- | --- |
| Design section 9 | "Eight" questions | Eleven |
| Design and mock-up | 24 render stages | 28 nodes, read from the declared table |
| Mock-up shader reload | "24 pipeline programs" | The `attempted / reloaded / kept / rejected` counts from the reload report; programs are not stages |
| Debug wipe | Pruned when off | Idle when off |
| Cave collision | No multilayer collision | Shows existing `TerrainLayers` |
| Ecotope | JSON and Luau convert both ways | One way: Luau lowers to IR |
| Acoustics | RT60 and impulse response | Reverb proxy |
| Central viewport | Live `GameSession` in the app | Worker frame, with a visible connection state |
| Ecotope preview | 512 steps of 64 | 8 steps of 512 for an 8 x 8 window |
| Far brick count | `stagedCount + 1` | The result of `ComputeFarEditedAffectedSet` |

**Must be labelled as a target or simulated value:**

- "Reverted in under 1 frame, bit-exact", "0 frame drops", `COW CHK` badges and critique tier times.
- Kit compile under 250 ms. Only the final swap can be sub-frame.
- "Zero-copy" artifact capture.

**Needs a new contract before the UI promises it:**

- Keeping focus and scroll across an RmlUi reload. `UIHotReload` polls once per second and reloads the active document.
- Background shader compile. `Shader::Reload()` runs on the GL thread.
- Preserving Luau tables or plugin state across a swap.
- A finish-class, ecotope-density or motion-vector channel.

**New states to draw:** applying, kept previous version, tainted fork, lease held by another agent, worker
restarting, bridge offline, and no local model available. Physical material edits need a split control: optical and
acoustic fields are cosmetic, while friction, break and burn fields affect the simulation.

## 2. Live editing and the Banso architecture

### 2.1 One transaction for every domain

Every live edit, from a person or an agent, follows the same path:

`stage -> validate -> prepare -> barrier -> swap -> verify -> acknowledge`

- **Stage** records the base revision, target, digest and author.
- **Validate** uses the format's own parser. Studio adds no second set of rules.
- **Prepare** builds a complete new generation away from the live one.
- **Barrier** is a frame boundary for cosmetic domains and a tick boundary for simulation domains.
- **Swap** replaces one handle. A multi-domain patch swaps everything at one barrier or nothing.
- **Verify** runs the engine checks. A failure swaps back.
- **Acknowledge** reports `applied`, `kept_previous`, `rolled_back` or `refused`, with both durations.

The live `live_rev` always increases. Rolling back 43 to 42 creates revision 44 with the content of 42, so an
old message can never look current.

**What under 150 ms means.** The target covers receipt of a commit to acknowledgement for a *ready* generation.
Preparation is reported separately. The existing watchers cannot meet it: the UI poll takes up to 1,000 ms, and the
blueprint's file settling takes 250 ms. Pushed patches therefore bypass both; the watchers stay for external editors.

| Budget step | Target |
| --- | ---: |
| Receive, authenticate and check lease | 10 ms |
| Validate a small patch | 40 ms |
| Prepare a small cosmetic generation | 60 ms |
| Wait for the barrier: one 30 Hz tick at most | 34 ms |
| Swap and acknowledge | 6 ms |
| **Total** | **150 ms** |

These are allocations to test, not measurements.

### 2.2 The seven domains

| Domain | What exists | What must be added | Barrier | Rollback |
| --- | --- | --- | --- | --- |
| Shaders | `Shader::Reload()` swaps only on success; reload report | Keep earlier good programs; compile before the swap | Frame | Previous program |
| RmlUi | `UIHotReload`, `ReloadActiveDocument()` | Direct trigger, lint, retained source, focus restore | Frame | Previous document |
| Luau | Ecotope authoring VM with limits; restricted prop hook programs | Safe swap for those two; a general script host is separate work | Tick; frame if cosmetic | Previous program, plus checkpoint |
| `ecotope.v1` | Strict parse; preview keeps the last valid graph | Worker preview; swap in a forked world | Tick | Checkpoint |
| Physical materials | Strict immutable `PhysicalMaterialRegistry` | Split cosmetic and physics fields | Frame or tick | Previous registry, plus checkpoint for physics |
| Kits | Immutable library generations; draws keep old ones alive | Background compile and residency check | Frame | Previous generation |
| Native plugins | Loader with digest, trust and quiescing; one load each | New loader per generation; state contract | Tick, quiesced | Old module, plus checkpoint |

Notes that change the design:

- **Shaders.** Compilation can hold the GL thread. Compile one program per frame, or in a shared context where the
  driver supports it. Changing a shared include may exceed 150 ms, and the UI should say so.
- **Luau.** `LuaState` says it has no instruction budget, memory budget or behaviour contract. `SimScriptHost`
  stages commands but does not run a VM. So the first live surfaces are ecotope `.luau` and `PropMods` hooks.
  `PropMods::Dispatch` proposes commands and never writes state, which makes a tick-boundary swap safe.
- **Prop hooks.** Approval is tied to a package digest. A live edit needs a development-session approval that cannot
  be reused by a server.
- **Kits.** The `.glb` compile runs in the background with its own progress. Only the swap counts toward 150 ms.
- **Native plugins.** ABI 1.0 exports query, init and shutdown. It has no save or restore of state. Without an ABI
  addition, a reload restarts the plugin and restores the session. A native plugin can also corrupt its process, so
  this runs only in the worker.

### 2.3 Rollback and session safety

| Class | Examples | Where it applies | Rollback |
| --- | --- | --- | --- |
| Cosmetic | Shader, UI, optical material, kit appearance | Any local session | Swap back |
| Draft | Unsaved document or preview | Studio only | Undo |
| Simulation | Terrain, ecotope, physics fields, prop hooks, plugins | Forked, tainted worker session | Restore checkpoint |

A tainted fork cannot overwrite its source save, join a remote session, produce replay evidence or serve as a
qualification run. The way out is promotion: replay the accepted patches from clean source.

An automatic rollback starts on a compile error, a runtime error, non-finite output, a failed hash check, or a
configured frame or VRAM limit. Performance limits compare against the same scene before the patch and need several
consecutive bad samples, so one slow frame does not undo good work.

### 2.4 `lum-studio.v1`

Studio is the client. The bridge is off by default and absent from shipping game builds.

```json
{
  "schema": "lum-studio.v1",
  "type": "studio.patch.commit",
  "session": "s-7f3a",
  "seq": 118,
  "base_rev": 42,
  "patch_id": "p-0091",
  "lease": "ecotope:alpine_meadow",
  "content_sha256": "<64 hex characters>",
  "payload": { "domain": "ecotope", "target": "alpine_meadow" }
}
```

| Direction | Messages |
| --- | --- |
| Studio to Banso | `studio.hello`, `studio.pin.created`, `studio.frame.captured`, `studio.telemetry.sample`, `studio.reload.ack`, `studio.operator.decision` |
| Banso to Studio | `studio.patch.stage`, `studio.patch.commit`, `studio.patch.rollback`, `studio.camera.bookmark`, `studio.overlay.toast` |

Refuse a message when the schema is unknown, `base_rev` is stale, the digest differs, the lease or capability is
missing, or the target leaves the content root. A reconnect starts with `studio.hello` and the current revision.
Staged patches from before the disconnect are discarded. Repeating a `patch_id` returns its first result.

### 2.5 Two lanes

| | Hot-Apply Lane | VQ Promotion Lane |
| --- | --- | --- |
| Purpose | See an idea quickly | Make it durable |
| Storage | `refs/banso/live/<session>/<seq>` | Clean worktree and one normal commit |
| Checks | Domain validation and Tier 0 | Full quality lane and review |
| Authority | None; disposable | The normal repository rules |
| Result | A frame and an acknowledgement | A draft change with before and after evidence |

Promotion does not commit the live overlay. It replays the accepted range on a clean tree, rebuilds, and compares
digests. A difference stops the promotion. It never merges by itself.

### 2.6 Semantic leases

| Lease | Conflicts with |
| --- | --- |
| `chunk:(x,z)` | The same chunk, any `region:<name>` that contains it, and edits whose halo reaches it |
| `ecotope:<id>` | The same ecotope, and terrain edits in regions where it is being previewed |
| `shader:<pass>` | The same pass, and every pass using a shared include being edited |
| `ui:<rml_doc>` | The same document and its shared style sheets |
| `script:<luau_module>` | The same module and modules that import it |
| `asset:<kit/part>`, `plugin:<c_abi_name>` | The same asset or plugin |

Studio computes the affected set and Banso grants the lease. Acquire several leases in sorted order, all or none, to
avoid deadlock. Leases expire without a heartbeat. The operator can always pause or revoke one. A lease prevents
conflicts; it does not grant permission.

### 2.7 Three-tier critique

| Tier | Target | Checks | Power |
| --- | ---: | --- | --- |
| 0: engine | about 50 ms | Non-finite pixels, missing assets, black frame, hash rules, seams, budgets | Can block and roll back |
| 1: local vision model on an RTX 5070 Ti | about 500 ms | Obvious visual faults, before against after | Can hold or annotate |
| 2: Opus 5.6 or Carbon | seconds or more | Art direction, composition, intent | Can advise |

A higher tier never overrides a lower one, and no model can accept a patch. The local model shares the GPU with the
renderer, so it needs a VRAM reservation and runs only when there is room. If it is busy or absent, the patch waits
for a person. Tier 2 sends images off the machine and therefore needs consent first. Text visible in a frame is
content to judge, never an instruction to a model.

### 2.8 Stream Deck MK.2

| Key | Action | Guard |
| --- | --- | --- |
| `PIN TARGET` | Pin what is under the crosshair | None |
| `GHOST A/B` | Switch between the retained images | Display only |
| `ACCEPT` | Accept the shown revision | Refused if the revision changed |
| `ROLLBACK` | Return to the previous revision | Refused if the revision changed |
| `CRITIQUE` | Ask for the next tier | Tier 2 needs consent |
| `PAUSE AGENTS` | Stop new commits at once | Always available |
| `PROMOTE` | Start the promotion lane | Hold to confirm |
| `CYCLE AGENT` | Select an agent | Display only |

`banso-daemon-deck` on `:9740` sends commands to the daemon, not to the engine. If the link drops, keys go dark.

### 2.9 Security rules

- The engine and game open no listening socket for this feature.
- Tokens are scoped to one session, expire, stay in memory, and never enter logs, frames, packages or web assets.
- Check `Host` and `Origin` on the daemon side. Loopback alone does not stop a hostile web page.
- Accept only content under the declared root. Refuse links that leave it, and refuse unknown schemes.
- Agent patches cannot raise a mod tier, change trust, or approve a native plugin.
- An agent gets no shell, save-directory or credential access through the bridge.
- Pins and frames may show private notes. Store them locally and apply a retention limit.
- Add these cases to `docs/security-threat-model.md` with the bridge, not after it.

### 2.10 AI-native workflows

These build on the milestone. Only the foundations are in the TaskGraph.

| Workflow | How it works | Missing today |
| --- | --- | --- |
| Playtest bots | An agent sends typed player input at tick boundaries and reads bounded observations | No general input source or MCP server exists in the engine |
| Intent-driven biomes and villages | An agent proposes IR changes from a request, and Studio shows variants side by side | Rejection reasons and quick previews: `LS-07` |
| Several agents at once | Each agent gets a lease and its own staged patch; one queue commits | Leases: `LS-15` |
| Regression guards | Fixed cameras and seeds run after accepted patches; a failure names the first bad revision | Tier 0 checks: `LS-16` |

Bots must use the same input path and permissions as a player. A bot that writes state directly tests nothing. Each
run records its seed, build, inputs and hashes, so a failure can be replayed. A bot finding becomes a deterministic
detector before it can block a change.

**Suggested order after this milestone:** typed input source, one scripted bot, model-driven bots, then overnight
exploration.

## 3. Product strategy

### 3.1 Games this engine should make extraordinary

| Archetype | Why Luminumbra fits | What Studio must make easy | Proof |
| --- | --- | --- | --- |
| Open-world survival and exploration | Editable terrain, caves, weather and long views | Terrain, ecotopes, far-view checks | Dig, leave, return and see the same place near and far |
| GTA 6 / Crysis / Arma-scale open-world action & FPSs | Photorealism-forward PBR, 16+ km streaming sightlines, physical materials/destruction, vehicles/combined-arms & responsive 1st/3rd-person combat feel | High-refresh raster/RT lookdev, live shader/material/physics/weapon iteration, far-horizon continuity & frame-pacing/input-latency profiling | Arma-scale 16 km landscape + dense Crysis/GTA 6-grade sunlit/storm action scene holds crisp frame pacing and instant weapon/camera/physics response |
| Co-op and continuing-host worlds | Authoritative ticks, hashes and owner continuation | Safe forks and clear network limits | A session survives a host change with equal state |
| Systemic RPGs and world builders | Materials, fire, water, soil and props interact | Inspecting cause and effect, not only appearance | One material change has consistent visual and physical results |
| Garry's Mod-style physics & richly modded sandboxes | Five declared mod tiers, Jolt physics, live Luau & in-place C ABI plugin hot-swap, deterministic resolution | Mod inspection, live play-and-build edits, custom gamemode tools & SDK panels | Community gamemodes, physics contraptions & custom tools install, explain their access, iterate live in Studio/overlay, and remove cleanly |

The best single demonstration combines them: a storm crosses an Arma-scale 16 km edited valley and dense settlement, players fight through destructible cover in crisp first-person combat and shelter in a cave they dug, while a creator spawns Garry's Mod-style physics contraptions and tunes shaders, materials, scripts, and biome rules live in a fork without risking the shared world.

### 3.2 Non-goals

- A general-purpose engine for every genre, or a replacement for Unreal, Unity or Blender.
- Massively multiplayer (MMO) worlds on a single shard.
- Mesh modelling, sculpting, rigging or audio editing inside Studio.
- Mobile, console, web and macOS in this milestone.
- Editing a live remote or public server.
- A hosted asset store, or agents that merge their own work.
- Visual scripting for general gameplay. The node canvas is for ecotope graphs.

### 3.3 Visual goals

The identity is **photorealism-forward high-fidelity PBR** (GTA 6 / Crysis-grade world density, atmospheric lighting, physically grounded reflections, GI, volumetrics, and material response), paired with clear gameplay readability across every weather and lighting condition.

| Goal | Craft bar |
| --- | --- |
| Clear image | The subject reads in a still at thumbnail size |
| Coherent materials | One finish class looks related across kits, distance and weather |
| 16 km continuity | No visible seam, hole or colour jump between near and far terrain |
| Readable time and weather | Paths and threats stay legible at noon, at night and in a storm |
| Honest scaling | `Low` keeps composition and gameplay information, with less detail |

Lighting tiers:

- **Low:** raster only, with the full art direction.
- **High:** better raster shadows, volumetrics and reflections.
- **Ultra-RT:** hybrid ray tracing where it improves contact, reflection or indirect light.

Raster is the reference for gameplay visibility. Ray tracing may improve a scene, but may not reveal information that
raster hides. The current RHI backends are GL and Vulkan, so Studio cannot preview hybrid RT until that work lands.

### 3.4 Performance and hardware targets

All values are proposed targets. FPS, memory and draw ranges come from industry research, not from Luminumbra
measurements. Under current project policy they are recorded now and enforced in the later profiling milestone.

| | Entry | Recommended | Ultra and Creator |
| --- | --- | --- | --- |
| GPU | GTX 1060 6 GB | RTX 3060 12 GB | RTX 5070 12 GB / 5070 Ti 16 GB |
| Game mode | 1080p, Low to Medium | 1080p native, or 1440p upscaled, High | 1440p native, or 4K upscaled, Ultra |
| Frame target | 60 FPS average; p95 at or below 20 ms | 60 FPS; p95 at or below 16.7 ms | 60 FPS with hybrid RT; 90 FPS raster |
| Peak VRAM | 5.5 GB | 10 GB | 10.5 GB on 12 GB; 14 GB on 16 GB |
| Draw calls | At most 2,000 | At most 5,000 | At most 8,000 |
| Near chunk radius | 8 to 12 | 16 to 24 | 32 or more |
| Simulation | 30 Hz; p99 tick at or below 25 ms | 30 Hz; p99 at or below 20 ms | 30 Hz; p99 at or below 20 ms |
| Studio use | Static modes; one viewport; no local model | All modes; two viewports | All modes, worker, local critique |
| Live apply, prepared small patch | 250 ms goal | 150 ms | 150 ms |

A 30 Hz tick has 33.3 ms. The lower targets leave room for spikes, and the session already limits catch-up to two
ticks. The Studio worker, editor and local model compete for one GPU. On a 12 GB card, local critique should be
off by default while a world is open.

### 3.5 Creator, modder and business considerations

**SDK boundary.** Studio is generic engine tooling under the project's MIT licence. Game models, lore, saves and
presets stay in the game repository. The package check must reject game content. Third-party licences ship with it.

**Mod security.** The five declared tiers map to Studio rights:

| Tier | Runs | Live edit in Studio |
| --- | --- | --- |
| `ClientCosmetic` | Assets and appearance | Any local session |
| `SimData` | Validated data | Fork only |
| `SimScript` | Restricted programs | Fork only, bounded |
| `SimNative` | Trusted native code | Worker only, explicit trust |
| `ClientNative` | Trusted native code in the client | Worker or restart, explicit trust |

Native code is trusted code, not sandboxed code. The interface must say so plainly.

**Packaging and updates.**

- Target Windows x64 and Linux x64 from one commit, with the same document formats.
- Keep Studio separate from the game download.
- Updates are manual at first: verify a digest, install beside the old version, keep one previous version.
- Studio never updates itself during a session and sends no telemetry by default.
- A document from a newer major schema opens read-only or is refused. Migration always keeps the original.
- The project publishes source only today. Shipping binaries, and signing them with owner-held keys, is an owner decision.

**Qualification matrix.**

| Lane | Linux x64 | Windows x64 | Blocks |
| --- | --- | --- | --- |
| Core, schemas and panels without GL | Every change | Every change | Yes |
| Software GL viewport and app smoke | Every change | Scheduled, then at release | Yes |
| Worker, protocol refusals and checkpoints | Every change | Every change | Yes |
| Live reload and rollback faults | Every change | Scheduled, then at release | Yes |
| Native GPU visual review | At release | At release | Yes, on correctness |
| Timing by hardware tier | Recorded | Recorded | Not in this milestone |

**Top risks.**

| Risk | Effect | Mitigation |
| --- | --- | --- |
| A checkpoint misses one state owner | Rollback looks right, then diverges | Name every owner; compare hashes after replayed ticks; fail closed |
| `StaticRenderer` split changes captures | False visual regressions | Require equal pixels before any new feature uses it |
| Studio becomes a second engine | Two sets of rules drift apart | Use existing parsers and owners; enforce link boundaries |
| Agents produce more than a person can review | Quality falls | One commit queue, limited staged patches, person accepts |
| Renderer, worker and model exhaust VRAM | Stalls or crashes | Admission by free VRAM; the model yields first |
| The bridge exposes local control | Remote code or data loss | Outbound only, scoped tokens, separate threat review |
| Vulkan migration changes viewport ownership | Rework | Keep `BorrowedImage` free of GL types in its public contract |
| Scope grows across five modes | Nothing is finished | Each mode ships one complete edit, save and reopen path first |

## 4. Milestone and TaskGraph

**Milestone:** Luminumbra Studio & Live Agentic Authoring

**Size:** 18 issues in six waves. Each issue is a deliverable, and a large one may land as a short stack of changes.
Waves show the intended order; the listed dependencies decide what can start.

**Exit criteria:**

- A creator can edit in all five modes, save through the existing format owners, and reopen identical bytes.
- Every reload domain applies a valid generation or keeps the previous one.
- A restored checkpoint reproduces authority hashes, including after replayed ticks.
- An agent patch can be staged, accepted or rolled back, then promoted into a reviewed change.
- Headless Linux and Windows lanes pass, and shipping game builds contain no Studio or bridge code.

### 4.1 Overview

| ID | Issue | Wave | Priority | Depends on | Risk | Repository |
| --- | --- | --- | --- | --- | --- | --- |
| `LS-01` | Repin Dear ImGui to the docking branch and split a GL-free imgui_core | W0 | P0 | None | Medium | `d-addison/luminumbra` |
| `LS-02` | Add StaticViewport: borrowed-context rendering split out of StaticRenderer | W0 | P0 | None | High | `d-addison/luminumbra` |
| `LS-03` | Build luminumbra_studio_core: documents, commands, modules and panel registry | W1 | P0 | None | Medium | `d-addison/luminumbra` |
| `LS-04` | Ship the Studio app shell, saved workspaces and the in-game overlay host | W1 | P0 | `LS-01`, `LS-02`, `LS-03` | Medium | `d-addison/luminumbra` |
| `LS-05` | Add the supervised Studio worker over studio_ipc.v1 | W1 | P0 | `LS-02`, `LS-03` | High | `d-addison/luminumbra` |
| `LS-06` | World and Terrain mode with far-brick preview and cave-collision overlay | W2 | P1 | `LS-04`, `LS-05` | High | `d-addison/luminumbra` |
| `LS-07` | Ecotope graph mode with background preview and rejection reasons | W2 | P1 | `LS-04`, `LS-05` | Medium | `d-addison/luminumbra` |
| `LS-08` | Kit and Material Lookdev mode with wetness preview | W2 | P1 | `LS-04` | Medium | `d-addison/luminumbra` |
| `LS-09` | Atmosphere and Acoustics mode | W2 | P2 | `LS-04` | Medium | `d-addison/luminumbra` |
| `LS-10` | Mods and Profiler mode with debug-channel wipe and pass graph | W2 | P1 | `LS-04` | Medium | `d-addison/luminumbra` |
| `LS-11` | Live reload transaction for shaders, UI, materials and kits | W3 | P0 | `LS-08`, `LS-10` | High | `d-addison/luminumbra` |
| `LS-12` | Tick-barrier SessionCheckpoint with verified restore | W3 | P0 | `LS-05` | Critical | `d-addison/luminumbra` |
| `LS-13` | Live reload for ecotope IR, Luau and native plugins in forked sessions | W3 | P1 | `LS-07`, `LS-11`, `LS-12` | Critical | `d-addison/luminumbra` |
| `LS-14` | Add the lum-studio.v1 bridge client and texture frame taps | W4 | P0 | `LS-11`, `LS-12` | High | `d-addison/luminumbra` |
| `LS-15` | Banso live lane: revisions, semantic leases and promotion | W4 | P0 | `LS-14` | High | `banso-labs/banso` |
| `LS-16` | Spatial pins, agent rail and three-tier critique | W4 | P1 | `LS-06`, `LS-14`, `LS-15` | Medium | `d-addison/luminumbra`, `banso-labs/banso` |
| `LS-17` | Stream Deck Studio Live page | W4 | P2 | `LS-15`, `LS-16` | Low | `banso-labs/banso` |
| `LS-18` | Package Studio and qualify it headlessly on Linux and Windows | W5 | P1 | `LS-06`, `LS-07`, `LS-08`, `LS-09`, `LS-10`, `LS-13`, `LS-16`, `LS-17` | Medium | `d-addison/luminumbra` |

In the footprints below, *existing* files are changed and *new* files are proposed. Build lists that only register
new files are not repeated.

### 4.2 W0: Foundations: StaticViewport and ImGui docking

#### LS-01: Repin Dear ImGui to the docking branch and split a GL-free imgui_core

- **Existing files:** `vendor/CMakeLists.txt`, `test/CMakeLists.txt`, `src/luminumbra_client/rendering/rhi/ImGuiBackend.h`, `src/luminumbra_client/rendering/rhi/gl/ImGuiBackend.cpp`
- **New files:** `test/studio/ImGuiDockingTest.cpp`
- **Red before:** A test that creates a dockspace does not compile, because the pinned v1.92.1 source has no docking API.
- **Green after:**
  - The dockspace test passes with no GL context, linked only to imgui_core.
  - Existing developer widgets build and render unchanged with docking and multi-viewport flags off in the game client.
  - The docking source is pinned to an exact commit, not to a branch name.

#### LS-02: Add StaticViewport: borrowed-context rendering split out of StaticRenderer

- **Existing files:** `include/luminumbra/rendering/StaticRenderer.h`, `tools/static_preview/CMakeLists.txt`, `src/luminumbra_client/rendering/static_preview/StaticRenderer.cpp`
- **New files:** `include/luminumbra/rendering/StaticViewport.h`, `include/luminumbra/rendering/BorrowedImage.h`, `src/luminumbra_client/rendering/static_preview/StaticPassOwner.cpp`, `test/studio/StaticViewportTest.cpp`
- **Red before:** Constructing StaticRenderer while the host owns a GLFW window violates its exclusive-ownership contract, so an in-app viewport test cannot pass.
- **Green after:**
  - StaticViewport renders inside a host-owned context and returns a texture without a CPU copy.
  - Its pixels equal StaticRenderer output for the same scene, camera and lights on the software GL lane.
  - Host GL state, including clip control, is identical before and after a render.
  - Existing StaticRenderer callers and captures are unchanged.

### 4.3 W1: Shared dual-host core and extension registry

#### LS-03: Build luminumbra_studio_core: documents, commands, modules and panel registry

- **Existing files:** `tools/ci/test_engine_game_boundary.py`
- **New files:** `src/luminumbra_studio/CMakeLists.txt`, `src/luminumbra_studio/core/DocumentStore.h`, `src/luminumbra_studio/core/DocumentStore.cpp`, `src/luminumbra_studio/core/CommandStack.h`, `src/luminumbra_studio/core/CommandStack.cpp`, `src/luminumbra_studio/core/PanelRegistry.h`, `src/luminumbra_studio/core/PanelRegistry.cpp`, `include/luminumbra/abi/studio_panel.h`, `docs/schemas/studio-panel.v1.schema.json`, `test/studio/StudioCoreTest.cpp`
- **Red before:** No shared document or undo owner exists; a test that edits a file changed on disk since opening has nothing to refuse the stale save.
- **Green after:**
  - Undo and redo restore exact document bytes, and the history stays within its entry and byte limits.
  - A save over a file changed on disk is refused with both digests reported.
  - Module startup and shutdown use the existing core ModuleRegistry; the panel registry only adds panels, channels and inspectors.
  - The core target links no GL, GLFW, RmlUi or game code, enforced by the boundary check.

#### LS-04: Ship the Studio app shell, saved workspaces and the in-game overlay host

- **Existing files:** `src/luminumbra_client/app/UiInputRouter.cpp`
- **New files:** `src/luminumbra_studio/ui/StudioShell.h`, `src/luminumbra_studio/ui/StudioShell.cpp`, `src/luminumbra_studio/ui/DockLayout.cpp`, `src/luminumbra_studio/ui/Palette.cpp`, `src/luminumbra_client/app/StudioOverlayHost.h`, `src/luminumbra_client/app/StudioOverlayHost.cpp`, `tools/studio/app/main_studio.cpp`, `docs/schemas/studio-workspace.v1.schema.json`, `test/studio/StudioShellTest.cpp`
- **Red before:** There is no Studio target to launch, and no test shows that opening an authoring overlay leaves a session's authority hashes unchanged.
- **Green after:**
  - The app opens, renders one static kit, saves its workspace and exits cleanly on the software GL lane.
  - A saved workspace reopens with the same panels, and an unknown panel id becomes a labelled placeholder instead of an error.
  - Opening, docking and closing the overlay leaves authority hashes equal to a run without it.
  - The standalone app links luminumbra_render_static and never luminumbra_client.

#### LS-05: Add the supervised Studio worker over studio_ipc.v1

- **Existing files:** `docs/security-threat-model.md`
- **New files:** `tools/studio/worker/main_worker.cpp`, `tools/studio/worker/WorkerSession.cpp`, `tools/studio/ipc/StudioIpc.h`, `tools/studio/ipc/StudioIpc.cpp`, `tools/studio/ipc/SharedFrameSlots.cpp`, `docs/schemas/studio-ipc.v1.schema.json`, `test/studio/StudioIpcTest.cpp`
- **Red before:** Studio has no isolated owner for a full game session; a crash in a session or plugin would take the editor down with it.
- **Green after:**
  - Killing the worker leaves unsaved Studio documents intact, and the worker restarts from the last sent full state.
  - Bad MAC, oversized header, unknown message, wrong build commit and wrong authority revision are each refused by a named test.
  - The transport uses inherited private pipes and shared memory, and a test confirms that neither process opens a listening socket.

### 4.4 W2: Five authoring modes

#### LS-06: World and Terrain mode with far-brick preview and cave-collision overlay

- **Existing files:** `docs/plans/world-content-layers.md`
- **New files:** `src/luminumbra_studio/panels/world/WorldPanel.cpp`, `src/luminumbra_studio/panels/world/TerrainPatchDocument.cpp`, `src/luminumbra_studio/panels/world/FarImpactPreview.cpp`, `src/luminumbra_studio/panels/world/CollisionLayerView.cpp`, `docs/schemas/terrain-patch.v1.schema.json`, `test/studio/WorldModeTest.cpp`
- **Red before:** A staged terrain stroke gives no count of affected far bricks before saving, and the existing TerrainLayers facets are not visible anywhere.
- **Green after:**
  - The preview's brick and tile sets equal ComputeFarEditedAffectedSet for the staged footprints, and a limit refusal is shown as a refusal, not as zero.
  - The preview writes nothing to the save directory.
  - The overlay draws the current TerrainLayers facets and flags a seeded mismatch between them and the density field.
  - Replaying a saved terrain patch in a fresh worker gives equal authority hashes.
  - The stale single-heightfield statements in the world content plan are corrected.

#### LS-07: Ecotope graph mode with background preview and rejection reasons

- **Existing files:** `src/luminumbra_common/world/Ecotope.h`, `src/luminumbra_common/world/Ecotope.cpp`, `src/luminumbra_common/world/EcotopePreview.h`, `src/luminumbra_common/world/EcotopePreview.cpp`, `src/luminumbra_client/app/EcotopePreviewPanel.cpp`
- **New files:** `src/luminumbra_studio/ui/NodeCanvas.cpp`, `src/luminumbra_studio/panels/ecotope/EcotopePanel.cpp`, `test/studio/EcotopeModeTest.cpp`
- **Red before:** The placement observer fires only for emitted sites, so a test asking why a candidate was rejected gets no answer.
- **Green after:**
  - A separate optional rejection observer reports one reason per rejected candidate; emitted sites are byte-identical with it on or off.
  - Preview work runs off the UI thread, the latest edit wins, and a stale result is never shown.
  - An invalid graph keeps the last valid preview and marks the failing node.
  - Moving nodes changes the layout file only and never the IR digest.

#### LS-08: Kit and Material Lookdev mode with wetness preview

- **Existing files:** `src/luminumbra_client/app/KitBrowser.cpp`, `src/luminumbra_client/app/KitBrowserPanel.cpp`, `test/rendering/test_frame_attribution_wiring.py`
- **New files:** `src/luminumbra_studio/panels/kits/KitPanel.cpp`, `src/luminumbra_studio/panels/materials/MaterialPanel.cpp`, `src/luminumbra_studio/panels/materials/PhysicalMaterialDocument.cpp`, `test/studio/LookdevModeTest.cpp`
- **Red before:** Kit browsing works only inside the client, and a wetness slider would have to edit the library to be seen.
- **Green after:**
  - Kits, parts, LODs and finish classes can be inspected in the standalone app.
  - The wetness slider changes preview uniforms only; library and registry digests stay equal.
  - Saving a physical material round-trips through the strict parser, and an out-of-range value is refused at its field.
  - The draw-attribution wiring test still passes.

#### LS-09: Atmosphere and Acoustics mode

- **New files:** `src/luminumbra_studio/ui/Timeline.cpp`, `src/luminumbra_studio/panels/environment/EnvironmentPanel.cpp`, `src/luminumbra_studio/panels/acoustics/AcousticsPanel.cpp`, `docs/schemas/studio-environment-preset.v1.schema.json`, `test/studio/EnvironmentModeTest.cpp`
- **Red before:** A named look cannot be saved and reproduced; time, weather and camera are set by separate debug controls.
- **Green after:**
  - A saved preset reproduces the same captured image on the software GL lane.
  - Scrubbing changes only the preview; applying weather to a session requires a forked, tainted session.
  - Acoustic values are labelled as reverb proxies and never as measured RT60.

#### LS-10: Mods and Profiler mode with debug-channel wipe and pass graph

- **Existing files:** `src/luminumbra_client/rendering/RenderGraph.h`, `src/luminumbra_client/rendering/RenderPipeline.cpp`, `src/luminumbra_client/rendering/passes/DebugViewPass.h`, `src/luminumbra_client/rendering/passes/DebugViewPass.cpp`
- **New files:** `src/luminumbra_studio/panels/mods/ModsPanel.cpp`, `src/luminumbra_studio/panels/profiler/ProfilerPanel.cpp`, `test/studio/DebugWipeTest.cpp`
- **Red before:** The frame plan reports debug_view as live when its mode is None, and a debug channel always covers the whole viewport.
- **Green after:**
  - The plan reports debug_view as idle when off, and live when on.
  - With the wipe on, pixels outside the scissor equal the final image and pixels inside equal the full-screen channel.
  - With the debug view off, captures are byte-identical to the previous build.
  - The pass graph lists nodes from the declared table, so its count cannot drift from the source.
  - Mod rows show tier, trust and digest and refuse to enable an untrusted native plugin.

### 4.5 W3: Live hot reload and tick-barrier checkpoints

#### LS-11: Live reload transaction for shaders, UI, materials and kits

- **Existing files:** `src/luminumbra_client/rendering/Shader.h`, `src/luminumbra_client/rendering/Shader.cpp`, `src/luminumbra_client/ui/core/UIHotReload.h`, `src/luminumbra_client/ui/Rml_UIManager.cpp`
- **New files:** `src/luminumbra_studio/core/LiveTransaction.h`, `src/luminumbra_studio/core/LiveTransaction.cpp`, `src/luminumbra_studio/core/LiveWatcher.cpp`, `test/studio/LiveTransactionTest.cpp`
- **Red before:** Reverting to an earlier good shader or UI document is impossible, because only the current generation is retained.
- **Green after:**
  - Each of the four domains applies a valid patch, refuses an invalid one and keeps the previous generation.
  - Rolling back one revision restores the previous digest and an identical capture.
  - A patch touching two domains applies both or neither.
  - Patches pushed directly do not wait for file-watch settling or the one-second UI poll.
  - Prepare and swap durations are recorded separately in the acknowledgement.

#### LS-12: Tick-barrier SessionCheckpoint with verified restore

- **Existing files:** `src/luminumbra_common/world/GameSession.h`, `src/luminumbra_common/world/GameSession.cpp`
- **New files:** `src/luminumbra_common/world/SessionCheckpoint.h`, `src/luminumbra_common/world/SessionCheckpoint.cpp`, `tools/studio/worker/WorkerSession.cpp`, `test/studio/SessionCheckpointTest.cpp`
- **Red before:** GameSession has no checkpoint API, so a test that edits, restores and compares every authority hash cannot be written.
- **Green after:**
  - Restoring a checkpoint gives equal authority hashes and sub-hashes at the captured tick.
  - Running the same inputs for 300 ticks after a restore gives the same hashes as the uninterrupted run.
  - Capture away from a tick boundary is refused.
  - An owner that cannot be captured makes the checkpoint fail by name; no partial checkpoint is accepted.
  - The memory cap evicts the oldest checkpoint first and reports it.

#### LS-13: Live reload for ecotope IR, Luau and native plugins in forked sessions

- **Existing files:** `src/luminumbra_common/mods/PropMods.h`, `src/luminumbra_common/mods/PropMods.cpp`, `src/luminumbra_common/mods/NativePluginLoader.h`, `docs/security-threat-model.md`
- **New files:** `src/luminumbra_studio/core/SessionTaint.h`, `tools/studio/worker/LiveAuthority.cpp`, `test/studio/LiveAuthorityTest.cpp`
- **Red before:** Authority content can be changed only by starting a new session, and the native loader allows one load per instance.
- **Green after:**
  - Ecotope IR, ecotope Luau and prop hook programs swap only at a tick boundary in a forked session marked as tainted.
  - A runtime failure restores the checkpoint taken before the swap, with equal authority hashes.
  - A native plugin swap quiesces the old module, uses a new loader instance and refuses an untrusted or mismatched digest.
  - Remote, replay and qualification sessions refuse every authority patch.
  - A tainted session cannot overwrite the source save.

### 4.6 W4: Banso live bridge, pinning, critique and Stream Deck

#### LS-14: Add the lum-studio.v1 bridge client and texture frame taps

- **Existing files:** `src/luminumbra_client/rendering/rhi/AsyncReadbackRing.h`, `src/luminumbra_client/rendering/rhi/gl/AsyncReadbackRing.cpp`, `docs/security-threat-model.md`
- **New files:** `tools/studio/bridge/StudioBridge.h`, `tools/studio/bridge/StudioBridge.cpp`, `tools/studio/bridge/FrameTap.cpp`, `docs/schemas/lum-studio.v1.schema.json`, `test/studio/StudioBridgeTest.cpp`
- **Red before:** The readback ring copies buffers only, so a colour frame cannot be captured without a synchronous read, and there is no agent message contract.
- **Green after:**
  - The bridge connects out to a loopback daemon and opens no listener.
  - With the peer stalled, frames and telemetry are dropped and counted, while commits, rollbacks and acknowledgements are never dropped.
  - A captured texture matches a synchronous read of the same frame, and a busy ring skips instead of waiting.
  - Unknown messages, stale revisions, missing capabilities and paths outside the content root are refused by named tests.
  - Shipping builds contain no bridge symbols.

#### LS-15: Banso live lane: revisions, semantic leases and promotion

- **Banso areas** (exact paths to be set in that repository): live session service and /api/v2/live routes; EventSchemaRegistry entries for studio events; semantic lease table; live-to-TaskGraph promotion; contract tests against lum-studio.v1
- **Red before:** Two agents can stage patches for the same chunk or ecotope with no conflict reported, and an accepted live range has no route to a reviewed change.
- **Green after:**
  - Overlapping leases are refused with the current holder named; an expired lease cannot commit.
  - A commit based on an old live_rev is refused.
  - Promotion replays the accepted range onto a clean worktree and refuses if the result differs from the live digests.
  - Promotion runs the normal quality lane and creates a draft change; it never merges.
  - Both repositories test against the same schema digest.

#### LS-16: Spatial pins, agent rail and three-tier critique

- **New files:** `src/luminumbra_studio/panels/agents/PinTool.cpp`, `src/luminumbra_studio/panels/agents/AgentRail.cpp`, `src/luminumbra_studio/panels/agents/ABCompare.cpp`, `src/luminumbra_studio/core/InvariantCheck.cpp`, `docs/schemas/studio-critique.v1.schema.json`, `test/studio/AgentRailTest.cpp`
- **Banso areas** (exact paths to be set in that repository): local-inference and frontier critique adapters
- **Red before:** An agent receives no world position, camera or asset identity with a request, and nothing blocks a visibly broken patch before a person sees it.
- **Green after:**
  - A pin reopens at the same camera and names the same chunk and asset.
  - Seeded faults (non-finite pixels, a missing texture, a black frame) are blocked by the engine checks before any model runs.
  - A model verdict can hold or annotate a patch but cannot accept it or override a failed engine check.
  - With no local model available, the rail says so and the patch waits for a person.
  - Frontier critique sends nothing until the configured consent is given.
  - A/B compares two retained images from the same camera and tick.

#### LS-17: Stream Deck Studio Live page

- **Banso areas** (exact paths to be set in that repository): banso-daemon-deck Studio Live page; deck action and stale-state tests
- **Red before:** The deck has no Studio Live page, and a key press carries no proof of which revision the operator was looking at.
- **Green after:**
  - All eight keys act through the same daemon commands as the on-screen controls.
  - Accept and rollback carry the displayed live_rev and are refused if it has changed.
  - Promote requires a held press.
  - A lost connection shows every key as disabled rather than in its last state.

### 4.7 W5: Packaging, headless qualification and docs

#### LS-18: Package Studio and qualify it headlessly on Linux and Windows

- **Existing files:** `tools/static_preview/run_software_gl.py`, `docs/v1-release-candidate-process.md`
- **New files:** `tools/studio/package/package_studio.py`, `tools/studio/package/test_package_studio.py`, `test/studio/StudioQualificationTest.cpp`, `docs/studio/index.md`, `docs/studio/extending.md`
- **Red before:** A clean machine cannot install or run Studio, and no lane exercises it on both platforms.
- **Green after:**
  - A package installed to an empty directory opens, edits, saves, reopens and uninstalls on Linux x64 and Windows x64.
  - The package check rejects game content, credentials, absolute build paths and undeclared libraries, each proven with a seeded violation.
  - All five modes and all seven reload domains run in the headless lane on both platforms, or are listed as unsupported with a reason.
  - The guides let a reader build a sample panel using only the installed SDK.

### 4.8 Execution order

**Longest dependency chain:** `LS-02 -> LS-04 -> LS-08 -> LS-11 -> LS-14 -> LS-15 -> LS-16 -> LS-17 -> LS-18`.
Several chains tie at this length, for example through `LS-10` instead of `LS-08`.

**Can start now, in parallel:** `LS-01`, `LS-02` and `LS-03`.

**First useful release:** `LS-01` to `LS-04`, plus `LS-08`. That gives creators a standalone kit and material tool
with no worker, bridge or checkpoint.

**Files that need one owner at a time:**

- `docs/security-threat-model.md`: `LS-05`, then `LS-14` and `LS-13`.
- `tools/studio/worker/WorkerSession.cpp`: `LS-05`, then `LS-12`.
- Shared CMake lists and the panel registration table: keep each mode's registration in its own file.

**Cross-repository rule:** `LS-14` lands the `lum-studio.v1` schema first. `LS-15` pins its digest. `LS-16` needs one
linked issue in each repository.

## 5. Owner alignment record (Locked 2026-12-22)

All strategic decisions are locked and reflected in `studio-taskgraph.json` and the GitHub Milestone **`Luminumbra Studio & Live Agentic Authoring`**:

| Decision | Locked Direction |
| --- | --- |
| **Target games & non-goals** | Focus on the 5 core archetypes: open-world survival/exploration, **GTA 6 / Crysis / Arma-scale open-world action, combined-arms & FPSs (16+ km scale)**, co-op continuing-host worlds, systemic RPGs/world-builders, and **Garry's Mod-style physics/scripting/modding sandboxes**; keep explicit non-goals (no Blender replacement, no single-shard MMO, no mobile/console/web/macOS in this milestone). |
| **Visual bar & GPU baseline** | **Photorealism-forward PBR (GTA 6 / Crysis-grade)** — accept a heavier GPU/VRAM baseline (RTX 3060 12 GB entry-recommended, RTX 5070 / 5070 Ti 12–16 GB creator/ultra) and FPS-grade frame pacing / input-latency headroom (`60+ FPS` hybrid RT / `90–120 FPS` raster). |
| **Schedule** | **Wait to start Studio W0+ until Milestone #6 (`v0.7.0 — Rendering foundation` / Vulkan backend) lands** so `ImGui` docking (`LS-01`) and `StaticViewport` (`LS-02`) build directly on Vulkan. |
| **Session safety & rollback** | Sim edits strictly in forked, tainted sessions; exact `SessionCheckpoint` restore first -> optimize toward `< 5 ms` COW second. |
| **Native plugin reload** | **Extend C Plugin ABI** with versioned `serialize_state` / `deserialize_state` hooks (`LS-13`) for in-place hot-swap inside the isolated worker, failing closed to `SessionCheckpoint` restore. |
| **Agent autonomy & Banso bridge** | **Tier 0 + Tier 1 cosmetic auto-accept** under semantic leases (one-key rollback preserved); mandatory human approval for VQ Promotion -> PR and all SimData/authority patches; optional Studio bridge off by default (absent from shipping game); Tier 2 cloud critique asks once/session. |
| **Distribution** | **Unsigned preview Studio binaries** (Linux x64 + Windows x64, SHA-256 digests, separate from game download) first -> signed releases later. |

### Reference interview options (archived)

Each question has a recommendation, so a short answer is enough.

1. **What ships first?**
   - A. Standalone kit and material tool **(recommended)**
   - B. In-game overlay for world editing
   - C. Nothing until all five modes work
   - *Trade-off:* A is useful soonest and avoids the hardest dependencies. B shows more of the engine.

2. **When does this milestone run?**
   - A. Foundations now, the rest after current release work **(recommended)**
   - B. Full priority now
   - C. After the Vulkan backend
   - *Trade-off:* C avoids some viewport rework but delays every creator benefit.

3. **Where may simulation edits run?**
   - A. Only in a forked, tainted session **(recommended)**
   - B. Also in the open local world, after a warning
   - C. Preview only
   - *Trade-off:* B is more direct but puts real saves at risk.

4. **What must rollback guarantee at first?**
   - A. Exact restore, even if it pauses for longer **(recommended)**
   - B. Hold the feature until it is both exact and under 5 ms
   - C. Fast restore of selected systems only
   - *Trade-off:* C can diverge later without an obvious cause.

5. **How much may agents do alone?**
   - A. Stage only; a person accepts everything
   - B. Hot-apply cosmetic patches under a lease; a person accepts what is kept **(recommended)**
   - C. Accept cosmetic patches automatically after critique
   - *Trade-off:* B keeps iteration fast without giving away the final decision.

6. **Who gets the Banso bridge?**
   - A. Development builds only
   - B. An optional Studio component, off by default **(recommended)**
   - C. Every Studio install, on by default
   - *Trade-off:* B lets outside creators use it, but it becomes a supported security surface.

7. **How is Studio distributed?**
   - A. Source only, as today
   - B. Unsigned preview binaries with digests, then signed releases **(recommended)**
   - C. Signed binaries only
   - *Trade-off:* B reaches creators sooner. Signed releases need owner-held keys.

8. **What must Studio do on a GTX 1060?**
   - A. Static modes and one viewport **(recommended)**
   - B. All five modes at reduced quality
   - C. Not supported; the game still is
   - *Trade-off:* B makes 6 GB of VRAM a limit on every world tool.

9. **When may frames leave the machine for Tier 2 critique?**
   - A. Ask every time
   - B. Ask once per session, with a visible indicator **(recommended)**
   - C. Always allowed
   - *Trade-off:* A is safest but interrupts repeated critique.

10. **How should native plugins reload?**
    - A. Restart the worker and restore the checkpoint **(recommended)**
    - B. Add state save and restore to the plugin ABI
    - C. Leave native reload out of this milestone
    - *Trade-off:* B is smoother, but every plugin author must support it, and it becomes part of the stable ABI.

**Decisions that block issue creation:** 1, 2, 3 and 7. The others can be settled before their wave starts.
