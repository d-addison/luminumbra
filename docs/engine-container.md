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
still implement the game's world and save operations. An installed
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

## UI theme review

Hybrid (C) is the default for new and migrated profiles. Settings → Accessibility
offers all three themes, text and interface scale, high contrast and reduced
motion. Apply & save writes `user.video.theme_id` and `user.video.reduced_motion`
in settings schema 2. Revert restores the checkpoint and Defaults selects C.

The palette file `data/ui/themes.json` still uses its own schema 1.
`SettingsBridge::GetThemeId` supplies the user's choice and
`RmlUiManager::SetThemeId` switches the open screen and developer palette
without replacing the document. An invalid request or incomplete palette
leaves the current theme intact.

| ID | Direction | Trade-off |
|---|---|---|
| A | Photographic novel, elevated | The asymmetric title, gold rules and grain frame a large view of the world. It has the quietest motion. |
| B | Luminous dark | The centered glass panel keeps the title readable over bright scenes. It covers the center of the landscape and uses more blur and glow. |
| C | Hybrid | The open composition keeps the landscape visible. Mint actions stand out from the warm type, with more movement behind the text than A. |

The file interface expands color roles such as `$ink` and `$accent66`
before RmlUi parses RCSS. The optional last two hex digits set alpha.
Theme media queries in `game_theme.rcss` and `pages.rcss` select geometry,
materials and motion. The game renderer draws original line icons, film
grain and a seeded light mask. The main menu lets the host's live world
show through. The developer style uses the same colors and bundled Lora.

Density follows the smaller of width / 1040 and height / 720, with a
floor of 0.875 before the user's scale. Type also follows the profile text
multiplier. Push fades in from 13 dp right over 180 ms and Back returns
from 10 dp left over 140 ms. Hover changes colors or indentation over
120–150 ms. Toggle knobs travel for 160 ms. The light mask drifts for
13 seconds in each direction. The presentation clock drives these effects.
Scripted capture mode suppresses navigation transitions. Reduce motion hides
the motes and disables page and control animations. High contrast also hides
the motes and uses opaque surfaces. Large text stacks the graphics columns
and moves long lists into vertical scroll regions above the footer actions.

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

### Reproduce the hybrid UI review {#reproduce-the-hybrid-ui-review}

From the source root with the debug preset configured, Xvfb and ImageMagick
installed, run

```sh
cmake --build --preset debug -j4 --target ui_smoke_test worldgen_preview_test
LP_NUM_THREADS=4 xvfb-run -a bash test/ui/theme_c.sh
python3 -B test/ui/check_mockups.py --theme-c --sheets
```

The script captures each view at 800 × 600, 1280 × 720, 1920 × 1080,
2560 × 1440, 3440 × 1440 and 3840 × 2160 with 100% and 150% text.
Each resolution has a separate
`Ui/ThemeCReview.DISABLED_Capture` test case. The PNGs and measured layouts
live in `build/debug/test-artifacts/ui/theme-c/{default,large}/`. The two sheets
are `theme-c-sheet.png` and `theme-c-sizes.png` in the parent directory.
`bash test/ui/theme_c.sh --sheets-only` rebuilds the sheets and checks the
measurements. When a baseline is present in `theme-c-before/default/1280x720/`
it also builds side-by-side comparisons in `theme-c-pairs/`.

The gate checks the expected view, line widths, clipping, control dimensions,
theme roles, version labels and contrast. It composites nested surface colors
over white to model bright scenery behind text. The developer view covers the
console and two docked panels. See the [review report](ui-theme-c.md) for
evidence and limits.

### Reproduce the three theme mockups

From the source root with the debug preset configured, a GL-capable Xvfb
display and ImageMagick's `montage` installed, run

```sh
cmake --build --preset debug --target worldgen_preview_test ui_smoke_test -j4
LP_NUM_THREADS=4 xvfb-run -a bash test/ui/mockups.sh
```

The opt-in world preview test builds a mountain scene at seed 4242 with
the engine render pipeline, waits for terrain uploads, and writes a
1920 × 1080 frame to `test-artifacts/ui/preview.png` in the build.
The UI test draws the actual documents and developer panels over that
same frame in a hidden framebuffer. This makes the comparison repeatable.
The saved-world catalog uses three fixture entries. No game process or
existing player profile is required.

Look under `build/debug/test-artifacts/ui/mockups/` for `A/`, `B/`, `C/`
and the corresponding `A-sheet.png`, `B-sheet.png` and `C-sheet.png`.
The sheet rows show main menu and saved worlds, creation and graphics,
accessibility and pause, HUD and developer panels, then the 800 × 600
and 2560 × 1440 menus. The other PNGs use 1280 × 720. Additional layouts
exercise every settings tab and the remaining RmlUi views at both endpoints.

Run `python3 -B test/ui/check_mockups.py --sheets` to recheck artifacts.
Only the review sidecars add measured glyph bounds, scroll context,
computed control colors checked against theme tokens, and the ImGui
style check. Vertical scrolling is permitted inside scrollable content.
The gate checks a 4% title inset, a 28 px minimum control size at default
scale, the exact VERSION string, and WCAG AA 4.5 to 1 for authored text
and surface color pairs. The contrast check covers the tokens. Review
transparency over changing scenes and non-default user scales separately.
