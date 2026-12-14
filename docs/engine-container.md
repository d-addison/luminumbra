# Client container

The game and developer console use the same module descriptor and registration
operation, `Debug::DeveloperWidgetRegistry::Register(WidgetDef)`. The instances
have different lifetimes. The console seals its inventory after startup and owns
developer key bindings. The RmlUi host owns its screen catalog, with no developer
hotkeys for screens. A screen ID is a document path relative to the UI directory.
A duplicate ID, invalid parameter schema or overlapping default chord fails
registration. Check the return value when extending the catalog.

The reusable parts are in `ui/core/Parameter.h`, `ui/core/ScreenStack.h` and the
existing debug registry. The app supplies the services and the game catalog in
`app/RegisterDeveloperWidgets.cpp`, `app/GameScreens.h` and the client composition
root. Game content, page markup, actions, HUD element IDs, and the choice of
which systems to expose belong to the game. The existing C++ event adapters
still implement the game's world, photo and save operations. An installed
engine script binding for these operations remains future work. See
[engine and game ownership](engine-game-boundary.md) and
[the console guide](developer-console.md).

## Add a module

1. Add the stable ID, title, category, description, default chord and presentation
   in `BuiltinDeveloperWidgets`. Keep a unique persistence key. Use `shortcuts`
   for effect actions, and `Presentation::ActionOnly` for a command without a
   window. Commands and hotkeys call the existing command registry.
2. Bind a `DeveloperWidgetService` under the same ID in the composition root.
   Set `available` to return a reason when a required service is absent.
   Content callbacks draw inside the provided window. Use a lifetime that
   covers the whole registration, or query the current service on each call.
3. For a generated form provide `parameters` and `access`. For example, a
   host-owned `Debug::ParameterDraft` named `lighting` can supply both.

```cpp
lighting.Add({"sun.angle", "Sun angle", 35.0, 0, 90, 0.5, "deg",
              "Local preview elevation"});
auto& panel = widgetServices["preview.sun"];
panel.parameters = lighting.fields;
panel.access = lighting.Access();
```

A field's initial value determines its type. Use a bool, int, double or string.
String choices store stable values. Bounds clamp edits and the step determines
the input increment. Set `restart` for staged operations. The optional
`access.unavailable` callback explains disabled fields. The ImGui host supplies
the palette, field filter, defaults and undo. The F7 panel owns its history
because switching assets replaces the entire schema. Its `current_fields`
callback indexes the loaded draft without allocating a preview while hidden.

## Add a screen or settings page

Pass a catalog callback to the two-argument `Rml_UIManager` constructor, or
extend the game catalog used by the one-argument constructor. Register a
`WidgetDef` with `presentation = Presentation::Screen`, a document ID such as
`journal.rml`, a `first_focus` element and a fallback `back` document. Set the
document body's ID to its filename stem. Add a button with
`data-screen="journal.rml"` in the parent and a `back_btn` in the child.
Declare hosted HUD elements in the document's `elements` list. Ask
`HostedElement` for the active element after each load.

`RequestLoadDocument` starts a new root, `PushScreen` remembers the invoking
element, `ReplaceScreen` keeps the parent, and `Back` pops or follows the
fallback. Only an adopted document advances the stack. Nested pages fade in
during interactive navigation. Esc and controller B use Back. At the pause
root, the app resumes. Tab and Shift+Tab move focus. Up and Down also move
focus outside selects. Left and Right adjust sliders. Enter or controller A
activates the focused item. The right bumper advances focus out of a select.
Mouse clicks use the same handlers.

To add a settings page, follow these steps.

1. In `SettingsParameters`, add a page, for example
   `page("camera", {{"setting_zoom", "Zoom", 1.0, 0.5, 2, 0.05, "x"}})`.
   Keep page and field IDs simple and unique.
2. In the settings body add
   `<div id="page_camera"><div id="fields_camera"></div></div>`.
   The renderer supplies the tab and form. Include the new page in the
   scrolling page style. Authored controls with matching IDs keep their
   specialized layout. Declare any extra action IDs in the screen descriptor.
3. Set `bridge.fields["setting_zoom"]` to the game's parameter accessors and
   include the value in the profile save operation. The read and write
   callbacks must use the field's registered type. Add the page to the
   maintained screenshot list and run the control completeness test.

Settings edits preview live. **Revert** restores the entry or last successfully
applied checkpoint. **Defaults** applies the page catalog defaults across
settings and resets the displayed gameplay bindings. **Apply & save** advances
the checkpoint on success. Back retains the client's existing save-on-leave
behavior. Graphics keep their frame-boundary staging, session overrides and
debounced persistence. The performance HUD and developer bindings keep their
own immediate preference lifecycle. Window mode and resolution in the menu
take effect at restart. The F8 display tools retain live native window controls.

The game theme is `data/ui/game_theme.rcss`. Layout uses density-independent
units and text uses root-relative sizes. The host sets density, root font
size and the contrast class. ImGui has a separate style adapter and shares
the profile scale. Schema 1 user preferences accept absent dock, text scale
and contrast fields. The game does not put these preferences in world saves.

## Content and ownership

The model inspector reads compiled meshes and validates a prefab against its
project root, generation and digest. Its bounded CPU wire preview leaves the
current window and renderer in place. The standalone [static preview](static-preview.md)
has its own renderer lifecycle. Animation sampling uses a local clock and a
companion mesh rig. Materials and texture references are read-only.

`debug/PresetParameters.h` is the single preset metadata adapter. It walks
the loader-resolved `generation_params` by JSON pointer, including array
indices. Replace fallback bounds and label-based help there when the preset
registry supplies ranges and descriptions. Bounds are editing aids. The
existing loader validates the candidate before preview or application.
A preset export contains a JSON Patch for that subtree. A system export
contains changed properties and complete changed vectors. Both use schema 1
and live beside the user profile. Neither is auto-applied.

## Migration audit

The table records the previous behavior, including deliberate read-only
surfaces. Shortcut and command spellings are in the console guide.

| Surface | Finding | Action |
|---|---|---|
| F1, console.help | Inventory and resolved help worked. Search omitted commands and fields | Keep the hub and add a palette |
| perf.hud, perf.gpu | Live counters and GPU pass times worked. HUD switch has two entry points | Retain one preference and passive focus policy |
| render.shaders, shader.reload | Roster, rollback diagnostics, watch, reload and supported uniform edits worked. A pass can overwrite a uniform | Retain F10, F5 and the render-thread queue |
| render.debug_views, render.wireframe | Panel visibility and effect actions were distinct | Keep F6 and F9 separate from panel visibility |
| runtime.time, runtime.time_indicator | Time controls and reset worked. Passive indicator hides at normal speed | Keep photo scope exclusions and reset |
| player.state, farm.debug, world.creature_labels | Diagnostics need a live owner. Labels have no input | Retain service checks and passive labels |
| ui.data_stream, ui.debugger | Stream inspection worked. Debugger owns its window | Keep external visibility synchronization |
| client.settings | Duplicated live tunables lacked per-field reset and undo | Share field definitions with settings. Keep native window and binding actions |
| world.generation | Limited sliders, inactive layer choices, no preset-wide reset or undo | Load presets, generate fields and provide real slice layers, validation and export |
| system.config, render.environment | No dedicated staged system form or local environment tools | Add generated forms and isolate previews |
| assets.models, assets.animations, assets.materials | No discoverable in-client inspectors | Add registered content browsers and preview tools |
| help, widgets, bindings, log clear, log level | Working session queries and log operations | Add to palette |
| widget show, hide, toggle, bind, unbind | Already shared visibility and conflict validation | Preserve dispatch and profile storage |
| shader reload, shader watch, render debug, debug-cycle, wireframe, wireframe-toggle | Working effects with renderer dependencies | Keep typed commands and availability |
| time scale, slower, faster, reset | Bounded live speed changes with reset | Keep existing constraints |
| settings save, settings defaults developer | Preference retry and developer-only reset worked | Retain scope and include new layout data |
| main_menu, world_selection | Direct routes lost the origin on nested return | Register paths and push from buttons |
| world_creation | Preset, customization, naming and weather controls worked. Preview ignored the seed | Include converted seed in preview identity and candidate |
| pause, gallery | Settings and gallery could return to the wrong parent | Restore initiating focus. Escape pops one level |
| hud, photo_mode, codex, window | HUD elements were accessed ad hoc. Window lacked a matching body ID | Register all documents and HUD slots. Keep gameplay lifecycle |
| Settings display | Window stepper and VSync mirror hidden selects. Frame cap, resolution and FOV lacked a shared checkpoint | Register controls, label restart cases, fix toggle positioning and share defaults |
| Graphics | Preset, render scale, grass enable, density and both fade distances, terrain distance, near refinement, shadow resolution, volumetrics and UI blur had specialized controls | Register all fields. Keep hardware detection, reset overrides, session labels and save retry |
| Audio | Master, music and SFX had separate sliders | Generate all three and retain disabled playback reason |
| Controls | Sensitivity and photo, shutter, forward, back, jump and sprint bindings had no common revert. Key chips could stay at the capture prompt | Add checkpoint and refresh after capture or cancellation |
| Developer controls | Performance HUD, resolved help and console link already worked | Preserve shared actions |
| Accessibility and form actions | Only interface scale was available. Back saved without a revert option | Add text scale, contrast, defaults, revert and explicit apply |

## Inspect the container headlessly

Build `ui_smoke_test` and run it with
`--gtest_filter=UiSmokeTest.Captures*` under a hidden GL context. The test
uses the existing screenshot writer and layout collector. The build's
`test-artifacts/ui/screenshots` directory receives PNG and layout JSON pairs.

| Fixture | Views |
|---|---|
| Maintained RmlUi documents at 800 × 600 | `main_menu`, `world_selection`, `world_creation`, `pause`, `settings_display`, `settings_graphics`, `settings_audio`, `settings_controls`, `settings_accessibility` |
| Developer console at 1280 × 800 | `developer` with system and environment forms sharing the right edge |

The menu fixture has no running game or audio backend. The developer fixture
uses a temporary profile and shows the reasons for unavailable game services.
These captures exercise layout and styling. Full-scene and physical controller
acceptance are separate from these fixtures. Keep capture output in the build
directory. See [the visual catalog](visual-catalog-ui.md) for scenario coverage.
