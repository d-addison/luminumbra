# Developer console

The client provides one developer console and a widget registry in both ordinary
and QA builds, including Release. F1 opens the hub by default. Ordinary Settings
also provides **Controls → Developer bindings and hotkey help**, so an unbound
console remains accessible.
Opening it leaves simulation running. Closing the hub preserves widget visibility
and active rendering effects.

## Widgets and shortcuts

The hub lists every module with a short description, resolved hotkeys and any
unavailable-service reason. The palette matches IDs, titles, categories, descriptions, registered parameter
names and command help without regard to case. Pick a command to fill the input,
complete its arguments and press Enter. Pick a parameter to open its panel.
Panel rows provide Toggle, Show and Hide. Each binding provides Rebind and Unbind;
effect bindings also provide Run. Action-only modules explicitly have no panel.
A window close button uses the same visibility operation as its row and commands. Interactive panels can remain open after the hub closes; passive
widgets draw independently and never take focus.

| ID | Default visibility | Default shortcut | Presentation |
|---|---|---|---|
| `perf.hud` | On | Unbound | Passive frame performance |
| `perf.gpu` | Off | F3 | GPU pass diagnostics |
| `render.shaders` | Off | F10 | Shader roster, reload and uniform editing |
| `shader.reload` | No panel | F5 | Reload all shaders |
| `render.debug_views` | Off | F6 (cycle views) | G-buffer view controls |
| `render.wireframe` | Off | F9 (toggle effect) | Wireframe effect controls |
| `world.generation` | Off | F7 | Independent generation preview |
| `client.settings` | Off | F8 | Client settings |
| `runtime.time` | Off | `[` slower, `]` faster, `\` reset | Time controls |
| `runtime.time_indicator` | On, when scale differs from 1 | Unbound | Passive time indicator |
| `player.state` | Off | Unbound | Current player diagnostics |
| `farm.debug` | Off | Unbound | Farming diagnostics |
| `world.regions` | Off | Unbound | Region ledger, field pages and water work |
| `world.creature_labels` | Off | Unbound | Foreground creature labels |
| `ui.data_stream` | Off | Unbound | UI stream diagnostics |
| `ui.debugger` | Off | Unbound | RmlUi debugger adapter |
| `console.help` | Off | Unbound | Generated help |
| `system.config` | Off | Unbound | Stage system flags and parameters, export changes |
| `assets.models` | Off | Unbound | Static and skinned mesh inspection, pinned prefab preview |
| `assets.kits` | Off | Unbound | Pinned kit parts in the current world |
| `assets.materials` | Off | Unbound | Material and texture references |
| `assets.animations` | Off | Unbound | Clip player, rig and sampled pose |
| `render.environment` | Off | Unbound | Local solar time and weather overrides |

Effect bindings belong to their module rows: `shader.reload`, `render.debug-cycle`,
`render.wireframe-toggle`, `time.slower`, `time.faster` and `time.reset`. Showing or
hiding their panels does not perform these actions. In the free camera only
`time.reset` works; the slower and faster shortcuts are suppressed there.

These are defaults. Module rows, **Actions and resolved bindings**, generated Help,
`bindings` and the ordinary Settings shortcut list report the actual bindings, including
changes and conflicts. Help also includes gameplay bindings and loading and
farming presentation controls. Availability snapshots refresh on
opening the hub and world/menu transitions; **Refresh services** updates them
explicitly without polling hidden services every frame.

Use **Dock** inside an interactive module to attach it to the left, right or
bottom edge. Panels sharing an edge tile in registry order. Select **floating**
to move and resize again. The pinned ImGui build uses the application layout
store. No ImGui ini file is needed.

In generated forms, **Default** resets one field and **Undo edit** walks the
last 128 changes in that module. System changes are staged. **Export changed
values** writes `exports/systems-changes.json` next to the profile. Review
and merge it into an appropriate developer configuration explicitly. Staging
does not alter installed content or the live simulation. The environment panel
previews light and weather only while visible.

F7 reads installed presets. Change the signed seed, inspect a slice and filter
the parameter list by path. After editing, **Regenerate preview** runs loader
validation. The export records the base, seed and a JSON Patch relative to
the resolved generation parameters in `exports/preset-changes.json`. Selecting
another preset discards the current draft.

The generation preview is allocated lazily when its contents first draw. Changing
preview parameters, showing or hiding it only affects the preview. **Apply &
Regenerate** remains an explicit button, enabled only with an ordinary local world.
Menu backdrops and automated scenarios are not application targets. There is no
live-world regeneration console command.

The RmlUi debugger retains its own rendering. Close the hub and other developer
panels to interact with that inspector; its adapter still participates in
visibility, persistence and Escape ordering. Loading UI, the free camera and
ordinary farming UI follow their existing
lifecycle or gameplay rules rather than developer preferences.

## Commands

Commands validate arity and typed arguments before invoking an operation. Floats
must be finite; time scale is limited to 0–16. Unknown IDs, modes, conflicting
bindings and trailing arguments are rejected. Quoted arguments support names
containing spaces. There is no scripting language or arbitrary simulation setter.

| Command | Operation |
|---|---|
| `help [command]`, `widgets`, `bindings` | Generated syntax, inventory and resolved bindings |
| `widget show/hide/toggle <id>` | Change one visibility preference |
| `bind <action> <chord>`, `unbind <action>` | Change a widget or action binding |
| `shader reload [all\|name]`, `shader watch <bool>` | Queue shader work or enable the independent watcher |
| `render debug <mode>`, `render debug-cycle` | Select or cycle off/albedo/normal/depth/material/position |
| `render wireframe <bool>`, `render wireframe-toggle` | Set or toggle the rendering effect |
| `render lod-crossfade-all <bool>` | Extend temporal LOD fades to all mesh levels |
| `time scale <value>`, `time slower/faster/reset` | Explicit runtime time control |
| `player noclip` | Toggle free flight in the loaded world (no key or gamepad button toggles it). Only in a run started with `--developer`; otherwise it says so and does nothing. A joined game's own rule always applies. `--profile-fly N` runs move the camera on their own without `--developer`; they do not open this command. |
| `player hearth [sky_open]` | Place a stand-in hearth with a woodpile two metres ahead; `0` shelters it from rain, `1` (default) leaves it open |
| `settings save`, `settings defaults developer` | Retry saving or reset developer preferences only |
| `log clear`, `log level <level>` | Clear or filter the console display |
| `capture bundle [mode]` | Queue a local snapshot of the next ordinary play frame |

With `render.taau` enabled, hero props and trees switching to or from impostors
share pixel coverage between two levels for up to seven frames. Shadows use a
single level throughout. Use `render lod-crossfade-all true` to compare that
behavior on ordinary props, intermediate tree levels and skinned meshes too.
Use `false` to restore the default. The preference is `user.video.lod_crossfade_all`
and can be saved with `settings save`. With temporal resolve off, every change
is immediate.

For example, `widget hide perf.hud`, `bind perf.gpu Ctrl+F3` and `shader reload all`
use the same operations as UI buttons and shortcuts. Shader reload executes on
the render thread with existing rollback behavior. Hiding the shader panel does
not stop an explicitly enabled watcher. Uniform edits remain runtime-only and
may be overwritten by the rendering pass that owns a uniform.

Press Tab in the command field to complete a command or argument. For multiple
matches the console inserts the common prefix and lists candidates in sorted order.
For example, `render debug d` completes to `render debug depth`. Dotted names such
as `render.debug` work too. Single-word commands use the `console` namespace,
so `console.help time.scale` and `help "time scale"` show the same range and
availability. Completion never runs a command.

Input is limited to 4 KiB. Up and Down recall up to 128 submissions and restore
the edited draft. Blank lines and consecutive duplicates are skipped. On clean
shutdown the client writes successful lines from this window to
`console-history.txt` beside the user settings, when an absolute profile path
is available. This plain-text file is private user data. Delete it while the
client is closed to clear recall. Loading accepts at most 524,416 bytes including
line endings and never executes entries. Malformed files are ignored as a whole.

The session log ring keeps the newest 2,048 records within a 512 KiB message
budget. Each record holds severity, timestamp, sequence, a truncation flag and
up to 8 KiB of text. Filtering affects only the display. Clearing releases
message storage and preserves the sequence, eviction and truncation counters.

### Local inspection captures

Run `capture bundle` during ordinary play. The console reports the result and local
directory under `captures/` beside the user settings. A queued request covers one frame.
The default mode, `public`, includes engine version and revision, rendering configuration,
camera lens, GL adapter identity, metric samples and log metadata. Log messages, camera
pose and module state stay out of this bundle. Nothing is uploaded.

Use `capture bundle private` for log text, camera pose and module contributions.
Use `capture bundle private-renderdoc` to also capture GPU resources. Both modes
can include sensitive data. The client brackets rendering only when the RenderDoc
in-app API is already present and idle. A missing SDK or missing new capture leaves
RenderDoc unavailable in the manifest. An SDK file can exceed the storage limit
during recording. The client rejects oversized bundles after the SDK closes its file.

The published limit is 256 MiB per directory including `manifest.json`. The manifest
lists byte counts and SHA-256 digests for `metrics.json`, `logs.json` and any
`modules.json` or `frame.rdc`. Use `LocalCapture::Verify` to check the files against
the local manifest. This checks accidental corruption and missing or extra files.
It provides no authentication against someone rewriting both manifest and artifacts.

The GPU panel shows completed timestamp pairs from the rendering context. Age counts
rendered frames. A pending, invalid or stale
pass withholds the sum. A pass the frame did not record shows unavailable and is left out. CPU
counters without a producer frame show unknown age. NVML benchmark data requires
one NVIDIA board matching the GL renderer and successful power and clock reads.

### Module lifecycle

On the host thread, use `console.Inspectors().RegisterForModule` and
`console.Widgets().RegisterForModule` with the host-assigned module ID. Register
widgets before console initialization seals the bindings. IDs use up to 80 ASCII
letters, digits, underscores, dots, hyphens or colons. Each module can own two of
eight inspector panels and eight of 64 widgets. Each panel holds up to eight metrics.
Publish completed samples on the owner thread. Draw from the value returned by
`Read` using the same frame clock as the producer.

Use `console.PublishCaptureContext(module, text)` to replace a private snapshot
with up to 64 KiB of UTF-8 text per module for up to eight modules. The console
copies the text immediately. In the module shutdown hook call
`console.UnloadModule(module)` between frames before releasing callback state.
A refusal during drawing means the host must keep the module alive and retry
after the draw. Unload invalidates handles, closes visible widgets, removes their
bindings and clears private context. Copied snapshots remain readable.

### Command hosts

Register dotted names and typed arguments with `Luminumbra::Commands::Registry`.
Use `Submit` for text or `Dispatch` for a name and separate argument strings.
Both return a status and message. The host supplies the entry point, authority
and permission. A read-only caller can run only read-only local definitions.
Local handlers own presentation state and must leave simulation state untouched.
The client's own registry uses `Seal()`, which disables authoritative execution.
Lines that name no local command go to the current session instead. A local name
always wins over a session name.

A simulation host can call `SealForTicks(completed_tick)` instead. With matching
authority and modify permission, a valid change returns `Queued` and its target
tick. Up to 128 changes can wait for the next tick. Call `ApplyTick(tick)` once
per consecutive simulation tick, including empty ticks. A skipped or repeated
tick leaves the queue intact. The registry checks availability again at the
boundary and returns final results in submission order. Keep these entries for
replay and dispatch the same names and arguments before the same ticks. Treat
the entry point as diagnostic metadata. The rolling dispatch history retains
only the last 128 recognized submissions and their admission results.

`GameSession` owns one tick queue for authoritative commands. Submit through
`GameSession::SubmitCommand`, or `ServerWorldRunner::SubmitCommand` on a server.
The embedding host authenticates the caller and supplies the permission. Commands
run at the start of the next fixed tick, before regional activation.
`TakeCommandResults` returns the final results, and a server also reports them in
`ServerTickReport::command_results`. The console prints the target tick on
admission and the result after the tick. A client that mirrors a server refuses
session commands, because a local change would fork its world. The session does
not write accepted commands to replay files. A host that records replays must keep
the submitted lines with their ticks.

### Module commands

A module registers its commands as one batch with `RegisterForModule(module, ...)`,
before or after sealing. An existing owner, a taken name or one invalid definition
refuses the whole batch. `UnregisterModule(module)` removes every definition of that
owner. Its queued commands stay in order and finish as `Unavailable`. A refusal
means a command callback is running and the module must stay loaded.

Modules that act on a session use `GameSession::RegisterModule` and
`GameSession::UnregisterModule`, which also cover scheduled
tasks. See "Module tasks" in the [engine guide](engine-guide.md).
Loading or closing a world cancels queued commands but keeps the registrations.

## Focus and persistence

Application-owned callbacks feed each UI backend once. Binding capture comes
first: Escape cancels and modifier-only presses keep waiting. The console toggle
remains usable during developer interaction; Escape closes the most recently
focused developer interaction before gameplay pause. Developer interaction blocks
movement, farming, terraforming, the free camera, mouse-look and gameplay scroll.
Focused RmlUi controls retain ownership when developer interaction closes, and
printable console bindings do not steal text-input characters. Resolved developer
actions and panel bindings, including bindings on non-function keys, remain usable
while a panel owns input. Focused console/ImGui text entry and RmlUi text fields
block developer actions, including function keys, except for a non-printable
console toggle binding such as F1. Passive widgets never acquire input ownership.

Ownership updates within the event batch, clears pending gameplay edges and
quarantines held keys until release. Cursor mode follows remaining interactions;
returning to mouse-look resets its initial mouse sample. Binding validation rejects
conflicts in overlapping scopes, window/navigation reservations and resolved
gameplay controls. On startup and developer reset, gameplay wins and conflicting
developer defaults become unbound with a reported reason.

Visibility, bindings and interactive panel layouts live in schema 1 of the existing
`user.developer` overlay. `layouts` records store `x`, `y`, `width`, `height` and
`open` by module ID, plus optional `dock` for attached panels. The hub uses `console.toggle`. Absent layout records use the
panel defaults. In otherwise valid JSON, malformed layout records, including numeric
overflow at any depth, are logged and ignored without discarding valid sibling settings.
A wrong-type `layouts` container (including an array or scalar with overflowing numbers)
is also logged and ignored as a whole. Both initial loading and user overlays apply
this tolerance only within `user.developer.layouts`; errors in other settings retain
their existing loading behavior.
The Controls settings section links to the hub for developer rebinding.
Absent `perf.hud` means on. The hub, commands and ordinary Settings performance
switch edit the same registry value. Changes save immediately; failed saves are
reported, retain dirty state and can be retried with `settings save` or the hub
button. Bounded unknown IDs survive for forward compatibility. Video, audio and
integer gameplay controls retain their existing formats. The client disables ImGui
disk ini persistence; completed moves/resizes save to the user overlay.
Saved layout open state and registry visibility stay synchronized.

Debug modes, wireframe, time scale, shader watch/uniform state and preview
parameters remain runtime-only. Developer preferences are excluded from the
simulation configuration hash. Explicit time scaling and live regeneration are
intentional runtime operations; simply displaying their controls performs neither.

See [the container guide](engine-container.md) for screen and module recipes,
the settings contract, ownership and the migration audit.

## Capture and widget registration

`--no-ui` remains a temporary override. Automated timelapse, scene, frame-scan,
render-parity, render-benchmark, survey, impostor, scenario and UI screenshot/thumbnail
runs suppress developer drawing and shortcuts without rewriting saved preferences.
The ecology timelapse retains its explicit creature-label override. Essential
loading and gameplay presentation keep their existing capture rules.

### Kit browser {#developer-kit-browser}

From the checkout used as the runtime root, build the `asset_processor` target
and prepare the local cache. For example, with a build in `build/lane`, run

```sh
python3 -B tools/assets/parts_library.py fetch atlas-fixture-v1
python3 -B tools/assets/prepare_kit_browser.py --processor build/lane/bin/asset_processor
```

Preparation verifies installed members against `parts-library/pins.json`, checks
the GLBs and compiles each distinct LOD source into `build/kit-browser`.
For [shared material kits](@ref parts-matlib), append `--matlib DIR SHA256`
with the pack directory and reviewed manifest digest. Ordinary LODs use
static prefabs. Linked LODs use the compiled mesh and its material ranges.
Repeat after changing the pins, installed bundles or processor. The client
checks the manifest, GLB and generated output digests again when loading the
list and selecting a part.

The preview uses the static prefab renderer's core PBR channels and
alpha masks. Optional material extensions retain their class label.
Skinned, morph and transparent glass LODs remain in the list with a reason
when selected. Glass needs a transparent mesh draw to preserve its blending.

In a loaded world, open F1 and enter `widget show assets.kits`. Choose a
bundle and a part, for example **atlas-fixture-v1** and **fern**.
**Reload pinned kits** rescans the cache. The [session limits](@ref parts-kit-residency)
apply before selection. The panel lists refused keys and shows the selected
bundle's GLB and texture bytes. Select an LOD to force it at any
distance. Drag **Rotation** to turn the part in front of the camera under
the current lighting. **Finish classes** colours material slots to match the
legend. **Bounds and pivot** draws a cyan world-space box and an orange
origin marker. Static previews use native resolution up to 4096 pixels per
axis with TAAU temporarily disabled. **Clear preview** or hiding the panel
removes the preview. Rendering settings return to their previous values
when the last preview or placed kit draw leaves the scene.

Preview state stays outside simulation, saves and world hashes. The browser
never names game items. For a prop part, **Place** passes the bundle key, kit
ID, part ID, manifest pin, displayed pivot and resolved draws to a placement
handler supplied by the host, which joins kit parts to game items. The client
handler reloads `data/common/items/items.json` and `parts-library`, admits the
catalogue against the pins, and requires the browser's manifest pin to match.
It spawns the one item whose `render.model_id` names the part, such as
`salvage-v1:tin_cup`, as a ground object at the pivot. That spawn follows
the normal ground object rules, so it needs active regions and a valid site.
The selected LOD follows the spawned object as it settles and disappears
when the object despawns. These visual bindings last for the current world
session. Rotation and finish colours are for inspection only.
A refused request leaves the preview active and logs the reason. Placement
requires one matching item, a valid catalogue, matching pins and a successful
world spawn. The engine's own catalogue renders no kit part, and the Atlas
fixture has only surface and scatter parts.

For a headless documentation shot, set `LUMIN_KIT_PREVIEW` in the environment
of the scene capture process. A turntable can change `yaw` in degrees per shot.

```sh
export LUMIN_KIT_PREVIEW='{"bundle":"atlas-fixture-v1","part":"fern","lod":0,"yaw":20,"finish":false}'
```

Only scene capture reads this setting. It selects the same draw without
opening the panel or placing anything. Invalid selections fail the capture.
The `KitBrowserCapture` CTest uses Xvfb and Mesa llvmpipe on Linux to check
lit pixels, depth coverage, the forced proxy and the cleared background.

### Region ledger {#developer-region-ledger}

In a loaded world, enter `widget show world.regions`. The read-only panel
shows the last schedule, work pressure, rejected inputs, page counts and storms.
Each page lists up to 16 owners in signed coordinate order. **Due** marks a
region selected by that schedule. The foliage column shows the last completed
plant tick. Water cursor and debt show how service carries over between ticks.
Use **Next** and **Previous** to inspect more owners.

For a populated capture, use a fresh save root and leave the UI enabled.
The explicit timelapse flag draws the ledger without opening the hub or
changing its settings. The detector requires three visible active rows with
contrasting labels. Check the coordinates, headers and numeric columns in the
second frame as well.

```sh
build/lane/bin/luminumbra_client_app --hidden-window --no-audio \
  --auto-create-world --auto-enter-world --world-preset archipelago \
  --timelapse-frames 2 --timelapse-ticks 8 --timelapse-settle 8 \
  --timelapse-simgrow --timelapse-region-panel \
  --timelapse-dir build/lane/region-panel --save-root "$PWD/build/lane/panel-saves"
python3 -I -B tools/perf/region_panel_evidence.py build/lane/region-panel/frame_0001.ppm
```

On the server, regional smoke and heavy artifacts include `regions`, `creatures`,
`items` and `pages` in `sub_hashes`. Smoke with `--sim-budget` also reports the
final `region_ledger` in each run alongside the existing stage distributions.

### Registering a widget

Register definitions explicitly through `app/RegisterDeveloperWidgets.cpp` after
configuration and services exist. `BuiltinDeveloperWidgets()` supplies stable
IDs, titles, short descriptions, categories, defaults, effect bindings, persistence
keys and presentation/focus policy. `Presentation::ActionOnly` explicitly represents
a module without a panel or visibility binding.
Supply availability and contents through `DeveloperWidgetServices`; missing
services remain listed with an unavailable reason. Definitions seal at startup;
duplicate IDs are rejected and mutations requested while drawing are deferred.

Callbacks must resolve the current service owner when invoked rather than retain
a player/world pointer across transitions. Contents do not create windows or
manage visibility. `debug/widgets/DeveloperWidgetUi.cpp` wraps interactive windows,
focus and closing; passive contents use windows without inputs or foreground
labels. An external presentation can mirror visibility mutations through
`visibility_changed`, with teardown clearing it before UI/context destruction.
Destroy preview GL resources before ImGui and the window context.

Hidden widgets receive no per-frame availability or draw callbacks, formatting,
uniform enumeration, preview sampling or UI stream snapshot work. Inventory/help
availability is refreshed by events. The log sink still ingests bounded records,
and existing GPU timer instrumentation continues independently of profiler
visibility. Pure registry/service tests require no graphics dependencies. The
separate `developer_console_imgui_test` target compiles core ImGui without its GL
backends and exercises the shell and widgets with fake services. Runtime acceptance
still needs an authorized Release run: fresh settings, disable/restart, all widget
controls, capture suppression and repeated world transitions.
