# Luminumbra

[![License: MIT](docs/assets/badges/license-mit.svg)](LICENSE)
![Language: C++](docs/assets/badges/language-cpp.svg)
![Standard: C++20](docs/assets/badges/standard-cpp20.svg)
![Platforms: Windows and Linux](docs/assets/badges/platforms.svg)

**Luminumbra** is a C++20 voxel engine for persistent simulated worlds, combining
deterministic fixed-tick simulation, procedural signed-distance terrain, an ECS
runtime, lockstep/delta networking, and a GPU-driven client renderer.

[Quick Start](#quick-start) · [Capabilities](#capabilities) · [Architecture](#architecture) · [Documentation](docs/README.md) · [Roadmap](docs/roadmap.md) · [Contributing](CONTRIBUTING.md)

![Luminumbra main menu](docs/assets/screenshots/main-menu.png)

> *Maintained capture produced by the live RmlUi/OpenGL smoke test.*

---

## Project Status & Releases

Luminumbra is an actively developed hobby engine. Interfaces, save containers,
and content schemas may evolve between minor releases.

| Track | Version | Highlights & Reference |
|---|---|---|
| **Latest release** | `v0.3.2` | Performance overhaul, far-world streaming & persistence hardening ([Release notes](docs/release-notes-v0.3.2.md)) |
| **In preparation** | `v0.3.3` | Distant creatures, active-region authority (`authorityRulesRevision: 24`), far-world binding |
| **Upcoming** | `v0.3.4` -> `v1.0.0` | Distant-world hardening, engine/SDK separation, multiplayer, environmental audio, motion history, lighting, and 1.0 stability ([Roadmap](docs/roadmap.md) · [Dependency graph](docs/roadmap-generated.md)) |

Release verification validates ruleset and classic branch-protection gates (offline via `--branch`),
stages signed artifacts into a draft release for owner evidence review before manually publishing
or cutting scheduled releases, and runs post-publication download checks. Full details live in
[tools/release/README.md](tools/release/README.md).

---

## Capabilities

| Subsystem | What It Provides | Key Docs |
|---|---|---|
| **Deterministic Simulation** | Fixed-tick ECS (`GameSession`), pinned floating-point behavior, deterministic RNG, creature/plant/weather/water/wind/aether systems, and replay hashes | [Architecture](docs/architecture.md) · [Work budgets](docs/deterministic-work-budgets.md) |
| **Terrain & 16 km Far-World** | Procedural SHIELD SDF terrain (`schema_rev: 9`), noise-routed caves, hydrology, biome tables, pristine far-LOD pages, and active-region streaming | [SHIELD SDF contract](docs/shield/sdf-contract.md) · [Distant world](docs/distant-world.md) · [Active regions](docs/active-regions.md) |
| **Rendering & Visual QA** | OpenGL shipping renderer with opt-in Diligent RHI bring-up, HDR post-processing, decals, render-owned motion history, and automated visual/anomaly sweeps | [Doxygen reference](docs/index.md) · [Visual catalog](docs/visual-catalog.md) · [Motion history](docs/motion-history.md) |
| **Persistence & Networking** | `LMR1` container v2/v3 region saves (`FSD2` far-LOD v3), strict format admission, acknowledged delta replication, TCP/Loopback, and opt-in GNS/Steam sockets | [Engine guide](docs/engine-guide.md) · [Recovery durability](docs/recovery-durability-qualification.md) |
| **Audio & UI** | Shipping client audio (`--no-audio` for headless captures), spatial/material raycasts, RmlUi interface, developer console, and typed input services | [Audio policy](docs/audio-release-policy.md) · [Developer console](docs/developer-console.md) · [UI & input](docs/ui-input-services.md) |
| **Authoring & Kits** | Pinned prop/foliage kits (`asset_processor`), compiled static prefab runtime, static preview renderer, Lua scripting, and optional Blender viewport tools | [Prop kit contract](docs/prop-kit-contract.md) · [Compiled prefabs](docs/compiled-prefab-runtime.md) · [Scripting](docs/scripting.md) |

---

## Quick Start

### 1. Configure, Build, and Test

Luminumbra uses **CMake presets** (`debug`, `dev`, `release`, `debug-asan`) and **Ninja**.
First configure fetches pinned dependencies, so Git and network access are required
on a fresh checkout (see [Dependency source](docs/dependency-source.md) for offline staging).

```sh
if [ ! -e build/debug ]; then
  python3 -I -B tools/ci/rmlui_source.py init --root build/debug || exit
fi
python3 -I -B tools/ci/rmlui_source.py preflight --root build/debug || exit
cmake --preset debug "-DPython3_EXECUTABLE=$(python3 -I -B -c 'import sys; print(sys.executable)')"
cmake --build --preset debug --parallel
ctest --preset debug -LE manual --no-tests=error --output-on-failure
```

> **Note:** When migrating an older `build/debug` tree that lacks an RmlUi ownership
> receipt, configure into a fresh directory (for example `build/debug-fresh`) after
> running `init` and `preflight` for that root. See [Development and testing](docs/development.md)
> for platform prerequisites, Windows MSVC/MSYS2 setup, and local validation lanes.

### 2. Acquire Runtime Game Assets

Before entering a world interactively, fetch the separately versioned game asset packs:

```sh
python3 tools/assets/acquire.py
```

*(On Windows, run `py -3 tools/assets/acquire.py`. See [Game assets](docs/game-assets.md) for provenance, offline caches, and repair.)*

### 3. Run the Executables

Build outputs live under `build/<preset>/bin/`:

| Executable | Purpose |
|---|---|
| `luminumbra_client_app` | Shipping graphical client (audio enabled by default; saved user settings authoritative) |
| `luminumbra_client_qa_app` | Client build with the QA scenario harness used by `tools/gates/` |
| `luminumbra_server_app` | Headless authoritative simulation server (links `luminumbra_common` only) |
| `asset_processor` | Converts authored `.glb` assets into pinned runtime mesh data |

```sh
# hidden-window-lint: exempt (interactive play needs the window)
build/debug/bin/luminumbra_client_app --no-audio

# Deterministic headless server smoke test (no window or GPU required)
build/debug/bin/luminumbra_server_app --smoke --root . --preset default --seed 1337 --ticks 90 --autosave-ticks 30
```

---

## World Format Compatibility

Saved worlds enforce strict schema and revision admission without silent legacy migration.
Worlds predating the current format refuse to open with an explicit diagnostic and require
creating a new world.

| Marker | Current Contract |
|---|---|
| World metadata (`world_info.json`) | `container_version: 2` (unindexed) or `3` with `snapshotFormat: 1` (indexed) |
| Terrain generation | `terrainGenerationRevision: 1`, preset `schema_rev: 9` |
| Simulation authority | `authorityRulesRevision: 24` (`20` non-regional) |
| Region & far-LOD containers | `LMR1` v2 region files, `FSD2` v3 far-LOD payloads |

Full persistence, identity, and preset rules live in [Engine/framework guide](docs/engine-guide.md)
and [System config identity](docs/development/system-config-identity.md).

---

## Architecture

Luminumbra strictly separates authoritative simulation from client presentation so
local play, replays, and headless servers execute identical world logic:

- **`luminumbra_common`** owns ECS state, fixed-tick simulation, terrain/SDF generation,
  Jolt physics, persistence, replay, Lua scripting, and networking.
- **`luminumbra_client`** consumes common state snapshots for OpenGL/RHI rendering,
  RmlUi UI, input, and audio — never feeding presentation timing back into authoritative hashes.
- **`luminumbra_server`** links only `luminumbra_common` (no OpenGL, GLFW, RmlUi, or audio).

Game code currently resides alongside engine modules in this repository under the accepted
[engine/game boundary](docs/engine-game-boundary.md) ahead of future SDK extraction.

### Repository Layout

| Path | Contents |
|---|---|
| `src/luminumbra_common/` | Shared simulation, worldgen, physics, persistence, replay, scripting, and networking |
| `src/luminumbra_client/` | Client renderer, shaders integration, audio, input, and RmlUi interface |
| `src/luminumbra_server/` | Headless authoritative server entry points |
| `include/` | Public engine headers |
| `test/` | CTest and GoogleTest suites grouped by subsystem |
| `tools/` | Asset pipeline, Blender authoring tools, CI contracts, performance and release scripts |
| `data/` | Runtime data copied into each build tree |
| `res/` | Source-form runtime resources, including GLSL shaders |
| `worlds/` | Authored world presets and biome definitions |
| `docs/` | Architecture, subsystem contracts, visual QA, and developer guides |

---

## Documentation

Browse the full categorized index in **[docs/README.md](docs/README.md)** or jump directly to:

| Guide | Focus |
|---|---|
| [Documentation Hub](docs/README.md) | Categorized index of all maintained guides and contracts |
| [Engine/Framework Guide](docs/engine-guide.md) | Runtime layers, save compatibility, presets, and where changes belong |
| [Architecture](docs/architecture.md) | Ownership boundaries, simulation cadence, and rendering model |
| [Development & Testing](docs/development.md) | Toolchains, CMake presets, CTest tiers, and local checks |
| [Visual Catalog & Baselines](docs/visual-catalog.md) | Maintained visual captures, scenario groups, and diagnostic baselines ([Baselines](docs/visual-baselines.md)) |
| [Performance Measurement](docs/performance.md) | Regression gates and statistical measurement methodology |
| [Blender Authoring & Previews](tools/blender/authoring/README.md) | Geometry build service, [static preview](docs/static-preview.md), and [persistent viewport](docs/persistent-viewport.md) |
| [Known Limitations](docs/known-limitations.md) | Honest inventory of current boundaries and deferred scope |
| [Contributing](CONTRIBUTING.md) | Branching, code style, testing expectations, and PR guidelines |

Generated C++ API reference is built with Doxygen (`docs/index.md`) in CI and published from `main` via GitHub Pages.

---

## License

Luminumbra is licensed under the [MIT License](LICENSE). Third-party libraries and assets
retain their own terms; see [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).
