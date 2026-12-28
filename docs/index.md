# Luminumbra

Luminumbra is a C++20 voxel engine for a persistent simulated world. The
repository builds a shared simulation engine, a graphical client, a headless
dedicated server, and asset/validation tools from one CMake tree.

> Looking for a topic-grouped guide index? See [docs/README.md](@ref docs-hub).

## Engine at a Glance

| Runtime | Responsibility | Primary Entry Point |
|---|---|---|
| **Common engine** | ECS, fixed-tick simulation, terrain, streaming, physics, persistence, replay, Lua, and networking | `Luminumbra::world::GameSession` |
| **Client** | Window/input loop, render graph, UI, audio, and presentation resources | `src/luminumbra_client/main_client.cpp` |
| **Server** | Headless boot, fixed-tick execution, state hashing, and save/replay orchestration | `Luminumbra::Server::ServerWorldRunner` |

The authoritative simulation never depends on client rendering or audio. A
client frame may interpolate and present state, but wall-clock timing and GPU
results do not feed simulation hashes. Work runs concurrently only when its
publication order remains a deterministic function of simulation inputs.

## Quick Navigation

### Core Guides
- [1.0 compatibility charter](v1-compatibility-charter.md) — Windows and Linux packages, verified manual updates, save locations, and uninstall behavior.
- [Engine/framework guide](engine-guide.md) — runtime layers, world format compatibility, and extension paths.
- [Architecture](architecture.md) — layer ownership and dependency boundaries.
- [Development and testing](development.md) — toolchains, CMake presets, test tiers, and local validation.
- [Known limitations](known-limitations.md) — honest inventory of current engine boundaries.
- [Player guide](@ref player-guide), [server host guide](@ref server-host-guide), [modder guide](@ref modder-guide) — what works today and what is planned.
- [Generated roadmap](roadmap-generated.md) — milestone dependency graph (`tools/roadmap/generate_roadmap.py`).

### World, Terrain & Distant Simulation
- [SHIELD signed-distance-field contract](shield/sdf-contract.md) — terrain sampling and meshing invariants.
- [Terrain resolution options](development/terrain-resolution-options.md) — band-limited presets and half-metre grid comparison.
- [Distant world and distant simulation contract](distant-world.md) — 16 km volumetric far representation, active regions, and performance contract.
- [Pristine terrain pages and the 16 km ladder](@ref far-pristine-pages) — count-bounded cave depth extensions.
- [Far authority overlay](far-authority-overlay.md) — `FSV1` byte layout, limits, and refusal table for edit-baked far bricks.
- [Far-range audit](@ref far-range-audit) — limits beyond 16 km and a proposed order of work.
- [DirectStorage comparison](@ref directstorage-comparison) — unmeasured paper study of streaming I/O.

### Rendering, Authoring & Verification
- [Rendering backend proposal](@ref rendering-backend-proposal) — production API comparison and staged OpenGL migration parity gates.
- [Motion history](@ref motion-history) — render-owned temporal history and motion-vector contracts.
- [OpenGL GPU capture recipe](gpu-capture-recipe.md) — named passes, resource labels, RenderDoc/Nsight evidence, and PIX timing.
- [Vulkan hardware run](@ref vulkan-hardware-run) — recording a run for one GPU vendor.
- [Performance measurement](performance.md) — relative regression gate and statistical interpretation.
- [Profiling](profiling.md) — where the time goes: sampler and step report, build comparison, hot-path budgets, client frames.
- [Visual regression](visual-regression.md) — maintained captures and visual evidence.
- [Headless world anomaly sweep](development/world-anomaly-sweep.md) — prop, roof, and terrain seam checks.
- [Installed static prefab preview](static-preview.md) — neutral production renderer, materials, camera, and capture evidence.
- [Shader-ball look-dev suite](@ref shaderball-lookdev) — finish class validation under five pinned rigs.
- [Persistent viewport host](persistent-viewport.md) — authenticated complete-state updates and installed-host acceptance.

## Build a Runnable Engine

```sh
if [ ! -e build/debug ]; then
  python3 -I -B tools/ci/rmlui_source.py init --root build/debug || exit
fi
python3 -I -B tools/ci/rmlui_source.py preflight --root build/debug || exit
cmake --preset debug "-DPython3_EXECUTABLE=$(python3 -I -B -c 'import sys; print(sys.executable)')"
cmake --build --preset debug --parallel
ctest --preset debug -LE manual --no-tests=error --output-on-failure
```

The resulting programs live under `build/debug/bin/`:

| Executable | Role |
|---|---|
| `luminumbra_client_app` | Shipping graphical client (refuses QA scenarios with exit code 6) |
| `luminumbra_client_qa_app` | Client build with the QA scenario harness (`--scenario <name>`) |
| `luminumbra_server_app` | Headless authoritative simulation server |
| `asset_processor` | Converts authored model inputs to runtime mesh data |

Run the client from the repository root, or exercise the same simulation
without a window through the deterministic server smoke path:

```sh
# hidden-window-lint: exempt (interactive play needs the window)
build/debug/bin/luminumbra_client_app --no-audio
build/debug/bin/luminumbra_server_app --smoke --root . --preset default --seed 1337 --ticks 90 --autosave-ticks 30
```

Luminumbra builds its engine and applications together from one tree (`v0.3.3` released,
`v0.4.0` in preparation); a stable installed third-party SDK/ABI is planned for later milestones.
