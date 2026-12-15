# Hybrid UI review

Hybrid C is the default. The shared style uses bundled Lora, warm page rules,
teal actions and a common set of drawn icons. Settings → Accessibility switches
to Print (A) or Luminous (B) live. Reduce motion turns off motes, page movement
and control transitions. High contrast hides motes and makes text panels opaque.

| Screen | Changes |
|---|---|
| Main menu and pause | Ruled title page, stronger text backing, shared navigation states and focus outlines. |
| Saved worlds | Selected rows, wrap room for metadata and a scrolling list above fixed actions. |
| New world and preview | Wider parameter labels, wrapping weather choices, separate preview controls and a fixed creation footer. |
| Display and graphics | Shorter stepper labels, wrapped shortcut help, full-width preset selection and stacked columns at large type. |
| Audio and controls | Aligned values, common sliders and binding rows, a shorter developer shortcut action. |
| Accessibility | Live theme, text, scale, contrast and motion controls with preview, defaults and revert. |
| HUD | Dark backing for objectives, farming, hints and version. The center stays clear. |
| Gallery, photo mode and codex | Scrolling collections, shared star icons, legible lens values and a capture verdict. Removed inactive paging and Keep/Retake prompts. Capture still saves automatically. |
| Loading, progress and dialogs | Wrapped loading status, separate percentage, themed bars and named overwrite and delete confirmations. |
| Toasts and errors | Escaped, wrapped notices expire after seven seconds on the presentation clock. |
| Developer console and panels | Shared ImGui palette and Lora, wrapped logs, responsive parameter rows, plots and status colors. |

## Preferences

Only the user settings schema advances to 2. Schema 1 keeps its existing graphics
profile. Unversioned files still use the older graphics conversion. Both start
with `user.video.theme_id` set to C and `user.video.reduced_motion` off. The next
normal save records both. Unknown theme IDs fall back to C. Recovery still
protects unreadable and future files from overwrite.

## Evidence

- On `4c4065161f`, `DeveloperPersistence.ThemeRoundTripAndSchemaOneMigrationPreserveProfile`
  failed because schema 1 stayed at 1 and version 2 could not be saved. It now
  compares the entire migrated profile and verifies save, reload and resave for
  A, B and C. See `build/theme-red.log` and `build/suite-developer_settings_test.log`.
- The earlier layouts exposed 2.03 to 1 contrast for locked codex names,
  missing rating glyphs and overflowing photo and creation labels. The expanded
  gate passes all 176 layouts. The motion test caught visible motes when disabled.
  A lens test caught a 104 px ISO value in a 95 px column. Both now pass.
  See `build/gate-red.log`, `build/motion-red.log`, `build/readout-red.log`,
  `build/suite-ui_smoke_test.log` and `build/sheets.log`.
- UI smoke and page loading, both developer console suites, developer settings,
  bridge tests, all six Shell tests, loading and world preview tests passed.
  The separate A/B/C review passed 93 layouts.
- The asset tool reads the index. Its write and check ran against a disposable
  snapshot of the working assets because the checkout index is read-only.
  All 256 hashes and file lengths also matched the files on disk.

## Review files and limits

[Reproduction commands](@ref reproduce-the-hybrid-ui-review)
generate the following files under `build/debug/test-artifacts/ui/`.

| Path | Coverage |
|---|---|
| `theme-c-sheet.png` | All 22 views at 1280 × 720 and two large-text samples |
| `theme-c-sizes.png` | Each view at 800 × 600 and 2560 × 1440 with 150% text |
| `theme-c/` | Frames and layouts at four resolutions including 1920 × 1080, with 100% and 150% text |
| `theme-c-pairs/` | 22 before/after pairs at 1280 × 720 using the archived baseline |

The review uses hidden framebuffers, a seeded world image and fixture data.
Contrast checks composite text and nested surfaces over white. They do not
sample every animation frame. Developer captures show the console with system
and environment panels. Other panels share the skin. Interactive play and
individual screenshots of every developer module remain outside this review.

Changes in the shared UI and debug directories and RmlUi documents were needed
for live preferences, transitions, icons, layout and the ImGui skin. Simulation,
world generation, presets, world saves and authority rules are unchanged.
