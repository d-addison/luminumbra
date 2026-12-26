# Blender authoring probes and service mock

The separate [installed geometry build service](service/README.md) performs real
native compilation and generation publication. The [geometry extension](extension/README.md)
connects Blender collection snapshots to that service. The probes and extension
below remain explicitly labelled mocks.

This optional source package generates reproducible asset fixtures and exercises
an authoring service lifecycle in Blender. The service and extension display
**MOCK**: they validate draft sidecars, copy immutable snapshots and return preview
metadata. They do not compile engine assets, execute behavior graphs or display
engine-rendered frames. Ordinary engine builds and startup do not use this package.

Python 3.11 or newer runs the CPU probes without Blender or a built engine:

```sh
python -m pip install jsonschema
python -B tools/blender/authoring/probes/run.py --suite all --require-schemas
```

The command writes a fresh ignored `evidence/` directory beside this guide and
updates `evidence/latest.json`. It runs fixture serialization and service tests,
generates four mock JSON schemas with examples, and builds a local extension ZIP.
`--require-schemas` makes missing schema validation fail. A viewport-only invocation
records `NOT_IMPLEMENTED` and returns failure because it executes no tests.

## Static prop exports

For a standalone `luminumbra.asset_kit.v2` static prop, export and bake
LOD0 once. Keep the material extras and UV seams, omit LOD1–3 passes and
remove their files, manifest rows and pins. An authored prefix through any
level takes precedence. Follow `docs/parts-library.md` for package and preview
commands and `docs/prop-kit-contract.md` for the generated LOD limits. The
engine processor performs this work during admission, outside the probes.

## Fixtures and evidence

| Suite | Available evidence | Limits |
|---|---|---|
| Prop | Transformed hierarchy, linked instances, material/UV chart and persistent correlation IDs | Compilation can lose placement; serialized equality alone is insufficient |
| Plant | Deterministic Geometry Nodes leaves, realized material assignment and alpha-mask chart | The small fixture does not qualify production canopy, mips or LODs |
| Character | Two-bone rig, weighted mesh and action; synthetic STEP, CUBICSPLINE, joint-order and matrix-bind cases | General rigs, morphs, retargeting, IK and physics are not implemented here |
| Service | Cancellation, stale revisions, immutable snapshots, atomic generation pointer, recovery and held preview generations | It copies metadata; no engine compilation or rendering |
| Viewport | Explicit list of unevaluated acceptance checks | No RenderEngine adapter or engine color/depth transport |

The CPU tests record what the selected validator reports. They do not require it
to keep accepting known unsupported assets. Reports distinguish byte equality from
canonical JSON/buffer equality. The comparison does not normalize different
accessor layouts or establish rendered fidelity across exporter/platform profiles.

By default, fixtures use the enclosing engine checkout. To reproduce the historical
importer audit, set `LUMINUMBRA_AUTHOR_SOURCE` to a separate clean clone at
`657c731f19db95b8b127ba418951adb64483adc3` and add `--require-baseline` to the CPU
command. The audit found lost static instance transforms, incorrect STEP and
CUBICSPLINE samples, and incorrect joint-order/matrix bind palettes. Those are
engine defects to repair, not capabilities advertised by this package.

Every report identifies the actual source revision, source files and Python
profile. Optional `--blender-root` identifies a Blender 5.2.5 LTS installation and runs
its packaging validator as a Python script; it does not launch Blender. Generated
assets, captures, archives, receipts and build trees are ignored and stay local.

## Native Blender qualification

The probes and mock extension deliberately require exact Blender 5.2.5 LTS.
The qualified profile uses Blender build `5f2fd03c4701` and bundled glTF
exporter 5.2.42, with 126 Python source files and exporter source digest
`22833456a1fdd4dab13a33d1a5c686b674b96d784f6058afa17da771283e3500`.
This digest was measured from the official Linux x64 5.2.5 tarball, not on the
Windows install. Blender 5.2.4 is not qualified. On Linux 5.2.5 the native
basis, evaluated-asset, viewport presentation (software GL only), recipe and
object-slot probes passed (issue #2661); Windows install identity, Windows
probes and the installed-viewport engine probe remain pending.
The digest is SHA-256 of UTF-8 canonical JSON (`sort_keys=True`,
`separators=(",", ":")`, `ensure_ascii=False`) over the array of `{path, sha256}`
records for every exporter `*.py` file, sorted by relative POSIX path, with no
trailing newline. Exporter and packaging scripts reside under `5.2/scripts/addons_core/`.
Blender 5.1.0 and 5.2.4 are no longer qualified. Other versions
require qualification; a successful Linux CPU run does not qualify Linux Blender.

Run the native launchers with the host's Python, passing its Blender executable:

```sh
python probes/queue_blender.py --blender "$BLENDER_EXECUTABLE" --suite prop
python probes/queue_extension.py --blender "$BLENDER_EXECUTABLE"
```

These commands are relative to this directory and only describe a run by default.
Add `--execute-coordinated` to launch after reserving the native/GPU slot. Repeat
exports with `--suite plant` and `--suite character`. The extension launcher is
currently Windows-only; `--interactive` exercises its registered panel and captures
an owned window. Both launchers isolate preferences, temporary directories and
outputs, disable automatic scripts, bound CPU workers, set Python failure codes
and impose a 180-second child timeout. They do not install into ordinary user
preferences or attach to an existing Blender scene.

From WSL, `probes/run_native.py` coordinates the native launchers. It requires
`--python` with the Windows Python executable accessible from WSL, and `--blender`
with a Windows-native path except for the `service` suite. Suites are `prop`,
`plant`, `character`, `service`, `extension` and `extension_ui`. Host sandbox
permissions still apply. Native receipts go under ignored `probes/native-runs/`.

The mock extension starts an external Python worker. Point it to an isolated
fixture project containing `asset.json` copied from a generated
`schemas/asset.example.json`, select Python 3.11+, and use revision 1. Advance moves
a job by one phase; Open Preview displays metadata. File changes and extension
unload stop the worker. Blender data access stays on the main thread.

## Headless scripting traps

These were found while authoring and rendering scenes headless on Blender 5.1.2. Recheck any that matter on the qualified 5.2.5 profile.

1. In background mode, `bpy.ops.object.select_all` is cancelled, and `view_layer.objects` can contain `None`. Call `view_layer.update()`, then select with `obj.select_set()`.
2. A name used only on a rare path raises `NameError` only when that path runs. `tools/ci/test_undefined_names.py` rejects tracked Python that uses a global it never binds.
3. Judge UV collapse by the area share of degenerate triangles (at most 1%), and skip zero-area triangles. Never raise for a single triangle.
4. Importing a skinned glTF model adds a loose icosphere, which is the bone display shape. Exclude bone custom shapes, and meshes that are neither parented nor skinned.
5. Never write absolute asset paths. Resolve them relative to the output directory, or ship the assets alongside the output.
6. The compositor Glare node no longer has `glare_type`. Set `glare.inputs["Type"].default_value = "Fog Glow"` instead.
7. For multilayer EXR, set `media_type = "MULTI_LAYER_IMAGE"` before `file_format`. Set `media_type = "IMAGE"` before switching back to PNG.
8. Multilayer EXR output is multipart, with one part per pass, and the ambient occlusion pass is named `Ambient Occlusion`. Readers must walk every part.
9. Freestyle over dense scatter exhausted 62 GB of memory.
   - Put the subjects on a separate ink view layer, and Alpha Over its Freestyle pass.
   - Move objects out of the master collection into a child collection first.
10. Night HDRIs are usually floodlit photographs.
    - Use them for lighting only.
    - Camera and glossy rays get a procedural dark gradient with stars, selected through Light Path.
    - Check the visible sky by eye.

Acceptance checks for animated mechanisms must report every deviation, not just the first one.

## Mock contract boundaries

The four schema IDs are draft experiment identifiers. Required unknown schemas,
fields, profiles and components are refused. Components cannot execute. Optional
annotations are inert. Graph digesting excludes only root layout and is not a
language compiler; recipe examples do not execute scene edits or undo operations.

The worker uses an inherited pipe and unpredictable session token, with no network
listener. It permits at most 256 jobs and 4 MiB per snapshot, and accepts requests
up to 64 KiB. Source and dependency paths must remain within the fixture project.
The current generation changes only after validation. Cancelled, stale and failed
jobs retain the last valid generation; previews retain their selected generation.

Use trusted, disposable projects. The mock is not a daemon hardened against
concurrent hostile filesystem mutation. Windows uses a process-owned kernel mutex;
Linux uses flock. These locks do not coordinate a project shared simultaneously
between Windows and Linux, or different path aliases. Use one host and canonical
project path per session. Power-loss durability and production garbage collection
are outside this mock's contract.

## Compiled baseline readback

The standalone CPU evidence build is independent of the ordinary engine build.
Select the clean historical source through `LUMINUMBRA_AUTHOR_SOURCE`, then run:

```sh
python probes/build_tools.py --dependency-source "$DEPENDENCY_CACHE"
python probes/compiled_readback.py
python probes/summarize_native.py
```

The dependency cache must contain Git clones named `meshoptimizer-src`, `stb-src`
and `entt-src`. The builder copies them with `--no-hardlinks`, checks their pinned
commits and uses private `dependencies/`, `build/` and `install/` directories.
It never writes into the source checkout or the supplied cache. CMake, Ninja and a
C++20 compiler are required; readback also needs Pillow. Readback expects completed
native prop/plant/character exports and records actual compiled bounds, counts,
alpha coverage and animation palettes. Consolidation requires CPU, all native
suites and compiled receipts; inspect captures separately before claiming visual
acceptance. This evidence build is qualified on Linux only.
