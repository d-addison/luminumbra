# Luminumbra engine documentation

Luminumbra is a C++20 voxel-world engine built around a deterministic common
simulation, a GPU client, and a headless authoritative server. This site starts
with the engine model and development contracts; the generated namespace,
class, and file indexes are the lower-level API reference.

v0.3.0 was published on 2026-10-16 as a signed source-only tag; v0.3.1 is in
preparation. The [release notes](release-notes-v0.3.0.md) separate included source
from planned work and pending Windows acceptance, and the
[roadmap](roadmap.md) records the current milestone assignments.

## v0.3.0 world format break

> This world predates the v0.3.0 format and cannot be opened. Create a new world; migration is not supported.

Create a new world using a current preset. The format is LMR1 container v2,
`luminumbra.persistence.world_manifest.v1` with `container_version: 2`, and FSD2
far-LOD payload v3. New presets use `schema_rev: 8` with sampling revision 2; revision 6 and omitted revisions
retain historical missing-field choices. Shaping is unconditional and enabled
caves use the noise router, while content, hydrology, and biome controls remain.
Future-format and corruption failures are separate from obsolete-world refusal.
See [world format compatibility](engine-guide.md).

## Start here

- The [1.0 compatibility charter](v1-compatibility-charter.md) covers Windows and
  Linux packages, verified manual updates, save locations and uninstall behavior.
- [Engine/framework guide](engine-guide.md) explains the runtime lifecycle,
  fixed-tick simulation, world streaming, rendering, server host, and supported
  extension paths.
- [Architecture](architecture.md) defines layer ownership and dependency
  boundaries.
- [Development and testing](development.md) covers toolchains, CMake presets,
  test tiers, and local validation.
- [Performance measurement](performance.md) documents the relative regression
  gate and its statistical interpretation.
- [Rendering backend proposal](@ref rendering-backend-proposal) compares production
  APIs and specifies the staged OpenGL migration and parity gates.
- [Lighting architecture decision record](@ref lighting-adr) defines the lighting
  tiers, raster fallbacks, denoiser order and ownership of field effects.
- [OpenGL GPU capture recipe](gpu-capture-recipe.md) covers named passes, resource
  labels, RenderDoc and Nsight Graphics evidence, and separate CPU-side PIX timing.
- [Visual regression](visual-regression.md) explains maintained captures and
  visual evidence.
- [Headless world anomaly sweep](development/world-anomaly-sweep.md) lists
  the commands and default-seed findings for prop, roof and terrain seam checks.
- [Installed static prefab preview](static-preview.md) describes the neutral
  production renderer, supported materials, camera and capture evidence.
- [Shader-ball look-dev suite](@ref shaderball-lookdev) shows every finish class under
  five pinned rigs and fails a finish that leaves its class bands.
- [Persistent viewport host](persistent-viewport.md) describes authenticated
  complete-state updates and installed-host acceptance, with remaining Blender work.
- [SHIELD signed-distance-field contract](shield/sdf-contract.md) defines the
  terrain sampling and meshing invariants.
- [Terrain resolution options](development/terrain-resolution-options.md) compares
  a new-world band-limited preset with a versioned half-metre authoritative grid.
- [Distant world and distant simulation contract](distant-world.md) defines
  the 16 km volumetric far representation, persistent active regions, the
  per-system distant policy, format additions and the performance contract.
- [Pristine terrain pages and the 16 km ladder](@ref far-pristine-pages) covers
  count-bounded cave depth extensions and the remaining work for issue 131.
- [Far authority overlay](far-authority-overlay.md) documents the FSV1 byte
  layout, limits and refusal table for edit-baked far bricks.
- [Generated roadmap](roadmap-generated.md) maps issue dependencies across
  milestones, with the critical path and dependency problems
  (`tools/roadmap/generate_roadmap.py`).
- [Known limitations](known-limitations.md) is an honest inventory of the
  engine's current boundaries.

## Engine at a glance

| Runtime | Responsibility | Primary entry point |
|---|---|---|
| Common engine | ECS, fixed-tick simulation, terrain, streaming, physics, persistence, replay, Lua, and networking | `Luminumbra::world::GameSession` |
| Client | Window/input loop, render graph, UI, audio, and presentation resources | `src/luminumbra_client/main_client.cpp` |
| Server | Headless boot, fixed-tick execution, state hashing, and save/replay orchestration | `Luminumbra::Server::ServerWorldRunner` |

The authoritative simulation never depends on client rendering or audio. A
client frame may interpolate and present state, but wall-clock timing and GPU
results do not feed simulation hashes. Work can run concurrently only when its
publication order remains a deterministic function of simulation inputs.

## Build a runnable engine

```sh
if [ ! -e build/debug ]; then
  python3 -I -B tools/ci/rmlui_source.py init --root build/debug || exit
fi
python3 -I -B tools/ci/rmlui_source.py preflight --root build/debug || exit
cmake --preset debug "-DPython3_EXECUTABLE=$(python3 -I -B -c 'import sys; print(sys.executable)')"
cmake --build --preset debug --parallel
ctest --preset debug -LE manual --no-tests=error --output-on-failure
```

The resulting programs are under `build/debug/bin/`:

- `luminumbra_client_app` runs the graphical client;
- `luminumbra_client_qa_app` includes the QA scenario harness used by gate scripts
  that run `--scenario <name>`. Both clients reject unknown scenario names at
  startup before creating the save root or writing artifacts. The shipping
  client refuses known scenarios with exit code 6.
- `luminumbra_server_app` runs a headless authoritative world; and
- `asset_processor` converts authored model inputs to runtime data.

Run the client from the repository root, or exercise the same simulation
without a window through the deterministic server smoke path:

```sh
# hidden-window-lint: exempt (interactive play needs the window)
build/debug/bin/luminumbra_client_app --no-audio
build/debug/bin/luminumbra_server_app --smoke --root . --preset default --seed 1337 --ticks 90 --autosave-ticks 30
```

Luminumbra 0.3.0 is preparing an early source release. The repository builds an engine and
its applications together; it does not yet promise a stable installed SDK or
ABI for third-party applications.
