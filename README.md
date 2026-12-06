# Luminumbra

[![License: MIT](docs/assets/badges/license-mit.svg)](LICENSE)
![Language: C++](docs/assets/badges/language-cpp.svg)
![Standard: C++20](docs/assets/badges/standard-cpp20.svg)
![Platforms: Windows and Linux](docs/assets/badges/platforms.svg)

Luminumbra is a C++20 voxel engine for a persistent simulated world. It combines
deterministic fixed-tick simulation, procedural terrain, entity-component systems,
networking, and a GPU-driven client renderer.

This is an owner-maintained hobby project. v0.3.0 is the latest published source
release (a signed source-only tag published on 2026-10-16 without uploaded SBOM,
checksum or attestation assets); v0.3.1 is in preparation. The
[coordinated roadmap](docs/roadmap.md) separates implemented release scope,
acceptance deferred to v0.3.1 and publication. Interfaces and content formats may
change between releases.

Every shipping v0.3.0 feature is enabled by default. Debug toggles and non-shipping
Vulkan, Steam and GNS backends remain opt-in. Ordinary client launches enable
audio playback; captures explicitly select
`--no-audio`. Saved user settings remain authoritative. See the
[audio defaults](docs/audio-release-policy.md).

Ladder is the default requested far-world mode. Missing immutable authority in normal
presets still causes an explicit refusal and effective Legacy fallback (roughly 3 km
range and a 3,200 m far plane); the default request does not establish 16 km native
coverage. Saved-world far production authority remains fixture-only until FW S8
(v0.3.2), with an explicit unavailable/refusal diagnostic in the renderer.

TCP admission now requires matching effective simulation and resolved preset-content
identities; runtime/soak peers that do not complete Hello within 10 seconds are
disconnected and their slots released. Lockstep and replay enforce the same identities.
World-generation identity binds the resolved preset and exact dependency bytes,
including biome tables and structure files. See the
[identity contract](docs/development/system-config-identity.md).

Replication defaults to acknowledged deltas and radius-3 chunk AOI. The dedicated
server defaults to 9000 ticks between autosaves (five minutes at 30 Hz); explicit
zero disables autosave.

The persisted clock, active-region ledger, edited-content digest and scheduler-fault
foundations are implemented. Indexed authority durability/rehydration, durable completed work and ground-object continuation,
durable regional fields/weather/scent/energy, and regional foliage/water continuation
with host persistence (issue #242), strict distant policy and distant creatures (S8),
remaining S9 closure, and the committed-generation edited-SDF producer and FW S8
consumer are planned for v0.3.2 (Performance overhaul). The render qualification
tooling stack, the acceptance evidence matrix, the developer console, asymmetric
day/night and the calendar-relative lunar cycle, GNS/Steam admission identity, and the
MG2 E4 candidate directory landed on `devel` for v0.3.1, which carries the performance
bundle, persistence and saved-input hardening, CI and Windows tooling and the native
acceptance checklist.

Performance work to ship regional continuation on by default is planned for v0.4.0 as
[issue #320](https://github.com/d-addison/luminumbra/issues/320).

Complete native render qualification, the ladder horizon gate, authoritative
ground/high/cave-air poses and fixed-view workloads, cave-walk and edited-world
traversal producers, and outstanding acceptance capture/pinning are deferred to v0.3.1.
Current-candidate Windows results are pending native verification; gate 6 uses the
automated native Windows smoke described in `tools/release/README.md`.
See the [acceptance record](docs/v0.3-acceptance.md) for the scoped tag gate and
historical evidence, and the [release notes](docs/release-notes-v0.3.0.md) for
compatibility and scope.
The release workflow checks both check runs and commit statuses on the tagged
commit; every present latest result for a required context must succeed. It merges
active classic branch-protection contexts with ruleset requirements and preserves
app bindings; strict ruleset promotion remains required. App-pinned contexts require
a matching check run. Offline gate validation requires complete status pages via
`--statuses` and the `branches/main` response via `--branch`. The required
`--repository OWNER/REPO` and `--repository-id ID` bind rules, status and check-run
pagination links in named or canonical ID form to the expected GitHub API
repository and endpoint; all paginated captures include
HTTP headers. Missing or malformed
protected-branch fields fail closed, while disabled classic checks add no contexts.
Evidence-syntax checks remain a fail-closed precondition. After the six
pre-publication gates pass in their recorded order, the workflow builds and
attests artifacts and creates a **draft** GitHub release; later enabled uploads
attach by tag only after a fresh query confirms the release is still a draft.
After uploads finish, the repository owner must review
the gate record's referenced evidence for qualification on that revision and
manually publish the draft. That owner review and manual publication are the
approval gate; the workflow never publishes automatically. Independent download
verification follows as a post-publication step and refuses drafts. See the
[release tooling guide](tools/release/README.md#publication-gate-record).

## v0.3.0 world format break

> This world predates the v0.3.0 format and cannot be opened. Create a new world; migration is not supported.

Older saved worlds are refused with this message. Create a new world with a
current preset; there is no migration path. This includes older worlds that have
only metadata and no saved chunks. New world metadata declares `container_version: 2`.
New saves use LMR1 container v2,
the `luminumbra.persistence.world_manifest.v1` manifest with
`container_version: 2`, and FSD2 far-LOD payload v3. Explicit preset `schema_rev`
uses `7` for new presets; `6` and omitted revisions retain historical omission
defaults. Current-format saves without an embedded preset that name one of the
eight packaged presets use frozen revision-6 copies in
`worlds/atlas/presets-rev6/`; new saves embed resolved choices. Terrain shaping is
always applied, and enabled caves always use the noise router. Content, hydrology, and biome
controls remain available. Unknown future formats and corrupt data have distinct
failures. See the [persistence contract](docs/engine-guide.md)
for the retired selectors and validation details.

![Luminumbra main menu](docs/assets/screenshots/main-menu.png)

The maintained capture above is generated by the live RmlUi/OpenGL smoke test.

## Build and test

Luminumbra uses CMake presets and Ninja. A first configure downloads dependencies
at revisions pinned by the repository, so it requires Git and network access.

```sh
if [ ! -e build/debug ]; then
  python3 -I -B tools/ci/rmlui_source.py init --root build/debug || exit
fi
python3 -I -B tools/ci/rmlui_source.py preflight --root build/debug || exit
cmake --preset debug "-DPython3_EXECUTABLE=$(python3 -I -B -c 'import sys; print(sys.executable)')"
cmake --build --preset debug --parallel
ctest --preset debug -LE manual --no-tests=error --output-on-failure
```

When upgrading an existing `build/debug` without a matching ownership receipt,
use a new, absent directory for the one-time migration. Leave the old directory
and all its contents untouched; never initialize it again or remove its records.
For example, if `build/debug-fresh` does not exist:

```sh
python3 -I -B tools/ci/rmlui_source.py init --root build/debug-fresh || exit
python3 -I -B tools/ci/rmlui_source.py preflight --root build/debug-fresh || exit
cmake -B build/debug-fresh --preset debug "-DPython3_EXECUTABLE=$(python3 -I -B -c 'import sys; print(sys.executable)')"
cmake --build build/debug-fresh --parallel
ctest --test-dir build/debug-fresh -LE manual --no-tests=error --output-on-failure
```

The explicit build and test directories above match the configure override;
`--build --preset debug` would still select `build/debug`. If the example directory
already exists, choose another absent directory and use it in every command.
Use the same fresh-directory procedure after a delivery change or interruption.

Use `release` for optimized builds and `debug-asan` for AddressSanitizer builds.
Preset defaults keep generated files under `build/<preset>/`; an explicit build
directory override uses that directory instead.

The primary executables are written to `build/<preset>/bin/`:

- `luminumbra_client_app` runs the graphical client.
- `luminumbra_client_qa_app` is the QA build of the client with the scenario
  harness compiled in; the `tools/gates` scenario runs use it.
- `luminumbra_server_app` runs the headless simulation server.
- `asset_processor` converts authored models into the runtime mesh format.

See [Development and testing](docs/development.md) for platform dependencies,
validation lanes, and source-list ownership.

The optional [compiled static prefab runtime](docs/compiled-prefab-runtime.md)
loads pinned authoring generations into an ECS hierarchy. The installed static
preview and Blender viewport are implemented. Native acceptance and performance
scopes are documented separately.

Before entering a game world, acquire the separately versioned tree pack with
`python3 tools/assets/acquire.py` (Windows: `py -3 tools/assets/acquire.py`).
See [Game assets](docs/game-assets.md) for provenance, offline setup and repair.

## Visual test evidence

The [documented visual baselines](docs/visual-baselines.md) include original
screenshots, settings, measurements and visible failures. These September 8
captures have **not received visual approval**; numeric test results alone do
not establish scene quality. The restored [visual catalog](docs/visual-catalog.md)
preserves the original 70 scenario groups and records subsequent additions.
Its two historical baseline groups have zero approvals; these images show G04 and R14.

[![Forest baseline with a visible terrain discontinuity](docs/assets/visual-baselines/20260908/forest-reference-preview.png)](docs/visual-baselines.md#forest-reference)

[![Foliage diagnostic dominated by sky](docs/assets/visual-baselines/20260908/foliage-functional-preview.png)](docs/visual-baselines.md#foliage-diagnostic)

A later [terrain coverage diagnostic](docs/terrain-coverage-diagnostics.md)
compares the ordinary camera-region guard with an experimental bypass. The
matched capture gains 257,075 covered pixels; the bypass is not a production fix
and neither image has visual approval. These previews are resized; the guide
links the unretouched full images and provenance.

| Ordinary guard | Diagnostic bypass |
|---|---|
| [![Ordinary guard with a black terrain gap](docs/assets/terrain-coverage/20260908/forest-guard-preview.png)](docs/terrain-coverage-diagnostics.md) | [![Experimental bypass showing recovered terrain coverage](docs/assets/terrain-coverage/20260908/forest-bypass-preview.png)](docs/terrain-coverage-diagnostics.md) |

The optional Blender extension also provides [reviewed ID repairs](docs/authoring-recipes.md)
with explicit change lists, shared-data disclosure and undo/redo. Its actual
editor screenshot and 22-check native qualification are documented separately
from engine rendering and remain pending visual approval.

## Architecture

Game code currently remains in this repository. The accepted
[engine/game boundary](docs/engine-game-boundary.md) establishes optional reusable
engine modules and a separately composed game, with script/component/data authoring
that does not require rebuilding engine C++. Extraction follows verified v0.3
publication and roadmap approval; it has not been implemented yet.

The common engine owns deterministic simulation, world generation, persistence,
replay, and networking. The client adds rendering, audio, input, and UI. The
headless server links only the common engine and advances authoritative state.

The main engine layers and their dependency boundaries are described in
[Architecture](docs/architecture.md). The terrain density and sampling rules are
defined by the [SHIELD SDF contract](docs/shield/sdf-contract.md).

## Repository layout

| Path | Purpose |
|---|---|
| `src/luminumbra_common/` | Shared simulation and engine services |
| `src/luminumbra_client/` | Client rendering, audio, input, and UI |
| `src/luminumbra_server/` | Headless server entry points |
| `test/` | CTest and GoogleTest suites grouped by subsystem |
| `tools/` | Asset processing, CI validation, captures, and developer tools |
| `cmake/` | Build modules and dependency declarations |
| Local `.glb` staging | Optional authored inputs converted by the asset pipeline; not included in this source release |
| `data/` | Runtime data copied into each build tree |
| `res/` | Runtime resources that remain source-form, including shaders |
| `worlds/` | Authored world definitions |
| `docs/` | Maintained architecture, development, and validation guides |

## Documentation

- [Engine/framework guide](docs/engine-guide.md)
- [Architecture](docs/architecture.md)
- [Development and testing](docs/development.md)
- [Performance measurement](docs/performance.md)
- [Visual regression](docs/visual-regression.md)
- [Blender authoring probes and service mock](tools/blender/authoring/README.md)
- [Installed static prefab preview and capture API](docs/static-preview.md)
- [Persistent installed viewport host and acceptance](docs/persistent-viewport.md)
- [Contributing](CONTRIBUTING.md)

API documentation is built with Doxygen in CI and published from the validated
`main` branch through GitHub Pages.

## License

Luminumbra is licensed under the [MIT License](LICENSE). Third-party components
and assets retain their own terms; see
[Third-party licenses](THIRD_PARTY_LICENSES.md).
