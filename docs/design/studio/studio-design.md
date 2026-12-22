# Luminumbra Studio — Product, UX & Visual Design Specification

Status: design and R&D specification (paired with `docs/design/studio/studio-architecture-rd.md`).

**Luminumbra Studio** is a **hybrid authoring and inspection environment** for the Luminumbra C++20 engine (`d-addison/luminumbra`). Rather than building a monolithic, disconnected external editor alongside an unrelated debug HUD, Luminumbra Studio establishes **one unified visual system, widget architecture, command vocabulary, and authority model** deployed across two first-class host postures:

1. **Standalone Desktop Engine Studio (`luminumbra_studio_app`)** — A high-density, low-fatigue desktop workstation organizing world generation, `ecotope.v1` node-graph authoring, Prop Kit v2 and `matlib.v1` lookdev, celestial/froxel atmosphere and 3-band spatial acoustics, and mod/replay/render-graph qualification into **five primary Studio Modes**.
2. **Shared In-Game Developer/Modder Overlay & Global Program UI** — An embeddable, translucent studio layer available inside any running game or host built on the Luminumbra runtime (`luminumbra_client_app`, `luminumbra_client_qa_app`, and external SDK consumers linking `Luminumbra`). Using the **exact same Theme C editorial-luminous visual language, panel registry, Command Palette (`Ctrl+K`), and data schemas**, game developers and modders summon live Studio drawers directly over active gameplay without polluting shipping saves, gameplay input bindings, or `world_hash`.
3. **Live Editing & Agentic Play-and-Build (Banso Co-Creation Runtime)** — Sub-second hot-reload across seven runtime domains (Luau, shaders, RmlUi `.rml`/`.rcss`, `ecotope.v1` IR, `physical_materials.json`, Prop Kit `.glb` assets, and hot-swappable C-ABI native plugins) paired with **in-world AI agent presence, 3D Spatial Pinning ("Click World -> Direct Agent"), streaming `[Ghost] / [A/B Wipe] / [Revert]` patch cards, and automatic deterministic pre-patch checkpoints** so humans and Banso agents build the game live while playing it.

---

## 1. Product Vision & Design Principles

Luminumbra is defined by architectural discipline: an enforced separation between the game-free engine core and game repositories (`docs/engine-game-boundary.md`), deterministic fixed-tick simulation whose hashes never depend on frame rate or GPU readback (`docs/index.md`), closed cryptographic asset pins (`docs/parts-library.md`), and an "editorial-luminous" UI identity grounded in bundled Lora typography, warm page rules, and luminous teal actions (`docs/ui-theme-c.md`, `data/ui/game_theme.rcss`).

Luminumbra Studio translates those engineering invariants directly into user experience through five non-negotiable design principles.

### 1.1 Unmistakably Luminumbra: Editorial-Luminous Craft
Generic game editors default either to sterile mid-gray CAD chrome or unstyled debug windows. Luminumbra Studio evolves **Hybrid Theme C** (`data/ui/themes.json`) into a precision instrument that feels like an **illuminated field atlas and optical bench**:
- **Ruled architectural structure:** Crisp `1px` warm brass-olive hairlines (`#6f6851` at calibrated opacities) and signature top-edge amber highlights (`#ffda92`) replace heavy bevels and muddy drop shadows.
- **Typographic hierarchy with purpose:** `Lora` serif anchors mode titles, frontispiece headers, and qualification verdicts; a clean geometric UI sans handles dense property rows and outliner trees; zero-slashed tabular monospace renders hashes, signed coordinates, frame budgets, and canonical JSON/Luau source.
- **Calibrated viewport framing:** The default **Twilight Studio** surround keeps bezel luminance dark and chromatically quiet so artists judge linear Rec. 709 albedo bands, subtle subsurface/roughness shifts, and night-route contrast without simultaneous-contrast glare, while **Daylight Draft** offers a warm vellum light mode for extended node-graph authoring, scripting, and schema review.

### 1.2 Deterministic, Truth-First Telemetry (Zero Silent Fallbacks)
In Luminumbra, an unverified pin, an unsorted `FSV1` brick record, or a software rasterizer is never silently papered over. Studio makes engine contracts legible at the moment of authoring:
- **Refusals are first-class UI states:** When `KitResidency` rejects a 17th bundle or exceeds the `1 GiB` cap, when `FarOverlaySave` flags `SnapshotMismatch`, or when `EcotopeGraph::compileToIr()` detects a cycle, Studio displays the exact typed refusal identifier, preserves the last valid viewport snapshot, and offers a one-click copyable diagnostic receipt.
- **Honest hardware & budget claims:** If Studio or a headless capture runs under Mesa `llvmpipe`, the bottom telemetry strip displays an explicit `SOFTWARE GL · IMAGE PARITY ONLY (PERF DISQUALIFIED)` badge so software frame times are never mistaken for native GPU qualification (`docs/static-preview.md`).

### 1.3 Strict Authority Quarantine (`Preview` vs `Staged Draft` vs `Committed Authority`)
Developers and modders must always know whether touching a slider mutates a render uniform, stages a diffable JSON patch, or alters authoritative simulation state (`world_hash` and `ModSetIdentity`). Every panel header, inspector field, and Command Palette action carries one of three explicit authority pills:

| Authority Domain | Visual Badge | Allowed Side Effects | Persistence & `world_hash` Impact |
|---|---|---|---|
| **Render / Audio Preview** | `PREVIEW · COSMETIC` | Forced LODs, Split-Viewport Debug Wipe, solar/storm overrides, `LandmarkVolumes`, dynamic wetness preview | Runtime-only; zero impact on `world_hash`, `sub_hashes`, or save files. Restores cleanly on panel close. |
| **Non-Destructive Draft** | `STAGED · DRAFT LAYER` | Uncommitted voxel brush layers, `ecotope_graph.v1` edits, staged `preset-changes.json` or `systems-changes.json` patches | Held in Studio's Edit Layer stack; displays a live diff badge against the saved world/IR hash until explicitly exported or applied. |
| **Simulation Authority** | `AUTHORITY · SIM_DATA` | Seed/preset regeneration, authoritative ground-prop placement (`KitBrowser::Place`), `SimData`/`SimScript` mod activation, `FSV1` save bake | Advances `world_hash`, `ModSetIdentity`, or indexed `luminumbra.snapshot.v2` records through validated host transactions. |

### 1.4 Game-Free Engine Core, Schema-Driven Discovery
Studio compiles and runs cleanly against an **engine-only installation** with zero `luminumbra-game` headers, lore, or private assets (`docs/engine-game-boundary.md`):
- In an engine-only workspace, Studio populates its browsers from synthetic engine fixtures (`atlas-fixture-v1`, generic field channels such as `heat` or `moisture`, and core `physical_materials.json` entries).
- When pointed at a game project root (such as `luminumbra-game` or a third-party SDK consumer), Studio dynamically discovers mounted `ModPackage` manifests, `BiomeTable` rows, `VariationSets`, `items.json` joins, `sfx_main.bank.json` events, and species registries without hardcoding game nouns into Studio C++ code.

### 1.5 Zero Bloat & Dormant-Panel Discipline
Inheriting the discipline established in `docs/developer-console.md`, inactive modes and closed drawers incur **zero per-frame polling, string formatting, uniform reflection, or GPU readback**. Only visible panels subscribe to frame telemetry snapshots or `AsyncReadbackRing` exposure meters. `--no-ui` and automated capture harnesses (`timelapse`, `render-parity`, `ui_smoke_test`) suppress all Studio overlay drawing without rewriting saved `user.developer` layout overlays.

### 1.6 Modular, Extensible & Configurable Next-Gen AAA Craft
Luminumbra Studio is architected from day one as an **open, modular platform** rather than a closed set of hardcoded engine dialogs, combining the structural clarity and tactile polish of next-generation AAA DCC and engine tools (Houdini, Unreal 5, Blender, Figma) with Luminumbra's editorial restraint:
- **Everything is a Module:** Every dockable panel, viewport gizmo, Split-Viewport Wipe channel, node-graph pack, Command Palette provider, and property inspector is a self-contained module registered against a clean extension API. Game repositories (`luminumbra-game`), native SDK consumers (`ClientNative` / `SimNative`), and sandboxed mods (`ClientCosmetic` / `SimData` / `SimScript`) register their own custom tools without modifying a single line of Studio core.
- **Deeply Configurable Workspaces (`luminumbra.studio_workspace.v1`):** Users and teams can save, switch, and version-control named workspace layouts, detach/dock/collapse any panel into edge rails or floating cards, customize mode toolbars and keymaps, and tune UI density (`Compact`, `Standard`, `Large Editorial`).
- **Progressive Disclosure & Visual Calm:** Zero "wall-of-sliders" clutter. Primary creative intent sits top-and-center along strict vertical alignment keylines with scrubbable numeric pills, while deep diagnostic receipts and hash breakdowns expand cleanly on demand.

---

## 2. Visual System & Token Language

Studio extends `data/ui/themes.json` (Schema 1, Theme C default) and `data/ui/game_theme.rcss` into a dual-polarity desktop token system plus a translucent In-Game Overlay profile. All foreground/surface combinations meet WCAG AA contrast (`>= 4.5:1` for body copy and telemetry; `>= 3.0:1` for active rules and graphical affordances), eliminating the `2.03:1` low-contrast traps caught in earlier UI gates (`docs/ui-theme-c.md`).

### 2.1 Color Tokens: Twilight Studio, Daylight Draft & In-Game Overlay

| Semantic Token | Role in Studio & Overlay | **Twilight Studio** (Obsidian Ink Default) | **Daylight Draft** (Warm Editorial Light) | **In-Game Overlay** (Translucent Chrome) |
|---|---|---|---|---|
| `$canvas-abyss` | Viewport frame surround, node-graph backdrop | `#060d0e` | `#e5dccb` | `transparent` (live game world) |
| `$paper` | Primary app background, recessed wells, code gutters | `#091415` (Theme C `$paper`) | `#f4eee1` (warm drafting vellum) | `rgba(9, 20, 21, 0.88)` |
| `$panel` | Docked outliners, inspectors, bottom strip | `#102021` (Theme C `$panel`) | `#ebe3d2` (ruled folio card) | `rgba(16, 32, 33, 0.84)` + `blur(14px)` |
| `$panel-elevated` | Floating palettes, Command Palette, modals, active nodes | `#15292a` | `#faf6ec` | `rgba(21, 41, 42, 0.94)` + `blur(18px)` |
| `$field` | Inputs, buttons, dropdowns, inactive chips | `#1d3132` (Theme C `$field`) | `#ffffff` | `rgba(29, 49, 50, 0.88)` |
| `$hover` | Hovered rows, selected tree items, active scrubbers | `#26433e` (Theme C `$hover`) | `#dcebe5` | `rgba(38, 67, 62, 0.92)` |
| `$ink` | Primary copy, active property values, headings | `#fff3dc` (Theme C `$ink`) | `#122324` (deep cypress ink) | `#fff3dc` (`#ffffff` in High Contrast) |
| `$muted` | Secondary labels, inactive tabs, units (`ms`, `MiB`, `m`) | `#c4cbb8` | `#4f5e59` | `#d0d4c3` |
| `$accent` | Primary actions, active mode indicator, connected edges | `#8af0d1` (Theme C `$accent`) | `#0d7a65` (mineral verdigris) | `#8af0d1` |
| `$highlight` | Top modal hairlines, seals, dirty/staged indicators, focus rings | `#ffda92` (Theme C `$highlight`) | `#9a6210` (burnished brass) | `#ffda92` |
| `$inverse` | Text/icons on filled `$accent` or `$highlight` controls | `#0a2425` (Theme C `$inverse`) | `#fcf8f0` | `#0a2425` |
| `$rule` | `1px` structural panel borders, node outlines, table dividers | `#6f6851` (`48%` structural / `100%` active) | `#c2b79f` | `rgba(111, 104, 81, 0.65)` |
| `$rail` | Slider tracks, splitters, scrollbar thumbs, minimap bounds | `#728d84` (Theme C `$rail`) | `#8a9e96` | `#728d84` |
| `$status-admitted` | Verified SHA-256 pins, passing gates, live `RenderGraph` passes | `#6ee7b7` (fill `#11322a`) | `#0b6e4f` (fill `#d9f2e8`) | `#6ee7b7` |
| `$status-staged` | Uncommitted Edit Layers, `FarBakeDue`, runtime overrides | `#ffda92` (fill `#332914`) | `#8f580a` (fill `#faeccf`) | `#ffda92` |
| `$status-refused` | Admission refusals, `FSV1` errors, cycle/budget violations | `#ff8a7a` (fill `#381716`) | `#b42318` (fill `#fde8e6`) | `#ff8a7a` |
| `$status-authority` | `SimData` / `SimScript` / `world_hash` mutating controls | `#c4b5fd` (fill `#231d3d`) | `#5b21b6` (fill `#ede9fe`) | `#c4b5fd` |

> **Accessibility Parity:** Both themes and the In-Game Overlay honor `user.video.reduced_motion` (disabling all panel slides, pulse indicators, and node-edge flow animations immediately) and `body.contrast` (forcing `$panel-overlay` to 100% opaque `$paper` with pure `#ffffff` / `#000000` high-contrast labels, matching `data/ui/game_theme.rcss`).

### 2.2 Typography System
Studio pairs editorial warmth with instrument-grade legibility across `100%`, `125%`, and `150%` (`large-type`) display scales:
- **Editorial Serif (`Lora`, bundled):** Used for the Studio masthead, active Mode title (`16px–20px`, weight `400`), modal titles, empty-state frontispieces, and italic contextual hints (`12px italic`, echoing `.preview-hint` in `game_theme.rcss`).
- **Workspace UI Sans (`Inter` / platform humanist sans fallback):** Used for dense outliner rows, inspector property names, buttons, tabs, and filter chips (`12px` body, `11px` uppercase `.eyebrow` group headings with `+0.14em` letter-spacing in `$highlight`).
- **Telemetry Monospace (`JetBrains Mono` / `IBM Plex Mono`, `font-variant-numeric: tabular-nums`):** Mandatory for every numeric readout, slider value, 64-bit seed, SHA-256 digest prefix (`c7f79e0a…b34`), signed tile/chunk coordinate (`v2.-4.11.lmr`), `RenderGraph` stage timing (`0.42 ms`), and JSON/Luau code surface so live counters never jitter horizontally.

### 2.3 Spacing, Hairlines & Elevation Scale
- **Spatial Grid:** Strict `4px` base unit (`4px` tight inline gap, `8px` control padding, `12px` section padding, `16px` modal/drawer padding).
- **Control Density:** Standard Studio row height is `26px` (compact desktop posture) vs `36dp–40dp` in full-screen controller-friendly game menus (`game_theme.rcss`), expanding automatically to `34px` when `large-type` (`150%`) is active.
- **Elevation via Hairlines, Not Blur Soup:**
  - **Level 0 (`$canvas-abyss`):** 3D Viewport and Ecotope Node Canvas.
  - **Level 1 (`$panel` + `1px solid $rule`):** Docked left/right/bottom Studio panels.
  - **Level 2 (`$panel-elevated` + `1px solid $rule` + `1px top $highlight`):** Floating tool palettes, selected Ecotope DAG nodes, and In-Game Overlay drawers.
  - **Level 3 (`$panel-elevated` + `1px solid $accent` + `2px top $highlight` + `0 12px 32px rgba(0,0,0,0.55)`):** Command Palette (`Ctrl+K`), Refusal Receipt Inspector, and Destructive Commit Confirmations.

### 2.4 Truth-First Capability & Refusal Badges
Every subsystem header surfaces a compact, clickable status pill that opens its underlying verification receipt:
- **`[ADMITTED · c7f79e0a]`** — Cryptographic pin verified against `parts-library/pins.json` or `EcotopeGraph::irHash()`.
- **`[REFUSED · KitResidency: maxBytes > 1073741824]`** — Names the exact C++ check (`KitResidency::Admit`, `FSV1::SnapshotMismatch`, `ModDependencySolver::Solve`) and preserves the prior valid state.
- **`[BAKE DUE · 3 FSV1 TILES]`** — Derived directly from `FarBakeDue` (`docs/far-authority-overlay.md`) when edited chunk generations exceed `<save>/far/v<tier>.<tx>.<tz>.lmr`.
- **`[PRUNED · 0 READERS]` / `[IDLE · 0 DRAWS]`** — Live `RenderGraphPlan` node badges (`src/luminumbra_client/rendering/RenderGraph.h`).

---

## 3. Hybrid Architecture: Standalone Studio & Shared In-Game Overlay

Luminumbra Studio avoids building two divergent UIs by separating **Studio Panel & Schema Models** from the **Host Shell**. Both the standalone desktop editor and the running game mount the same panel definitions, theme tokens, Command Palette index, and authority guards.

```mermaid
flowchart TD
    subgraph Core["Shared Studio UI & Model Layer (Game-Free Engine Module)"]
        Tokens["Theme C Studio Tokens\n(Twilight / Daylight / Overlay)"]
        Palette["Unified Command Palette (Ctrl+K)\nWidgets · Commands · Assets · Pins"]
        Registry["Studio Panel & Widget Registry\n(Dormant when hidden: 0 ms / 0 allocs)"]
        Layers["Edit Layer & Authority Quarantine\n(Cosmetic Preview vs Staged Draft vs SimData)"]
    end

    subgraph Schemas["Canonical Engine Schemas & Services"]
        WorldSvc["SHIELD SDF · FarOverlay (FSV1)\nTerrainLayers · LandmarkVolumes"]
        EcoSvc["EcotopeGraph <-> ecotope.v1 IR\nOne-Way LowerLuau · EcotopePreview"]
        KitSvc["KitBrowser · AssetKit v1/v2\nMaterialLibrary · physical_materials.v1"]
        RenderSvc["Declarative RenderGraph (28 nodes)\nStaticViewport · KitTurntable"]
        ModSvc["ModDependencySolver · ModTier\nReplay Sub-Hashes · PartAudio"]
    end

    subgraph Hosts["Dual Host Postures"]
        Desktop["Host A: Standalone Desktop Studio\n(luminumbra_studio_app)\nFull 5-Mode Docking Workstation +\nBlender 5.2.5 Pipe Broker + Batch Gates"]
        InGame["Host B: In-Game Dev/Modder Overlay\n(luminumbra_client_app & SDK Hosts)\nTranslucent F1 / Ctrl+K Global Chrome\nDocked over Live Running Gameplay"]
    end

    Schemas --> Core
    Core --> Desktop
    Core --> InGame
```

### 3.1 Host Posture A: Standalone Desktop Studio (`luminumbra_studio_app`)
Designed for deep authoring sessions across dual or ultrawide monitors:
- **Opaque, zero-distraction docking shell** with persistent multi-panel layouts per mode, multi-slot static lookdev viewports (`StaticViewport`), full DAG node canvas, canonical `ecotope.v1` JSON IR and one-way `.luau` lowering split, and batch qualification runners (`terrain_report`, `kit_turntable`, `qualify_exports.py`).
- **Supervised World Worker Viewport (`luminumbra_studio_worker` over `studio_ipc.v1`):** `luminumbra_studio_app` never links `luminumbra_client` or runs an in-process `GameSession`. Instead, live world viewports stream shared-memory frames from a supervised worker process and display a permanent **Worker Connection Pill** (`[● WORKER: CONNECTED]`, `[⟳ WORKER RESTARTING · rev #N held]`, or `[○ WORKER OFFLINE]`). Static kits and materials render zero-copy in-process via `StaticViewport`.

### 3.2 Host Posture B: Shared In-Game Developer/Modder Overlay & Global Program UI
Designed for developers building games on the Luminumbra SDK and modders iterating on kits, ecotopes, shaders, or scripts inside a live game world:
- **Unified Global Program UI:** Replaces ad-hoc developer menus with a cohesive, translucent Theme C top bar (`32px`) and edge-docked drawers (Left, Right, Bottom) or floating cards summoned via **`F1`** (Studio Overlay Hub) or **`Ctrl+K`** (Command Palette).
- **Same Tools, Live Gameplay Context:** Any Studio inspector—such as the **Prop Kit v2 Browser** (`assets.kits`), **Split-Viewport Debug Wipe**, **Physical Material & Wetness Tweaker**, **Ecotope Heatmap Overlay**, **Atmosphere & Time-of-Day Scrubber**, **Region Ledger** (`world.regions`), or **RenderGraph Pass Profiler** (`perf.gpu`)—can be pinned over the live game while keeping the center screen clear for player sightlines (`docs/ui-theme-c.md`).
- **Strict Input & Save Sandboxing (Evolving `docs/developer-console.md`):**
  1. **Zero shipping leakage:** In release play without developer/modder overlay active, overlay cost is strictly zero. Automated capture modes (`--no-ui`, `--scenario`, `--timelapse-frames`) suppress overlay chrome without altering `user.developer` layout files.
  2. **Deterministic input quarantine:** Summoning an interactive overlay drawer or `Ctrl+K` quarantines held gameplay movement/farming/terraforming keys until release, switches cursor ownership cleanly, and resets the initial mouse-look sample upon closing. `Escape` dismisses the topmost Studio modal or drawer before ever triggering gameplay Pause (`U05`). Passive HUD pins (such as the compact `perf.hud` pill or `runtime.time_indicator`) never steal focus.
  3. **Multiplayer & Save Authority Guard:** In a live game save or remote server session, `PREVIEW · COSMETIC` tools operate locally in render/audio space only. `STAGED · DRAFT LAYER` edits write solely to sidecar patch files (`exports/preset-changes.json`, `exports/systems-changes.json`, `*.ecotope_graph.json`) and never taint the player's save slot. `AUTHORITY · SIM_DATA` actions (such as `KitBrowser::Place` or `time scale`) require explicit local-session dev authority; on unprivileged remote connections they render locked with `[REFUSED · REMOTE AUTHORITY]`.

### 3.3 Modular Extension System & `luminumbra.studio_workspace.v1` Configurability

To ensure Studio scales effortlessly across engine R&D, `luminumbra-game`, third-party SDK titles, and community mods without bloating the core binary, Studio's shell hosts a **capability-scoped Module & Configuration System**:

#### Self-Contained Extension Points (Zero Core Edits Required)
Any installed SDK module or admitted mod package can contribute first-class UI surfaces that automatically inherit Theme C tokens, accessibility scaling, dormant-panel lifecycle, and Command Palette indexing:

| Extension Point | Registration Contract | Example Engine Core Modules | Example Game / Modder Extensions (`luminumbra-game` & Third-Party) |
|---|---|---|---|
| **Dockable & Overlay Panels** | `StudioPanelDescriptor` (C++ SDK) or declarative `luminumbra.studio_panel.v1` (JSON/Luau read-only/command bindings) | `world.outliner`, `world.regions`, `assets.kits`, `perf.render_graph` | `game.aether_field_monitor`, `game.creature_brain_inspector`, `mod.farming_yield_tuner` |
| **Schema-Driven Property Inspectors** | Automatic reflection from JSON Schema (`docs/schemas/*.schema.json`) + optional custom property drawers (`unit`, `scrub_step`, `calibration_band`, `authority_tier`) | `physical_materials.v1`, `terrain_layer.v1`, `emission.v1`, `ModManifest` | Custom creature genome editors, custom machine battery/heat component inspectors |
| **Viewport Overlays, Gizmos & Wipe Channels** | `ViewportOverlayModule` & `DebugWipeChannelDescriptor` (declares `RenderGraph` read attachment or CPU gizmo draw list) | `Albedo`, `Normals`, `ORM`, `Finish-Class`, `Overdraw`, `LandmarkVolumes` | `Aether Diffusion Heatmap`, `AI Perception & Herd Halo Gizmos`, `Heat Grid Overlay` |
| **Node-Graph Domain Packs** | Domain-agnostic DAG canvas hosting typed `NodePackDescriptor` schemas + layout sidecars + live IR compiler hooks | `ecotope_graph.v1` (`9` spatial placement nodes -> `ecotope.v1` IR) | Custom procedural recipe graphs, acoustic routing graphs, AI utility scoring graphs |
| **Command Palette & Toolbar Actions** | `StudioActionDescriptor` (ID, category, default chord, authority domain, availability predicate) | `shader.reload`, `kit.capture_turntable`, `far.preview_bake` | `game.spawn_herd_fixture`, `game.unlock_codex_preview`, custom mod QA macros |

> **Security & Determinism Boundary for Extensions:** Extension modules never gain ambient authority. Panels registered by `ClientCosmetic` mods can bind only to read-only presentation telemetry and cosmetic uniform/audio previews; panels mutating authoritative ECS state require `SimData`/`SimScript`/`SimNative` admission and execute exclusively through typed, replay-safe session commands.

#### Deep Workspace Configurability (`luminumbra.studio_workspace.v1`)
Studio adapts to every discipline—from an artist sculpting lookdev on a single laptop screen to a technical architect profiling the 28-node `RenderGraph` across dual 4K monitors:
- **Saveable Workspace Presets:** Instant switching (via top bar pill or `Ctrl+K`) between built-in and user-authored presets (`Default Authoring`, `Viewport Focus / Minimal Rails`, `Dual-Split Graph & Code`, `In-Game Modder HUD`, `QA & Profiling`), stored in clean, diffable `luminumbra.studio_workspace.v1` JSON profiles (both per-user in `user.developer` and shareable per-project under `.luminumbra/workspaces/`).
- **Flexible Docking, Tab Stacks, Collapse Rails & Floating Tear-Offs:** Every panel header provides uniform chrome controls to **Dock** (`Left` / `Right` / `Bottom` split zones), **Tab-Stack** with sibling modules, **Collapse to a `28px` Vertical Icon Rail**, **Float** as a draggable translucent card (essential in **In-Game Overlay** posture), or **Pin as a Passive HUD Pill** (click-through telemetry that never captures mouse focus).
- **Customizable Toolbars, Density & Keymaps:** Users can pin any `StudioActionDescriptor` or console macro to the contextual sub-bar, switch UI density live (`Compact 24px` for maximum data density, `Standard 28px` default, `Editorial 36px` / `150%` large-type), and rebind any Studio shortcut with automatic collision validation against active gameplay controls.
- **Next-Gen AAA Tactile Micro-Ergonomics:**
  - **Scrubbable Value Labels:** Dragging horizontally on any property label or numeric readout smoothly scrubs values (`Shift` for `10x`, `Alt` for `0.1x` micro-stepping) with instant `Right-Click → Reset to Schema Default` and `128`-step per-panel undo (`docs/developer-console.md`).
  - **Clean Progressive Disclosure:** Panels maintain a high signal-to-noise ratio by grouping secondary telemetry behind crisp `1px`-ruled disclosure headers and inline status sparklines, avoiding cluttered ribbons or nested scrollbars.

---

## 4. Persistent Chrome & Workspace Architecture

Across all five modes in Standalone Studio (and in miniature when the In-Game Overlay top bar is summoned), three thin, high-signal chrome strips frame the workspace:

1. **Top Studio Header & Mode Switcher (`40px`):**
   - **Left:** Luminumbra geometric seal + Workspace/Package Target selector (e.g., `engine-core (fixture-only)` vs `luminumbra-game @ devel` + active mod profile badge).
   - **Center:** The **5 Primary Studio Mode Tabs** (`1 World & Terrain`, `2 Ecotope Graph`, `3 Kit & Lookdev`, `4 Atmosphere & Acoustics`, `5 Mods & Qualification`), selectable via `Alt+1` through `Alt+5`.
   - **Right:** Global **Command Palette pill (`Ctrl+K`)**, **Host Posture Toggle** (`Studio Workstation` ↔ `In-Game Overlay Preview`), **Theme Polarity Toggle** (`Twilight` ↔ `Daylight`), and Accessibility quick menu (`100%/125%/150%` scale, High Contrast, Reduced Motion).
2. **Contextual Viewport Sub-Bar (`32px`):**
   - Camera projection pill (`Persp 60°` / `Ortho Reversed-Z [1→0]`), snap & coordinate readout (`XZ: +142.5, -64.0 m · Y: +38.2 m`), **Split-Viewport Debug Wipe control** (`Off` or draggable `Lit | <Channel>`), **Forced LOD selector** (`Auto | 0 | 1 | 2 | 3 | 4`), **Solar Time & Weather quick pill**, and **Active Edit Layer pill**.
3. **Bottom Determinism & Telemetry Strip (`26px`):**
   - Always-visible engine truth bar:
     - `SEED: 424242` · `TICK: 14,820 (30.0 Hz · 1.0x)`
     - `WORLD_HASH: 8f3a91c4…e201` (with hover popover for `sub_hashes`: `regions`, `creatures`, `items`, `pages`)
     - `MOD_SET_ID: 0xcbf29ce484222325`
     - `EDIT STACK: +2 STAGED` · `FSV1 PREVIEW: up to 1,840 bricks in 3 tiles` (from `ComputeFarEditedAffectedSet`)
     - `WORKER: CONNECTED` · `CPU p95: ~4.18 ms · GPU p95: ~10.84 ms / 16.67 ms` · `VOICES: 18/64 (48 kHz)` · `GPU: Native RHI`

---

## 5. The Five Primary Studio Modes

### 5.1 Mode 1 — World & Terrain (`Alt+1`)
Authors and inspects `SHIELD` signed-distance-field terrain, the 16 km volumetric far-LOD ladder, liquid/waterfall surveys, cave traversability, and non-destructive landmark sightline volumes.

- **Left Dock — World, Region & 16 km Far-LOD Outliner:**
  - **Near SDF Chunks & Edits:** Tree of loaded voxel chunks showing mesher revision (`kTerrainMesherRevision`), triangle counts, and dirty edit flags.
  - **Active Region Ledger (`world.regions` integration):** Live paginated table (16 owners/page in signed coordinate order) displaying `Due` schedule markers, last completed foliage tick, water service cursor/debt, field pages, and storm activity (`docs/developer-console.md`).
  - **16 km Volumetric Far Ladder (`FSV1` Tiers 1–5):** Inspects `<save>/far/v<1..5>.<tx>.<tz>.lmr` tiles (`docs/far-authority-overlay.md`). Before saving, invokes pure `ComputeFarEditedAffectedSet` on staged edit footprints to report **`"up to N bricks in M tiles"`** (upper-bound affected brick/tile counts, surfacing cap breaches as explicit refusals rather than `0`, with exact byte sizing available only via an explicit `BakeFarEditedTiles` worker job). Also displays brick classifications (`Present` 391 B `5x5x5` `i16` bricks vs `HomogeneousAir` and `HomogeneousSolid` 16 B tombstones) and Far integration streaming budgets (`6 uploads / 4 MiB per frame / backlog <= 64`).
- **Center — 3D World Viewport & Landmark Volume Gizmos:**
  - Interactive 3D terrain canvas with chunk grid, biome border lines, far-tier ring boundaries, and direct manipulation handles for **`Rendering::LandmarkVolumes`** in world XZ metres (`docs/plans/world-content-layers.md`):
    - `protect_radius(center, radius, ceiling)` — cylindrical sightline cap rejecting tall trees/cover above ceiling height.
    - `protect_cone(axis, half_width_slope)` — directional vista frustum from an observation point to a landmark.
    - `frame(axis, half_width_slope)` — lateral density ramp framing a vista without advancing the scatter RNG stream.
    - `attract(polyline, corridor, per_segment, seed, height)` — seeded trail marker anchors (`1..4,096` candidates) grounded along paths.
- **Right Dock — Terrain, Surface, Liquid & Cave Inspector:**
  - **Preset & Contract Gate (`Schema 9 / Sampling 3`):** Edits staged `TerrainPresetLoader` parameters (`exports/preset-changes.json` JSON Patch) alongside a live 97×97 `terrain_report` scorecard (`<= 50°` slope check, dry `5x5` spawn footprint `> 0.25 m` clearance, `>= 8` biomes, `<= 30%` dominance, `90% / 99% / 30%` mainland/flat-land/island connectivity floors).
  - **4-Slot Terrain Material Join (`luminumbra.terrain_layer.v1`):** Inspects the 36 biome slot bindings across `Stone`, `Soil`, `Grass`, `Sand`, and `Deepslate` (bytes `0..7`), measured texels/m (`+-5%` gate), seam error (`<= 2/255`), and linear luminance calibration against `albedo_calibration_reference.json`.
  - **Liquids & Waterfalls (`liquid_body.v1` & `fall.v1`):** Visualizes connected water components (bed/level in mm, downhill flow vectors) and detected waterfall crests (e.g., Mountains seed `424242` 99 sites, `10.77 m` peak drop, `HashWaterfallSites` digest, `<= 32` active culled sheets/roars).
  - **Cave Collision Overlay (`World::BuildTerrainLayers` & `cave_route.v1`):** Draws the existing multilayer collision geometry built by `World::BuildTerrainLayers` (`luminumbra::body::TerrainLayers`, budgeted up to `8` slabs and `16,384` facets, already consumed by `PhysicsSystem` and `SHIELD_WorldSystem`) and highlights **density-field mismatches** where collision facets diverge from the `SHIELD` SDF, alongside 2.6 m standing-capsule walkability probes (`<= 50°` slope, `>= 0.10 m` headroom).

### 5.2 Mode 2 — Ecotope & Biome Graph (`Alt+2`)
Provides lossless visual DAG authoring for procedural world dressing and authoritative prop placement, backed directly by `Luminumbra::World::EcotopeGraph` and `EcotopePreview` (`src/luminumbra_common/world/EcotopeGraph.h`, `EcotopePreview.h`).

- **Upper/Left Split — Interactive `ecotope_graph.v1` DAG Canvas:**
  - Renders all nine canonical `EcotopeGraphNodeKind` node types with typed, color-coded ports and acyclicity validation:
    1. **`Pool`** — Selects a `VariationSets` part pool and displays its resolved `ModTier` (`SimData` authority vs `ClientCosmetic` scatter, classified independently by the pinned kit!).
    2. **`Density`** — Controls `density` (`0.0–4.0`) and `attempts` per 32 m cell (`64` base candidates/cell).
    3. **`Requires`** — Positive spatial halo constraint targeting either a direct `pool` or named `field` channel within `radiusM` metres.
    4. **`Excludes`** — Repulsion halo constraint (`pool` or `field` + `radiusM`) preventing overlaps or clearing paths.
    5. **`Falloff`** — Distance-weighted probability curve across an influence halo.
    6. **`CultureFilter`** — Filters placement against `EcotopeSample::culture` allowlists.
    7. **`PassOrder`** — Assigns deterministic execution phase (`Authored`, `Infrastructure`, `Trees`, `Vignettes`, `Dependents`, `GroundCover`) and optional `at` `[dx, dz]` offset.
    8. **`FieldWrite`** — Emits named influence channels (`fields`) consumed by downstream passes.
    9. **`RuleOutput`** — Terminal sink binding an `ecotope` ID and canonical rule `index`.
  - **Zero-Drift Layout Sidecar:** Node coordinates (`x`, `y`, `collapsed`) and `EcotopeGraphComment` region boxes live in `EcotopeGraphLayout`. Studio displays a subtle `LAYOUT-ONLY EDIT · IR HASH UNCHANGED` toast whenever a user rearranges nodes or edits comments, proving visually that `compileToIr()` ignores layout state.
- **Upper/Right Split — Live 3D Ecotope Footprint & Density Heatmap Viewport:**
  - Powered by `EcotopePreview` over a configurable `EcotopeWindow` (signed 32 m cells, 2 m `EcotopeSample` grid).
  - Overlays a **Biome & Influence Field Heatmap** on the terrain plus projected `PreviewMarker` ground-contact pins distinguishing **Authority Roots (`SimData` — diamond markers)** from **Cosmetic Scatter (`ClientCosmetic` — circle markers)**.
  - Layer filter bar (`Rule`, `Pass`, `Field`, `Ecotope`) supporting one-click **Isolate (`S`)** and **Mute (`M`)** via `EcotopePreview::isolate()` / `enable()`, plus a deterministic 64-bit **Seed Scrubber**.
  - **Transactional Error Resilience:** If an edit creates a graph cycle, exceeds `maxNodes` (`1,024`) / `maxGraphBytes` (`256 KiB`), or references an unpinned pool, the canvas highlights the invalid wire in `$status-refused` while the 3D viewport retains the last valid footprint (`LAST VALID IR RETAINED`).
- **Bottom/Right Code Dock — Live `ecotope.v1` IR & One-Way `.luau` Lowering Preview:**
  - Dual-tabbed code view reflecting the actual one-way compilation contract:
    1. **Canonical `luminumbra.ecotope.v1` JSON IR** emitted losslessly from the visual DAG by `EcotopeGraph::compileToIr()` (and liftable back into a DAG via `EcotopeGraph::FromEcotopeJson`), complete with its live SHA-256 `irHash()` pill.
    2. **Authoring `.luau` Source (One-Way Lowering):** Displays or edits `.luau` source that lowers one-way to canonical `ecotope.v1` JSON IR via `EcotopeRules::LowerLuau` (IR JSON does *not* decompile back into `.luau`).

### 5.3 Mode 3 — Kit & Material Lookdev (`Alt+3`)
Unifies `KitBrowser` (`src/luminumbra_client/app/KitBrowser.h`), `parts_library.py` admission diagnostics, `luminumbra.matlib.v1` shared material arrays, `data/common/physical_materials.json`, `kit_turntable` lookdev rigs, and the Blender 5.2.5 LTS bridge (`docs/parts-library.md`, `docs/persistent-viewport.md`).

- **Left Dock — Prop Kit v2 & Session Residency Browser:**
  - **Residency Budget Gauges (`KitResidency`):** Three precision horizontal meters showing **Active Bundles (`loaded / 16 kits`)**, **Selected Bundle Size (`<= 512 MiB`)**, and **Total Resident Reservation (`loaded / 1.00 GiB`)**, broken down into exact stored GLB bytes, RGBA8 full-mip fallback texels (`4 B/texel` down to `1x1`), and `matlib` texture array slices (`12 B/texel` across 3 RGBA layers, no cross-kit discount). Refused bundles remain visible in-list with their exact refusal reason without evicting active previews.
  - **Part & Variant Tree:** Browses static v2 props (`<kit_key>:<part_id>`, e.g., `atlas-fixture-v1:fern`), Canopy species (`canopy.v1` trunk/branches/leaves + octahedral impostor), and Living Plant grazing bands (`plant_visual.v1` — `grazed <25%`, `recovering 25–75%`, `healthy >=75%` for `frostberry`, `maize`, `moonpetal`, `oak`, `sungourd`, `wheat`, testing `plant_scale.comp` `<= 0.15 ms` p95 CPU budget).
- **Center — Lookdev Stage, Forced LOD Bar & One-Click Turntable:**
  - **Forced LOD `0–4` Strip:** Toggle `Auto | LOD0 | LOD1 | LOD2 | LOD3 | LOD4` at any camera distance (`KitBrowser::ForceLod`). Displays per-LOD source (`authored` vs `generator_version: 3`), compiled `.lmesh` SHA-256, triangle count (`LOD4 <= 600 tris`; Canopy `<= 12k / 6k / 2k / 2-tri quad`), `max_deviation_m`, `error_ppm`, and projected screen-space error at `1080p / 60° FOV` (`<= 2.0 px` gate).
  - **Inspection Overlays:** Toggle **Bounds & Pivot** (cyan world-space AABB + orange pivot cross), **Finish-Class Colorizer** (`KitBrowser::FinishColor` matching shader-ball legend), **Octahedral Impostor Mask IoU (`>= 0.90`)**, and **7-Frame TAAU LOD Crossfade (`lod-crossfade-all`)** vs native `1:1` unjittered static inspection (`TAAU off`).
  - **Pinned Lighting Rigs & One-Click `kit_turntable` Capture:** Switch stage lighting between **Live World Context**, **Neutral Analytic Studio (`15°` / `45°` dual-softbox)**, **Equinox Dawn Sky LUT**, and **Fixed Night Step-Patch Rig**. Clicking **Capture Contact Sheet** runs the deterministic `4x8` orthographic turntable gate and surfaces `part.json` metrics inline (`coverage >= 2%`, Rec. 709 linear `luminance`, `specular_peak` vs `60°` off-axis ratio, `glass_rendered_delta > 1/255`, zero magenta/inverted-normal pixels).
- **Right Dock — Split-Authority Physical Material & `matlib.v1` Inspector + Blender 5.2.5 Bridge:**
  - **Single-Source Physical Registry (`physical_materials.json`) with Explicit Split Controls:** Selecting any material ID (`alloy`, `bone`, `cloth`, `copper`, `fibre`, `fired_clay`, `glass`, `gourd_shell`, `leather`, `resin`, `rope`, `rusted_steel`, `sand`, `soil`) reads all properties from that single entry while **visually and transactionally splitting fields into two authority cards**:
    - **Card A — Optical & Acoustic Lookdev (`PREVIEW · COSMETIC` — Safe Frame-Barrier Swap):**
      - *Optical & Trim (`matlib.draws.v2`):* `sRGB` baseColor luminance `Y` plotted against `albedo_linear_luminance` `[min, max]`; non-colour Normal + Height (`A`) and ORM (`R=AO, G=Roughness, B=Metallic`); `decal_class`, `translucency`, and optional `luminumbra.emission.v1` (`LuminCrystal` intensity `[0..8]`, pulse `<= 0.5 Hz`).
      - *Dynamic Wetness Simulator:* Interactive `Wetness (0% → 100%)` transient per-draw uniform preview (leaving immutable `MaterialLibrary` texture arrays untouched) showing porous `darkening`, `roughness_delta`, and `PartAudio` wetness gain damping.
      - *3-Band Acoustics & Sound Bank Bindings:* Bar plot of `low (<800 Hz, ref 400 Hz)`, `mid (800–8000 Hz, ref 2500 Hz)`, and `high (>8000 Hz, ref 15000 Hz)` absorption, scattering, and transmission (`AcousticMaterialTable`) alongside `sfx_main.bank.json` `footstep`, `impact`, and `scrape` events.
    - **Card B — Jolt Physics, Fracture & Combustion (`◆ SIM_DATA · TAINTED FORK ONLY` — Tick-Barrier + Checkpoint):**
      - Grouped behind an explicit `◆ Simulation Authority` header (`2 px` left gutter keyline, locked by default in live sessions): `◆ physics.friction`, `◆ physics.restitution`, `◆ physics.density_kg_m3`, `◆ break_energy_j` (`1 kg` reference), and `◆ burn` (`CombustibleComponent` seeds: `flammable`, `fuel_milli`, `moisture_milli`, `burn_ticks @ 30 Hz`, `ignition_radius_m`). Editing these live requires a forked, tainted worker session.
  - **Blender `5.2.5 LTS` Live-Link & Admission Card:** Displays status of the authenticated persistent viewport pipe broker (`docs/persistent-viewport.md`): Blender producer version check (`5.2.5 LTS QUALIFIED` vs `5.2.4 REFUSED`), active session key, upload-reuse counter across transform edits, and one-click `validate_glb.py --profile kit` + `asset_processor --kit --emit-lods` staging.

### 5.4 Mode 4 — Atmosphere, Lighting & Acoustics (`Alt+4`)
Couples outdoor/underground visual lookdev with spatial audio propagation so mood, traversal legibility, and soundscapes are tuned together.

- **Top/Bottom Viewport Timeline — Celestial, Weather & Phenomenon Scrubber:**
  - Continuous `00:00–24:00` Solar/Lunar Equinox scrubber with keyframe bookmarks (`Astronomical Night`, `Dawn 15°`, `High Noon`, `Dusk`, `Lunar Zenith`, `Aurora / Aether Storm`) and Weather state blends (`Clear`, ` Valley Mist`, `Rain Over Falls`, `Thunderstorm`, `Cave Pitch`).
  - Explicitly badged `PREVIEW · COSMETIC` (matching `render.environment` in `docs/developer-console.md`), with an option to export reviewed parameters to environment presets.
- **Right Dock (Tab A) — Sky, Froxel Media & Night-Route Readability Inspector:**
  - **Atmosphere & Volumetrics:** Controls mapped cleanly to `RenderGraph` stages: `skybox` half-res cloud composite & LUT parameters, `god_rays` pre-foliage snapshot shaft decay, `froxel_inject` / `froxel_integrate` media density, anisotropy, and `shadow.tint_array` colored glass shafts, `aerial` perspective in-scatter distance, and `luminance_meter` auto-exposure adaptation bounds.
  - **Night & Cave Route Legibility Gate (`docs/plans/world-content-layers.md`):** Overlay mode projecting step and ground sample patches along active traversal routes and computing live post-tonemap relative luminance contrast `(Y_brighter + 0.05) / (Y_darker + 0.05)`. Flags any frame failing `>= 1.5x` across `>= 95%` of edge pairs or exceeding `1%` clipped route pixels, and audits the `<= 8` nearby unshadowed landmark crystal lights (`radius <= 6 m`, `<= 0.25 ms` GPU).
- **Right Dock (Tab B) — Spatial Acoustics, Reverb & Voice Budget Visualizer:**
  - **3D Acoustic Probe Overlay:** Renders active logical sound sites (`<= 1,024`) and the `<= 64` active binaural/stereo mix voices as color-coded 3D spheres in the viewport:
    - **Priority Tier 1 (Teal/Amber):** Contacts, footsteps, warnings, and discrete events (showing footstep ducking on nearby crystal hums).
    - **Priority Tier 2 (Muted Sage):** Ambient biome rustles, stream wet-to-dry bank loops (`<= 14 m`), and culled waterfall roars (`<= 32` crests), showing tie-breaking by lowest stable site ID and seamless cursor continuity across LOD transitions.
  - **3-Band Room & Biome Reverb Proxy Visualizer:** Plots the delay-based **Reverb Proxy** parameters (`MiniaudioManager`) and `AcousticMaterialTable` 3-band (`400 Hz / 2.5 kHz / 15 kHz`) absorption/transmission response comparing enclosed cave reverb proxy vs open biome response (explicitly labeled as a *Reverb Proxy*, never claiming measured RT60 or convolution impulse responses), alongside callback health (`48 kHz · 480 frames · p99 <= 5.0 ms · 0 callback allocs · 0 underruns`).

### 5.5 Mode 5 — Mods, Scripts & Qualification (`Alt+5`)
Serves modders, technical scripters, and engine release engineers validating packages, deterministic replays, and frame budgets.

- **Left Dock — Mod Package Manifests, Dependency DAG & `ModTier` Solver:**
  - Driven by `ModManifest` and `ModDependencySolver::Solve` (`src/luminumbra_common/mods/ModManifest.h`, `ModDependencySolver.h`).
  - Lists discovered packages (`<= 1,024` mods, manifest `<= 64 KiB`) in solved deterministic load order, displaying SemVer 2.0 dependency constraints, optional load hints (`load_after` / `load_before`), bidirectional `incompatible_with` conflicts, verified 32-byte resolved **Content SHA-256** (never raw `mod.json` text or file path!), and the resulting 64-bit **`ModSetIdentity`**.
  - Color-codes every package by its **5-tier `ModTier` badge** and `ResidencyClass`:
    - `ClientCosmetic` (e.g., `acoustic_profile.v1`, `ambient_layer.v1`, `weather_loop_set.v1`, `thunder_profile.v1`, `audio_bank_manifest.v1` — guaranteed zero `world_hash` authority impact)
    - `SimData` (ecotope authority rules, items, species data)
    - `SimScript` (deterministic Luau gameplay/component scripts)
    - `SimNative` / `ClientNative` (installed SDK native modules)
- **Center Upper — Declarative `RenderGraph` Pass & VRAM Profiler (`28` Declared Nodes):**
  - Reads and visualizes all **`28` declared nodes** directly from `BuildLuminumbraFrameGraph()` (`src/luminumbra_client/rendering/RenderGraph.h`) as an interactive horizontal dependency DAG and GPU/CPU flame bar:
    - Shows exact resource edges (`gbuffer.position`, `gbuffer.normal_material`, `gbuffer.albedo`, `gbuffer.metallic_ao`, `gbuffer.authored_surface`, `gbuffer.depth`, `shadow.depth_array`, `shadow.tint_array`, `lighting.opaque_color`, `oit.accum`/`reveal`, `froxel.scatter`/`integrated`, `exposure.meter`, `swapchain.color`) and highlights pinned `latest_writer_reads` edges (such as `god_rays` reading `lighting.opaque_color`).
    - Live per-frame `RenderGraphPlan` state coloring: **LIVE** (`$status-admitted`), **IDLE** (`$muted` — e.g., `water` or `glass_oit_accum` with empty draw lists, plus `debug_view` when `debug_view_active == false` since `debug_view` is a declared root and is **idle when off, never pruned**), and **PRUNED** (`$status-staged` dashed — non-root nodes skipped because no downstream consumer or external capture demands their output).
    - Tracks p95/p99 frame ceilings (`<= 16.67 ms` p95 / `<= 20.0 ms` p99, `<= 2%` paired A/B regression gate), per-pass ceilings (foliage cover `<= 0.6 ms` across `<= 32` draws; `16,000`-tree stand `<= 24` draws / `<= 60M` tris; particles `<= 65,536` pool / `<= 256` emitters / `<= 0.5 ms` GPU), and resident VRAM budgets.
- **Center Lower — Luau Script Editor, Typed Command Console & Deterministic Replay Scrubber:**
  - **Luau & Console Split:** Left tab provides a Luau script inspector with explicit `Authoritative Tick` vs `Presentation` API boundary linting and `.luau` → `ecotope.v1` lowering check; right tab hosts the bounded developer command console (`4 KiB` command buffer, `128`-submission draft-preserving history, `2,048`-record / `512 KiB` log ring with truncation/eviction counters).
  - **Deterministic Replay Scrubber:** Scrub or step (`LeftBracket` slower, `RightBracket` faster, `Backslash` `1.0x`, range `0–16x`) through recorded fixed-tick sessions while comparing live `world_hash` and `sub_hashes` (`regions`, `creatures`, `items`, `pages`) against a reference run—proving bit-identical simulation parity across cosmetic visual toggles and null-audio runs.
- **Right Dock — `luminumbra.content_evidence.v1` Qualification Matrix:**
  - Automated gate checklist displaying retained pass/refusal receipts across Terrain Contract (`9` presets × `3` seeds), Kit Admission & Turntables, Foliage & Canopy Budgets, Night Route Contrast, PartAudio (`65`-voice overload & `0` allocs), and Save/Replay Compatibility—separating machine detector verdicts from `visual_approved` human sign-off (`docs/static-preview.md`).

---

## 6. Signature Ergonomic Features

### 6.1 Unified Command Palette (`Ctrl+K`)
Available identically in **Standalone Studio** and the **In-Game Dev/Modder Overlay**:
- Single keystroke fuzzy search across **Studio Modes**, **Overlay Drawers** (`widget toggle assets.kits`, `perf.gpu`, `world.regions`), **Console Commands** (`shader reload all`, `render lod-crossfade-all true`), **Pinned Kits & Parts** (`atlas-fixture-v1:fern`), **Physical Materials** (`fired_clay`, `rusted_steel`), **Ecotope Nodes**, and **Qualification Gates**.
- Every row displays its **Category Eyebrow**, **Resolved Keychord** (highlighting conflicts if unbound by gameplay priority), **Authority Pill** (`COSMETIC` / `STAGED` / `SIM_DATA`), and any **Unavailable-Service Reason** inline before execution.

### 6.2 Split-Viewport Debug Wipe (`Alt+W`)
Replaces blind full-screen `F6` cycling with a **draggable split-screen comparison curtain** across the live 3D viewport (implemented via a scissor around `RenderPipeline::execute_stage_debug_view` over `final_blit`—reporting `debug_view` as **`IDLE` when off, never pruned**—while **Agent A/B** clips two retained `BorrowedImage` textures in `ImDrawList` with no render-graph hook):
- **Left Pane:** Full production lit frame (`final_blit` with sky, water, WBOIT glass, god rays, froxel aerial perspective, and particles).
- **Right Pane (user-selectable):**
  - *Existing `DebugViewPass` G-buffer & replay modes (out of 37 existing modes; note wireframe/overdraw/surface modes attach geometry replay before lighting, and `DebugViewPass::controls()` is process-wide):* **Albedo**, **World Normals**, **Roughness / Metallic / AO**, **Wireframe**, **Overdraw Heatmap**.
  - *Proposed Studio Pass Extensions (requires new channel contracts beyond the 37 existing `DebugViewPass` modes):* **Finish-Class & Physical Material ID**, **Ecotope Density & Influence Fields**, and **Motion Vectors & 7-Frame TAAU Crossfade Mask**.
- The divider handle can be dragged freely from `0%` to `100%` or toggled with momentary blink (`Hold |`), with a live pixel-probe tooltip under the cursor.

### 6.3 Non-Destructive Edit Layer Stack vs Saved `world_hash` Diff Badge
Inspired by Luminumbra's staged export workflow (`exports/preset-changes.json`, `exports/systems-changes.json`) and `FSV1` transactional saves:
- A compact popover accessible from the top sub-bar and bottom determinism strip lists active authoring layers from bottom to top:
  1. `Base World / Seed 424242 (Schema 9 · Locked)`
  2. `Solved Mod Stack (ModSetIdentity 0x8422…2325)`
  3. `Staged Authoring Drafts` (e.g., `Ecotope DAG Draft: +2 nodes`, `Terrain Preset Patch: 3 params`, `Voxel Sculpt Layer A: 14 chunks`)
  4. `Session Cosmetic Overrides` (`Forced LOD2`, `Dawn 06:15 Preview`, `LandmarkVolumes Vista Cone`)
- Each layer can be muted, soloed, inspected as a canonical JSON diff, exported to a sidecar patch file, or discarded. The bottom badge explicitly distinguishes **`WORLD_HASH UNCHANGED (COSMETIC ONLY)`** from **`STAGED SIM DIFF (+14 CHUNKS · 3 FSV1 TILES DUE ON COMMIT)`**.

### 6.4 Keyboard-First Navigation & Schema-Tolerant Docking Presets
- **Fast Chords:** `Ctrl+K` Command Palette · `F1` Toggle In-Game Studio Overlay · `Alt+1..5` Switch Studio Mode · `P` / `Alt+Right-Click` Drop 3D Spatial Agent Pin · `Alt+A` Toggle Live Agent Rail · `Tab` Collapse/Restore Side Docks · `Alt+W` Toggle Split-Viewport Wipe · `F6` Cycle Wipe Channel · `F9` Wireframe · `0–4` (with `Alt`) Force LOD · `LeftBracket` / `RightBracket` / `Backslash` Simulation Time Scale · `Space` Pause/Resume Tick · `F` Frame Selected Site/Part/Chunk.
- **Resilient JSON Layout Store:** Persists per-mode panel dock edges, split ratios, and floating coordinates in an extension of `user.developer.layouts` (JSON schema with overflow/malformed-record isolation, zero ImGui `.ini` files, forward-compatible unknown widget IDs).

---

## 7. Live Hot-Reload & Agentic Play-and-Build UX

Luminumbra Studio collapses the traditional "quit game -> edit code/asset -> rebuild -> relaunch -> walk back to test site" loop into **continuous live co-creation**. Developers, technical artists, modders, and **AI agents** modify the world, visuals, UI, materials, and gameplay rules *while actively traversing the running simulation*, without sacrificing Luminumbra's determinism or save integrity.

### 7.1 Live Hot-Reload Engine Strip (7 Domains, Transaction Pipeline & Honest Contracts)

Docked as a slim status ribbon, the **Live Hot-Reload Engine Strip** drives every human or agent live edit through one unified transaction pipeline: `stage -> validate -> prepare -> barrier -> swap -> verify -> acknowledge`, with a monotonically increasing `live_rev` (rolling back `43 -> 42` publishes `live_rev 44` with `42`'s content). All latency figures below are **design targets to verify (`target < 150 ms` from commit receipt to ack for a *prepared* generation)**, never unmeasured claims:

| Hot-Reload Domain | Current Engine Baseline & Required New Contract | Barrier & Target Swap Budget | Failure & Rollback (`kept_previous` / `rolled_back`) |
|---|---|---|---|
| **1. Shaders** | `Shader::Reload()` currently compiles on the GL thread and emits an `attempted / reloaded / kept / rejected` reload report (programs != graph nodes). *New contract needed:* retain prior good program handles and stagger/share-context compile; shared header edits may exceed `target < 150 ms`. | Frame barrier (`target < 40 ms` single-pass swap) | Reports `kept_previous` with exact `attempted / reloaded / kept / rejected` counts on compile/link error. |
| **2. UI & Theme Chrome** | `UIHotReload` currently polls at `1,000 ms` and calls `ReloadActiveDocument()`. *New contract needed:* direct push trigger bypassing poll delay, lint gate, and explicit focus/scroll restoration. | Frame barrier (`target < 25 ms` pushed swap) | Retains previous document (`kept_previous`) on parse/lint failure. |
| **3. Luau Scripts** | General `LuaState` has no instruction/memory budget yet; **initial live scope is restricted to `ecotope` `.luau` authoring VMs and command-proposing `PropMods` hooks** (with dev-session digest approval). *New contract needed* before promising live table preservation. | Tick barrier (`target < 34 ms` wait + swap) | Swaps back to previous bytecode + restores worker `SessionCheckpoint` in a **Tainted Fork**. |
| **4. `ecotope.v1` IR** | Strict parser + `EcotopePreview` retains last valid graph. Worker preview traverses `8` steps of `512` candidates (`4,096` candidates for an `8x8` window). | Worker preview or forked tick barrier | Refusal keeps last valid preview (`kept_previous`); forked sim rollback restores `SessionCheckpoint`. |
| **5. Physical Materials** | `PhysicalMaterialRegistry` is currently immutable. *New contract needed:* split optical/acoustic cosmetic fields (frame swap) from `◆` friction/break/burn simulation fields (forked tick swap). | Frame (cosmetic) or Tick (physics fork) | Cosmetic swaps previous generation; physics fields restore `SessionCheckpoint` in a **Tainted Fork**. |
| **6. Prop Kit `.glb` Assets** | Background `asset_processor --kit --emit-lods` compile runs asynchronously with its own progress bar (compile time is *not* bounded to 250 ms); **only the final immutable generation handle swap targets sub-frame (`target < 6 ms`)**. | Frame barrier (handle swap after async prep) | Residency cap breach or `--profile kit` validation failure reports `kept_previous`. |
| **7. C-ABI Native Plugins** | ABI 1.0 exports `query / init / shutdown` only (no state save/restore) and native code is **trusted, unsandboxed code running strictly in the supervised worker**. *New ABI contract needed* for state handoff; until then, reload restarts the plugin and restores the worker checkpoint. | Quiesced tick barrier in worker (`target < 150 ms` swap) | Worker crash/fault triggers `[⟳ WORKER RESTARTING]` supervision and restores prior `SessionCheckpoint`. |

### 7.2 Live Agent Rail, Spatial Leases & Streaming Patch Cards

Available in both **Standalone Studio** and the **In-Game Dev/Modder Overlay (`Alt+A`)**, the **Live Agent Rail** makes multi-agent coding a transparent, controllable spatial experience rather than an opaque background terminal:

- **Live Agent Presence & Semantic Leases:** Displays every active agent connected via Banso's `lum-studio.v1` bridge, using typed semantic leases (`chunk:(x,z)`, `ecotope:<id>`, `asset:<kit/part>`, `shader:<pass>`, `ui:<rml_doc>`, `script:<luau_module>`, `plugin:<c_abi_name>`) and live activity state (`Inspecting Pin`, `Tier-1 5070 Ti VLM Critique`, `Patch Staged @ live_rev #43`).
  - **In-Viewport Lease Boundaries:** When an agent holds a spatial lease such as `chunk:(-1,+1)` or `ecotope:highland_glade`, Studio projects a subtle, labeled `$accent` dashed perimeter on the terrain so players and sibling agents see active construction zones in real time.
- **Two-Tier Execution (`banso live` Hot-Apply Lane -> Durable `TaskGraph v3` Promotion Lane) & Streaming Patch Cards:** Live edits arrive on Banso's ephemeral Hot-Apply Lane (`refs/banso/live/<session>/<seq>`, **`target < 150 ms` ready-generation commit-to-ack**, monotonic `live_rev`, multi-sample auto-rollback on compile error, non-finite pixels, hash breach, or sustained frame-ms/VRAM spike). Promotion replays accepted patches from a clean worktree and rebuilds rather than committing the live overlay directly.
- **Required Live Operational State Badges (Drawn Explicitly in Chrome & Agent Rail):**
  - **`[⟳ APPLYING · rev #44]`** — Patch validated and prepared; waiting on next frame or `30 Hz` tick barrier.
  - **`[↺ KEPT PREVIOUS · rev #43]`** — Validation, shader compile, or Tier-0 check rejected candidate; active generation remained untouched.
  - **`[⊘ TAINTED FORK · SAVE / NET / REPLAY / QUAL LOCKED]`** — Mandatory permanent badge whenever a simulation-affecting live edit (`SimData`, `PropMods` hook, physics material, plugin) runs in a forked worker session; blocks overwriting source saves, joining remote servers, or emitting qualification evidence.
  - **`[🔒 LEASE HELD · <agent> (<lease>)]`** — Shown on inspector controls/chunks currently leased by another agent (e.g., `Carbon · ecotope:highland_glade`), preventing concurrent edit races while allowing operator pause/revocation.
  - **`[⟳ WORKER RESTARTING]`** — Supervised `luminumbra_studio_worker` crashed or is adopting a restored `SessionCheckpoint`; viewport holds last good `BorrowedImage` stamped `[STALE]` until `studio_ipc.v1` reconnects.
  - **`[○ BRIDGE OFFLINE]`** — Outbound loopback client connection to `:9617` is disconnected or disabled (default off; absent in shipping builds); staged pre-disconnect patches are discarded.
  - **`[— NO LOCAL MODEL · TIER-1 SKIPPED]`** — Local RTX 5070 Ti VLM is absent or yielded due to GPU VRAM reservation (e.g., `< 12 GB` cards with a live world open); patch waits cleanly for human operator review.
- **Five Tactile Patch Controls:**
  1. **`[Preview Ghost]` (`studio.patch.stage`)** — Renders proposed cosmetic/placement changes as a shadow overlay before commit.
  2. **`[Ghost A/B Wipe]`** — Clips retained `"before"` and `"after"` `BorrowedImage` frames from the same camera/tick via `ImDrawList` (zero render-graph changes).
  3. **`[Accept to Layer]` (`studio.patch.commit`)** — Commits `live_rev` (human-only; models can never auto-accept).
  4. **`[Rollback]` (`studio.patch.rollback`)** — Publishes `live_rev + 1` restoring prior generation or `SessionCheckpoint`.
  5. **`[Promote -> PR]`** — Hold-to-confirm replay of accepted patch range onto a clean worktree in Banso's Verification Queue (`TaskGraph v3`).

### 7.3 Spatial Pinning ("Click World -> Direct Agent")

Typing prose descriptions of 3D bugs or art-direction notes wastes time and loses precision. Studio introduces **Spatial Pinning (`P` tool or `Alt+Right-Click` anywhere in the live 3D world)**:

1. **Drop Pin in Play or Studio:** Clicking a waterfall lip, a dark cave step, an awkward tree cluster, or a UI element plants a numbered luminous editorial pin (`#PIN-04`) directly in world space.
2. **Automatic `luminumbra.spatial_pin.v1` Context Packet:** Studio automatically attaches an exact, zero-guesswork engine telemetry bundle to the inline prompt card:
   - World coordinates (`XZ`, `Y` metres), signed chunk ID, active `Region` owner, and `FSV1` far-tile key (`far/v2.-1.1.lmr`).
   - Resolved `BiomeTable` row, 2 m `EcotopeSample` weights, hit entity / `<kit_key>:<part_id>` (`salvage-v1:lantern_beacon @ LOD1`), and `physical_materials.json` surface ID (`copper`, live wetness `0.25`).
   - Exact reversed-Z view/projection matrices, solar time/weather state, active `RenderGraph` pass costs, and a paired `color.rgba8` + `depth.f32le` viewport capture.
3. **In-World Prompting:** The developer or player types (or speaks via hardware hotkey) an intent right on the floating pin card—*"Thin canopy density around this waterfall crest so dawn god-rays hit the pool, and keep foliage pass <= 0.55 ms"*—and keeps playing while the assigned live agent executes and streams back an `[A/B Wipe]` hot-patch at that exact coordinate.

### 7.4 Deterministic `SessionCheckpoint` & Tainted-Fork Safety

Live AI coding must never corrupt a world save or silently break simulation determinism. Because no rollback API exists in `GameSession` today, Studio builds **`SessionCheckpoint`** (`LS-12`) in two disciplined stages (full scratch snapshot + `PrepareWorldState`/`AdoptPreparedWorld` hash-verified restore first; immutable changed-page copy-on-write optimization second, with **`target < 5 ms` tick-boundary pause as an explicit performance goal, not a current baseline**):
- **Tick-Boundary All-or-Nothing Capture:** Checkpoints capture strictly at `IsSimulationTickBoundary()` (`8`-checkpoint ring, `1 GiB` cap, oldest evicted first; refusing cleanly and naming any uncapturable state owner). Cosmetic edits need no checkpoint—they swap back to a retained immutable generation.
- **Tainted-Fork Isolation:** Restores instantiate a fresh worker session, verify `CaptureAuthorityHashes` (including after replayed ticks), and switch atomically—never patching a live session in place. Any simulation-mutating live session is permanently marked **`[⊘ TAINTED FORK]`** and barred from overwriting durable saves, joining remote peers, or producing replay/qualification receipts.

---

## 8. AI-Native Future Workflows & Banso Ecosystem Synergy

Pairing **Luminumbra Studio** with **Banso** transforms the engine into an AI-native creative laboratory where deterministic C++20 verification gates act as guardrails for autonomous and human-guided iteration.

```mermaid
flowchart LR
    Player["Creator / Player in Live World\nDrops Spatial Pin (studio.pin.created)\n+ Stream Deck MK.2 Control"]
    Bridge["Typed lum-studio.v1 Bridge (:9617)\nEventSchemaRegistry + /api/v2/taps\n+ banso-artifacts CAS"]
    LiveLane["Ephemeral banso live (/api/v2/live/*)\n<150 ms Shadow Overlay · live_rev\nSemantic Leases (chunk/ecotope/shader)"]
    Critique["3-Tier Visual & Engine Critique\nT0 ~50ms Engine Gates -> T1 ~500ms\nLocal 5070 Ti VLM -> T2 Opus/Carbon"]
    Promote["1-Click Promote -> PR\nDurable VQ (TaskGraph v3)\n+ content_evidence.v1"]

    Player --> Bridge --> LiveLane --> Critique
    Critique -- "Auto-Rollback / Iterate" --> LiveLane
    Critique -- "studio.patch.stage (Ghost A/B)" --> Player
    Player -- "Promote -> PR" --> Promote
```

### 8.1 Three-Tier Closed-Loop Visual, Acoustic & Budget Critique
Because Luminumbra enforces machine-checkable art and performance contracts, Banso and Studio evaluate live agent patches through a **3-Tier Critique Escalation Ladder** (where higher tiers never override lower tiers, and **no model can ever auto-accept a patch**):
- **Tier 0 (`target ~50 ms` Deterministic Engine Invariants — Can Block & Auto-Rollback):** In-engine checks for shader link health, non-finite/black pixels, missing assets, `albedo_linear_luminance` bands, `(Y_hi + 0.05)/(Y_lo + 0.05) >= 1.5` night-route contrast, authority hash rules, and sustained frame/VRAM ceilings.
- **Tier 1 (`target ~500 ms` Local RTX 5070 Ti VLM — Can Hold or Annotate):** On-workstation vision check comparing `"before"` vs `"after"` frames when free GPU VRAM permits; if VRAM is reserved by the world or no local model is installed (`[— NO LOCAL MODEL]`), the patch simply waits for a person.
- **Tier 2 (`seconds+`, Opus 5.6 / Carbon — Advisory Only, Requires Explicit Consent):** Off-machine A/B art-direction and architectural critique, gated behind operator opt-in consent (treating any text rendered inside frames strictly as untrusted image content, never model instructions).

### 8.2 Multi-Agent Semantic Leasing While Playing
A creator exploring a world in **In-Game Overlay** mode can direct a coordinated Banso swarm concurrently without merge collisions via typed semantic leases:
- **`shader:froxel_inject`** — Tunes volumetric scattering and dawn LUT warmth (`ClientCosmetic` lease).
- **`ecotope:highland_glade` + `chunk:(-2..0,+1..+2)`** — Rebuilds river-bank `moonpetal` and `oak_canopy` rules over leased chunks.
- **`asset:salvage-v1/lantern_beacon`** — Blender 5.2.5 agent exports validated LODs, runs `asset_processor --kit --emit-lods`, and hot-swaps the `.lmesh` chain.
- **`script:wildlife_grazing` / `plugin:aether_solver`** — Sandboxed `SimScript` or C-ABI `SimNative` fork guarded by pre-patch deterministic checkpoints.

### 8.3 Intent-Driven Procedural & Acoustic Co-Authoring
Instead of manually wiring dozens of parameters across separate tools, creators express spatial and sensory intent directly in the viewport: sketching a trail polyline and vista cone (`LandmarkVolumes`) and prompting an agent to synthesize the matching `ecotope_graph.v1` node graph, validate `2.6 m` capsule traversal clearance, and balance 3-band (`400 / 2500 / 15000 Hz`) cave-to-valley acoustic transitions in a single reviewable `live_rev` overlay.

### 8.4 Typed `lum-studio.v1` Bridge (`:9617`) & Stream Deck MK.2 "Studio Live" Surface
- **Typed `lum-studio.v1` Outbound Client Protocol (`:9617`) & Async Texture Frame Tap:** Studio is strictly the **outbound loopback client** to `:9617` (off by default, absent from shipping game builds; the engine never opens a listening socket, and short-lived scoped tokens remain in memory only). Streaming captures use an **asynchronous PBO texture readback path** (`texture -> new AsyncReadbackRing::copy_texture pixel buffer -> zero-timeout fence poll -> worker encode & SHA-256 -> banso-artifacts CAS`, latest-finished-frame-wins, **not zero-copy**), while deliberate Spatial Pins invoke synchronous `DiagnosticReadback` channel bundles:
  - **Studio -> Banso Events:** `studio.hello`, `studio.pin.created`, `studio.frame.captured`, `studio.telemetry.sample`, `studio.reload.ack`, `studio.operator.decision`.
  - **Banso -> Studio Commands:** `studio.patch.stage` (ghost preview), `studio.patch.commit`, `studio.patch.rollback`, `studio.camera.bookmark`, `studio.overlay.toast`.
  - **Code Graph Fusion (`banso_*`):** Refusal badges and `RenderGraph` stage spikes link directly to `banso_graph_symbol` and `banso_graph_callers` so runtime anomalies jump straight to owning C++20 symbols.
- **Elgato Stream Deck MK.2 — Dedicated `"Studio Live"` Hardware Page:** Developers playing full-screen can drive the entire `banso live` loop tactilely without opening menus via eight primary LCD action keys plus live telemetry keys:
  - **Core Action Keys:** `PIN TARGET` · `GHOST A/B` · `ACCEPT` · `ROLLBACK` · `CRITIQUE` (triggers Tier 0->1->2 check) · `PAUSE AGENTS` · `PROMOTE -> PR` (`TaskGraph v3` VQ) · `CYCLE AGENT`
  - **Live Status Keys:** `[live_rev #43 · 7/7 Hot-Reload]` · `[GPU p95 Sparkline]` · `[WORLD_HASH Clean/Forked]` · `[Cycle Dawn/Noon/Night]` · `[Force LOD0 / Auto]` · `[Toggle In-Game Overlay]`

---

## 9. Open Design Questions for Claude Opus 5.6 Pair-Programming (Round 2 — Resolved in Synthesis)

To validate this UX and visual specification against the C++20 engine and RHI blueprint in `docs/design/studio/studio-architecture-rd.md` and `docs/design/studio/studio-rd-synthesis.md`, we posed eleven concrete engineering questions for Round 2:

1. **Shared Widget Backend (`RmlUi` + `ImGui` Consolidation vs Custom Studio Retained Layer):**
   `game_theme.rcss` drives shipping menus in `RmlUi` while `developer-console.md` skins `ImGui` with Theme C and Lora (`developer_console_imgui_test` runs headless without GL). For the **Hybrid Standalone Studio + In-Game Overlay**, should `Studio` standardize on an enhanced `ImGui` docking + custom node-canvas renderer sharing `themes.json` tokens, or host `RmlUi` documents for Studio chrome/palettes around native C++ viewport/canvas surfaces? How do we keep `InstalledSdkSession` and headless registry tests free of heavy UI dependencies?
2. **Scissored `debug_view` Hook for the Split-Viewport Debug Wipe:**
   In `BuildLuminumbraFrameGraph()`, `debug_view` is a declared root after `final_blit` (never pruned; reported `idle` when `debug_view_active == false`). To support the interactive **Split-Viewport Debug Wipe**, can `execute_stage_debug_view` apply a scissor around `m_debug_view_pass->execute` over `final_blit`, while `Agent A/B` clips two retained `BorrowedImage` textures in `ImDrawList`?
3. **`StaticRenderer` GLFW Ownership vs Multi-Viewport Desktop Studio:**
   `docs/static-preview.md` notes that `StaticRenderer` currently assumes exclusive process-wide GLFW initialization/termination on a single thread. Should we split out a borrowed-context `StaticViewport` for in-process zero-copy kit/material views while running live worlds in a supervised `luminumbra_studio_worker` process over `studio_ipc.v1`?
4. **Incremental `EcotopePreview` Worker Job & Rejection Reasons (`8` Steps × `512` Candidates):**
   `EcotopePreview::applyGraphs()` compiles via `EcotopeGraph::compileToIr()` and short-circuits when canonical IR bytes are unchanged. Over an `8x8` cell window (`4,096` candidates = `8` steps of `EcotopePlacement::candidatesPerStep == 512`), can preview evaluation run as a latest-wins worker job targeting `< 16 ms`, with a new optional observer recording per-rule rejection reasons?
5. **Pre-Save `FSV1` Far-Overlay Affected Brick/Tile Preview in Mode 1:**
   Can Studio invoke pure `ComputeFarEditedAffectedSet` (`docs/far-authority-overlay.md`) on staged edit footprints before saving to report `"up to N bricks in M tiles"` (with explicit refusals on limit breach, reserving exact byte counts for an optional `BakeFarEditedTiles` worker job)?
6. **Live `physical_materials.json` & Wetness Lookdev Without Breaking Immutable `MaterialLibrary` Uploads:**
   `MaterialLibrary::Load` uploads resident `GL_SRGB8_ALPHA8` and `GL_RGBA8` texture arrays once per pinned digest. Can Mode 3 drive a transient `PREVIEW · COSMETIC` per-draw uniform block for wetness/optical sliders without mutating immutable `MaterialLibrary` generations, while gating `◆` physics/break/burn edits to forked worker sessions?
7. **Existing `World::BuildTerrainLayers` Cave Collision Overlay:**
   Since `World::BuildTerrainLayers` already constructs `luminumbra::body::TerrainLayers` (`8` slabs / `16,384` facets) for `PhysicsSystem` and `SHIELD_WorldSystem` (superseding the older single-heightfield note in `docs/plans/world-content-layers.md`), how should Mode 1 overlay those collision facets and flag SDF density mismatches?
8. **Network & Replay Authority Handshake for the In-Game Modder Overlay:**
   When a developer or modder opens the **In-Game Studio Overlay** while connected to a remote server or scrubbing a replay, how does the host grant a typed cosmetic-only capability set so `AUTHORITY · SIM_DATA` mutations lock cleanly?
9. **Plugin / Mod Extension ABI & Declarative Panel Schema (`ModuleRegistry` + `studio_panel.v1`):**
   Should Studio reuse `core/ModuleRegistry.h` for lifecycle and pair a C-ABI `include/luminumbra/abi/studio_panel.h` table (never passing raw ImGui/GL pointers) for trusted worker-hosted native modules with a declarative `luminumbra.studio_panel.v1` JSON schema for non-native mods?
10. **Tick-Barrier `SessionCheckpoint` (`target < 5 ms` COW Goal) for Forked Live Patches:**
    Using `GameSession::IsSimulationTickBoundary()` and `CaptureAuthorityHashes`, how should Studio stage a verified full-snapshot restore first and an immutable dirty-page copy-on-write `SessionCheckpoint` (`target < 5 ms` pause) second for forked `SimData` / `PropMods` / plugin reloads?
11. **Outbound `lum-studio.v1` Client (`:9617`) & Async PBO Texture Frame Tap:**
    How should Studio extend `AsyncReadbackRing` with a `copy_texture` PBO path (async readback, not zero-copy) to feed `banso-artifacts` CAS over an outbound-only `:9617` loopback connection without stalling the render or `30 Hz` simulation threads?

---

## 10. Round 2 Alignment & Definitive UX Decisions (Resolving `studio-architecture-rd.md` Questions)

Following alignment with the C++20 technical architecture in `docs/design/studio/studio-architecture-rd.md` (**Stack A: unified Dear ImGui Docking core in `src/luminumbra_studio/`**, `imgui_core` GL-free split, RmlUi reserved for shipping player UI, zero WebView, in-process zero-copy `StaticViewport` for kits/materials, and supervised `luminumbra_studio_worker` over `studio_ipc.v1` for live worlds), the following concrete UX and visual decisions unblock **M0** and **M1** implementation immediately.

### 10.1 Exact Inspector Type Scale, Row Metrics & SBOM-Clean Bundled Fonts
Today's developer console uses bundled `Lora Medium` at `16 px`, which is warm for casual console overlays but too loose and variable-width for dense multi-column authoring inspectors and rapidly ticking numeric telemetry. Studio locks the following exact metrics for `ImGuiStyle` at `100%` DPI scale (multiplying linearly at `125%` and `150%` `large-type`):

| Element / Metric | Exact `100%` Specification | `ImGuiStyle` / Font Mapping & Licensing |
|---|---|---|
| **Display & Panel Headings** | `Lora Medium` · `15 px` (mode/modal headers `18 px`) | Existing bundled `Lora` (SIL OFL-1.1 — zero new SBOM risk). Used *only* for panel titles, mode tabs, modal headers, and empty-state frontispieces. |
| **Dense UI Labels & Trees** | `Inter Regular / Medium` · `12.5 px` (`11 px` uppercase `.eyebrow`, `+0.12em` tracking) | Bundle `Inter` subset (SIL OFL-1.1, pinned & SHA-256 audited in `tools/release/generate_sbom.py`). Crisper x-height than Lora at small sizes in `ImGui::Table` and tree nodes. |
| **Numeric Telemetry, Hashes & Code** | `JetBrains Mono Regular` · `12 px` (tabular figures, slashed zero, ligatures off) | **Mandatory dedicated monospace font** (SIL OFL-1.1, bundled & SBOM-pinned). Eliminates horizontal jitter on live frame times, coordinates, `FSV1` keys, SHA-256 digests, and JSON/Luau editors. |
| **Standard Inspector Row Height** | `24 px` (`FramePadding = {6, 4}`, `ItemSpacing = {6, 4}`) | Compact `Compact` preset tightens to `20 px` (`FramePadding = {4, 2}`); `Large Editorial (150%)` expands to `34 px`. |
| **Panel Padding & Borders** | `WindowPadding = {10, 8}`, `FrameBorderSize = 1.0f`, `WindowBorderSize = 1.0f`, `FrameRounding = 3.0f` | Enforces crisp `1 px` `$rule` hairlines (`#6f6851`) and eliminates soft unbordered ImGui floaters. |

### 10.2 In-Game Dev Overlay Footprint & Entry Points (`F1` vs `Ctrl+K`)
- **Docked Layout with Clear Passthrough Center (Default):** Because Stack A moves `luminumbra_studio_ui` onto Dear ImGui Docking, the In-Game Dev Overlay uses a single full-window `ImGuiDockNodeFlags_PassthruCentralNode` dockspace rather than a separate custom edge-drawer manager. By default, opening the overlay docks slim `280 px–320 px` translucent drawers (`$panel` at `84%` alpha; `100%` opaque when `body.contrast` is set) to the **Left** and/or **Right** edges while leaving the **Central Viewport Node `100%` unobstructed and click-through** when no gizmo is active. Users can tear any drawer out into a floating window or collapse side docks into `28 px` vertical icon rails (`Tab`), stored in `studio_workspace.v1` (`overlay_profile`).
- **Distinct Entry Chords (`Ctrl+K` vs `F1`):**
  - **`Ctrl+K` (Direct Command Palette):** Summons *only* the centered floating Command Palette modal over the live game without opening docked panels. Executing a command or picking a parameter either runs the action and returns focus immediately to gameplay, or opens just that target panel. (Validated through `DeveloperBindings` conflict checks.)
  - **`F1` (Full Overlay Toggle):** Toggles the user's active `studio_workspace.v1` In-Game Overlay dock layout as a whole, preserving each panel's open state across toggles.

### 10.3 Edit & Session States: Visual Grammar & Persistent Chrome Rules
To prevent accidental data loss or confusion between clean saves, sidecar drafts, external disk conflicts, and tainted live simulations, Studio defines five canonical states. Not all five belong in permanent global chrome:

| Edit / Session State | Where It Appears | Non-Color Shape + Label Grammar | Behavior & User Action |
|---|---|---|---|
| **1. `Saved` (Clean)** | Panel tab & Document header only (quiet in global chrome) | No asterisk · `[= SAVED]` (`$muted`, plain hairline) | Matches `source_sha256` on disk; zero visual noise in persistent bars. |
| **2. `Draft` (Dirty Document / Staged Overlay)** | **Persistent Top Sub-Bar + Bottom Strip** (`Layers: +N Draft`) & Panel tab (`•` dot) | Solid circle `● DRAFT` (`$highlight` amber top border) | Held in `StudioDocumentStore` / `StudioCommandStack` (`1,024` steps / `64 MiB`). Prompts before closing app; zero effect on shipping game save. |
| **3. `Exported` (Sidecar Patch Written)** | Panel header pill + 7-second toast (not permanent global alarm) | Outlined arrow `[↗ EXPORTED · preset-changes.json]` (`$accent`) | Confirms draft patch wrote atomically to `exports/` while base installed asset remains unmodified. |
| **4. `Conflicting` (`SaveResult::Conflict`)** | **Persistent Top Banner Pill (Blocking Save)** + Document tab (`!`) | Triangle `[▲ CONFLICT · DISK SHA CHANGED]` (`$status-refused` double border) | External tool/Git/Blender modified `source_sha256` since open. **Requires persistent visibility** until user chooses `Reload Disk`, `Keep Studio Draft`, or `Export As Patch`. |
| **5. `Tainted Session` (Unsaveable Live-Mutated Sim)** | **Permanent Bottom Determinism Strip + Top Viewport Pill** | Striped warning pill `[⊘ TAINTED SESSION · SAVE DISABLED]` (`$status-refused` + diagonal hatch border) | Triggered the instant an authorized user unlocks a live `SimData`/console mutation in an active world session. **Mandatory permanent indicator:** normal world save overwriting is locked for the remainder of the session so experimental mutations can never corrupt a legitimate save slot. |

### 10.4 Accessible, Non-Color Markers for Telemetry Quality & Simulation-Affecting Fields
Color alone fails color-vision-deficient users, monochrome high-contrast mode (`body.contrast`), and quick peripheral scanning. Studio pairs semantic color tokens with **typographic prefix sigils and structural border geometry**:

#### A. Telemetry Truth & Precision Sigils (Appended/Prepended in `JetBrains Mono`)
1. **Exact / Deterministic (`=` or unmarked crisp tabular value, solid border):** Cryptographic hashes, exact triangle/draw counts, fixed `30 Hz` tick index, byte reservations (`612.8 MiB`).
2. **Measured Sample (`~` prefix + window suffix, e.g., `~10.84 ms p95`):** Empirically timed hardware counters or `AsyncReadbackRing` values; hover tooltip states sample window (`600 frames`) and renderer (`Native Vulkan/GL` vs `llvmpipe [PERF DISQUALIFIED]`).
3. **Estimated / Derived Approximation (`≈` prefix + dotted underline, e.g., `≈48.2 MiB RGBA8 est.`):** Arithmetic bounds or worst-case fallback estimates (such as `KitResidency` RGBA8 mip-chain budget or CPU-side proxy metrics).
4. **Unavailable / Missing / Idle (`—` em-dash + `[N/A: <reason>]` tag, dashed border):** Never prints a misleading `0.00 ms` when GPU timer queries, audio devices (`NullAudioManager`), or worker frames (`ViewportImage::stale`) are absent. Stale worker frames additionally render a `[STALE rev #N]` corner stamp.

#### B. Calm, Unmistakable Marker for Simulation-Affecting (`SimData`) Fields
Making every authoritative field bright red creates alarm fatigue, while leaving it unmarked risks unintended `world_hash` drift or session tainting:
- **Left Gutter Keyline + Diamond Sigil (`◆`):** Inspector rows that mutate `SimData` / `world_hash` (or require tainting a live session) carry a **`2 px` solid left gutter bar** and a small **`◆` diamond glyph** beside the label (e.g., `◆ ridge_sharpness`), whereas render/audio-only `PREVIEW · COSMETIC` rows have no gutter bar (or an open `○` circle in mixed panels).
- **Locked-by-Default Guard in Live Game Overlay:** In `LiveGame` viewport hosts, `◆` simulation fields render read-only with a padlock (`🔒 ◆`) until the developer explicitly clicks `Unlock Live Sim Mutation (Taints Save)` in the panel header.

### 10.5 Ecotope Node Graph Flow Direction & Additional M1 Ergonomics
- **Left-to-Right (`LTR`) Data Flow with Pass-Order Badges (Definitive Choice):**
  - `EcotopeGraph` (`src/luminumbra_common/world/EcotopeGraph.h`) is a functional signal/constraint DAG (`Pool` -> `Density` -> `Requires`/`Excludes`/`Falloff`/`CultureFilter` -> `PassOrder` -> `FieldWrite` -> `RuleOutput`). **Left-to-Right (`LTR`)** wiring keeps horizontal node labels, typed port names, and slider values legible without cramped vertical wire crossings.
  - To preserve clear **Pass Order** reading (`Authored` -> `Infrastructure` -> `Trees` -> `Vignettes` -> `Dependents` -> `GroundCover`), `RuleOutput` and `PassOrder` nodes display numbered pass pills (`P2 · Trees`, `P5 · GroundCover`) and the canvas offers an optional **"Align Columns by Pass Order"** snap guide so downstream dependent rules naturally sit to the right of upstream field-writing passes (`FieldWrite: canopy_shade` -> `Requires: canopy_shade`).
- **Two-Image `ImDrawList` Split Wipe + Quick Blink (`Backslash` Hold):**
  - Confirming `studio-architecture-rd.md` Section 4.5: compositing two `BorrowedImage` textures via `ImDrawList::PushClipRect` requires **zero new shaders and zero `RenderGraph` changes**. For **M1**, the draggable vertical divider (`Alt+W`) plus a momentary **Hold Backslash (or `Swap A/B` button) blink toggle** covers 100% of lookdev and live-bridge A/B regression needs; side-by-side dual viewports wait until multi-slot `ViewportCapabilities::slots > 1`.
- **Top-Level Modes vs Workspace Presets & Icon Atlas Licensing:**
  - The **5 Primary Studio Modes** render as persistent top-bar tabs in Standalone Desktop Studio (`luminumbra_studio_app`) where each tab activates a curated `studio_workspace.v1` docking preset, while in the space-constrained **In-Game Overlay** they collapse into a single compact Mode dropdown + `Ctrl+K` palette entries.
  - All panel/gizmo icons extend Theme C's `1.5 px`-stroke drawn geometric style as a single crisp SVG-to-SDF/bitmap atlas committed under the repository's MIT license (or paired with MIT-licensed Lucide primitives audited in `deps-lock.json`), requiring zero runtime SVG parser.

