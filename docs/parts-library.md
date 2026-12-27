# Atlas parts library

The Blender producer's kits, part libraries and lore are game content. They
belong to [luminumbra-game](https://github.com/d-addison/luminumbra-game), a
prop kit that covers every game asset, and ship as its versioned releases. The
engine keeps only this admission, fetch and verification tooling, the synthetic
`atlas-fixture-v1` kit and the reviewed pins, so it builds and runs with game
content absent ([boundary](engine-game-boundary.md)). Kits cross as exported
manifests and GLBs only; the generator stays with the private producer.
Published kits use the MIT licence. The [content plan](plans/world-content-layers.md)
defines the Atlas join and exporter qualification. Admission is a build and
test operation with no startup, simulation or save dependency.

## Stored inputs

Each version has a distinct key such as `atlas-v1.0.0`. Atlas manifests
use `kit_id` of `atlas` to match `data/common/atlas_content.json`. A standalone
prop kit has its own ID.

| Path | Reviewed contents |
| --- | --- |
| `parts-library/manifests/<key>.json` | Exact LF bytes of the closed `luminumbra.asset_kit.v1` or `luminumbra.asset_kit.v2` manifest |
| `parts-library/manifests/<key>.sound.json` | Optional producer bindings with a separate `part_sound` byte size and SHA-256 in `parts-library/pins.json` |
| `parts-library/bundles.json` | Per-key luminumbra-game release URL ending in `/releases/download/parts-<key>/<key>.zip`, byte size and SHA-256 |
| `parts-library/pins.json` | Independent `world_content_sha256` and a `members` map of relative names to byte sizes and SHA-256 values |

A ZIP contains only `manifest.json` and its GLBs, including nested producer
paths. Omit directory entries. Both the ZIP and the sum of member sizes must
fit the existing 512 MiB asset limit. Keep payloads out of Git and Git LFS.
The unpublished `atlas-fixture-v1` uses the same URL convention on the
engine repository; `parts_library.py` refuses any other host for either kind.
Its local source is generated from `test/fixtures/world_content/` without
network access.

## Export a static prop once {#parts-static-lods}

1. Keep the Blender LOD0 pass, material extras, split UV islands and atlas
   bake. Disable the LOD1–4 decimation, unwrap, bake and GLB export passes.
   Keep only the authored rows and measurements described in the
   [static prop contract](@ref prop-kit-generated-lods). To retain a custom
   level, export through that level and list each file in order from LOD0.
   An authored LOD4 must have 1 to 600 triangles across all draws and
   instances in the selected scene.
2. Validate each exported GLB and preview the generated meshes. Use an
   output directory outside the delivery. Run these commands from the
   engine root with the processor on the path and an existing `build/preview`
   directory.

   ```sh
   python3 -B tools/blender/validate_glb.py --profile kit export/parts/cup/lod0.glb
   asset_processor export/parts/cup/lod0.glb build/preview/cup.lmesh --kit --emit-lods
   python3 -B tools/assets/asset_kit.py export/manifest.json --glb-dir export \
     --materials data/common/physical_materials.json
   ```

   Single-file preview assumes there are no overrides. For mixed or fully
   authored chains use the manifest command below. Inspect boundaries and
   the shared atlas at each level. A refusal for a locked mesh requires
   topology changes or authored levels.
3. Package and pin the source as usual. For standalone static prop bundles,
   `world_content_sha256` holds `AssetKitDigest(manifest)`, the SHA-256 of the
   engine's compact key-sorted v2 document. Props obtain sound from physical
   materials and have no `part_sound` file. Keep the separate exact file pins.
   `parts_library.py admit` calls the native `LoadAssetKit` path, checks the
   compiled hashes, triangle counts, errors and material ranges and prints the
   compiled manifest. To keep the files, compile the verified snapshot into
   a fresh directory using the independently reviewed digest.

   ```sh
   python3 -B tools/assets/parts_library.py admit "$key" --archive "$zip" --offline --processor "$processor"
   asset_processor "$verified_dir" build/compiled-props --kit-manifest \
     "$world_content_sha256" data/common/physical_materials.json
   ```

   Check that `kit.lods.json` has five ordered rows per part and that
   `<id>.lod4.lmesh` contains at most 600 triangles. Generated rows carry
   `generator_version` 3, `max_deviation_m`, `error_ppm` and material draws.
   Authored rows carry `generated: false` and preserve any declared
   `max_deviation_m`. Keep the compiled meshes and manifest out of the producer ZIP.

## Part sounds

Keep the sound file beside the reviewed manifest, outside the ZIP and the
world content digest. A key without sound metadata omits both the file and
its pin. The `luminumbra.part_sound.v1` schema in
`docs/schemas/part-sound.v1.schema.json` uses the kit's `kit_id` and integer
material and acoustic versions. Both versions are currently 1. Supply one
binding per kit `sound_id`, shared across the part's visual levels. Surfaces
use `contact` and scatter uses `rustle`. The `event` must name a spatial event
with recording metadata in `data/audio/sfx_main.bank.json`. Several sound IDs
can share one event. The fixture uses existing footsteps and forest ambience
as stand-ins. Missing optional recordings leave the site silent.

After admission, callers pass the resolved binding, a stable site ID, visual
level, position and dynamic wetness to `IAudioManager::PlayPart`. A live site
keeps its handle and playback cursor across levels. Wetness damps gain
independently of optical roughness. Rustles loop on the ambient bus and
receive the current biome and weather response. Stop the handle when the
site leaves. Spatial playback admits up to 1,024 logical sources and connects
up to 64 to the stereo mix. Contacts, footsteps, warnings and events take
priority, then lower site IDs win ties. Other spatial calls use their handle
as the ID. A displaced loop can resume when capacity returns.

## Atlas surface and cover fixtures

Each of the nine scatter keys in `data/common/foliage/scatter_set.json`
has two rooted card shapes. These are hand-authored stand-ins. The kit GLBs
encode distance levels and do not count as producer variations. The selection
test checks all 18 shapes without changing key shares or candidate density.
The full-ring test counts submitted triangles and draws on both paths.

`test/fixtures/world_content/terrain_layers.json` records the approved material
bytes, texture and normal layers, scale and sound IDs for the five surfaces.
The Atlas tests compare all four roles per biome to the registry and the
admitted kit, then sample the shipped texture plates through the live and far
G-buffer paths. They use the existing calibrated plates pending delivery of
producer material samples. The fixture adds no runtime textures.

## Authoring plant stages {#parts-plant-growth}

Use the [plant stage manifest and budgets](@ref prop-kit-plant-growth)
for each scatter variant that has life stages. Start with its adult model
and leave its existing LOD rows on the part. Copy those rows to `adult`
inside `plant_growth.stages`. Export matching levels for `sprout`, `young`,
`old` and `dead`. Give every file its own inventory entry. Keep the root
at (0, 0, 0), +Y up, with the same page, slot order and wind channels.

For visible growth, paint `_GROWTH_ORDER` on all levels. Zero means present
at the start. Give every existing part zero, even where it has grown thicker
or longer. Raise the values on new growth from the root towards each tip.
Start each leaf after the point on the stem that supports it. Vertices
with value 1 appear last. Withering follows the same values backwards.
For a plant that has no authored order, set `grows` to `false` and omit the
stream. It still grows on screen, in order of height above the root.

A change of stage is growth and never a dissolve. The incoming model is the
only one drawn. Every point leaves the place its nearest point on the outgoing
model occupied and settles into its own, in the order of its value. The
client works out those start places, so the files carry nothing extra. There
is no dithered overlap and no cross-fade at a stage change. Distance
switches between detail levels keep their dither.

Preview each transition by hiding vertices above zero on the incoming
model, then compare what remains with the finished outgoing model from the
front and side. Check branches, gaps, attachment points and silhouette at
every LOD. A bounds warning means the part that exists at the start cannot
match the finished outgoing model within 25% under a single scale, or the
starting model is empty. Equal spans alone cannot establish the layout.
Prefer a change out of view when possible. The client plays a change only
within `plant_visual.life_stages.animate_within_m` of the camera and settles
farther ones at once.

Run `python3 tools/assets/asset_kit.py manifest.json --glb-dir KIT` with the
directory holding the pinned GLBs. Omitting `--glb-dir` checks the manifest
and inventory references alone. To compile one stage, give the processor
the manifest that declares the GLB. For example, from the engine root
with an existing output directory, run

```sh
asset_processor export/young.glb build/preview/young.lmesh --kit \
  --plant-manifest export/manifest.json
```

The input path relative to the manifest directory must name a stage LOD
and the input bytes must match its inventory digest. Add `--emit-lods` to
preview generated levels from a stage's LOD0. Plain `--kit` has no growth
declaration and refuses `_GROWTH_ORDER`. The parts library supplies the
manifest for each stage automatically. For bundles of static props and
staged plants, `--kit-manifest` checks the full inventory and compiles the
part's usual LOD rows, which describe the adult for a plant. The client
still draws the adult without a growth reveal.

For library materials pass `--matlib DIR SHA256 REGISTRY` to both `fetch`
and `admit`. For a standalone plant bundle with a pinned sound sidecar,
give `admit` the `world_content_kit_test` executable via `--checker` to
validate the scatter bindings against the sound bank.

## Living plant variants

The pinned `atlas-fixture-v1` shares `near.glb` and `far.glb` across scatter
parts. Both describe distance levels. Blender still needs to supply **18
silhouettes**, one grazed, one recovering and one healthy variant for each
of the six species below. Keep the root fixed across bands and preserve a
visible harvest cue on mature plants even when fully grazed. Reuse a single
patch rustle across bands and distance levels.

| Species | Fixture tint and rustle source |
| --- | --- |
| `frostberry` | `heath` |
| `maize` | `reed` |
| `moonpetal` | `flower` |
| `oak` | `fern` |
| `sungourd` | `scrub` |
| `wheat` | `tuft` |

The client uses procedural stand-ins from `plant_visual` in the selected
`scatter_set.json`. The [foliage pack](@ref optional-foliage-profiles)
supplies authored mappings. The engine palette maps two synthetic species. Each
`luminumbra.plant_visual.v1` row names a species and a cover profile.
Its three scale factors apply to the plant's current growth stage. Standing
biomass below 25% selects grazed, 25% to below 75% selects recovering, and
75% or more selects healthy. Set `plant_visual.enabled` to `false` before
world entry to compare against the original stage alone. Plants without
grazing state always use their original stage. The renderer reconstructs
the band from saved biomass where persistent plant identities are enabled.

The client admits up to 256 live plant changes per frame, including repeated
captures. Deferred plants use the latest snapshot when their turn comes.
For a biomass change alone, the client sends the root, scale and vertex range
to `plant_scale.comp`. It scales the original offsets, preserving harvest
colours and avoiding drift over repeated grazing cycles. Roster or growth
stage changes rebuild the batch. CPU composition also handles unavailable
compute resources. Rustle playback stays with the ground-cover patch.

`PlantVisualTest.SaturatedBandUpdatesStayWithinCpuBudget` measures 100 frames
of 256 band changes after warmup. The release limit is 0.15 ms at p95 for
snapshot selection through submission. The test records total time as well
as CPU time. On llvmpipe and softpipe only, the CPU figure excludes the
dispatch call that executes the shader in software.

## Game item render references

A game item links to a kit part through `render.model_id` in
`data/common/items/items.json`. The ID is `<kit key>:<part id>`, for example
`atlas-fixture-v1:fern`, using the versioned bundle key and the asset kit part
grammar. Each half is at most 64 bytes. Parsing refuses any other form.
Game admission (`ItemCatalogue::ValidateGameAdmission`) then resolves the
reference against `PinnedKitParts::LoadPartsLibrary`, which reads `pins.json` and
the reviewed `manifests/<key>.json`. That manifest must match the size and
SHA-256 recorded for the kit's `manifest.json` member. Admission refuses a
key without a recorded pin and a part ID that the pinned manifest lacks. It
needs no installed bundle. Admission without a parts library refuses every
render reference. The developer [kit browser](@ref developer-kit-browser)
uses the same join to place a selected prop.

An item can also carry optional fields. `sound` names its physical material, `fallback`
names how it looks while no model is installed, `food_milli` (1 to 1000) is the food that
eating it gives, in thousandths of a full stomach, and `stack` is how many of it share one
place of a pack or a container. See [Catalogue items](@ref prop-containers-items)
for the rules on tool wear, food storage and stacking.

## Session kit residency {#parts-kit-residency}

The client kit browser admits up to **16 kits**, **512 MiB per kit** and
**1 GiB total**. All three limits are inclusive. This leaves seven slots
after one culture kit for each of nine biomes, subject to the byte limits.
Each installed bundle key occupies one slot, including each independently
selectable bundle of a split kit. Missing installations consume no slots.

On a scan, `KitBrowser::Load` considers installed keys in ascending lexical
order. A kit that would exceed any limit gets a refusal naming the key, kit
ID and limit. It consumes no space, so a later, smaller kit may still fit.
There is no automatic eviction. Selecting a refused key leaves the displayed
part intact. An explicit reload replaces the list and clears the preview
only after a complete scan. Invalid pins abort the refresh and preserve the
previous list. Every scan rechecks member sizes and SHA-256 digests, including
the manifest and each GLB. Reinstalling the same pins requires identical bytes.

The reservation covers the following payloads before preview selection.

- Count the exact stored bytes of each GLB member once, including fracture
  meshes and every LOD. Several parts can reference the same member.
- Add four bytes per texel for every embedded PNG or KTX2 image at every
  mip through 1×1. Halve each dimension independently, rounding down with a
  minimum of one. This budgets the RGBA8 fallback even for compressed maps.
- For each distinct material library SHA-256 in the kit, add the full
  pinned array size, 12 bytes per texel per entry for the three RGBA layers.
  Sharing across kits earns no discount.

The [kit browser](@ref developer-kit-browser) reports attempted, loaded and
refused kits and bytes for the last completed scan. Peak kits and peak bytes
are independent high marks across scans in the session. Select a bundle for
its GLB and texture breakdown. These are admission reservations. They exclude
temporary validation buffers, metadata, driver allocations and draws retained
by the host after placement. The `KitBrowserModel` test exercises the
seventeenth request, byte boundaries and reload with identical pins.

## Kits in the playable world {#parts-world-kits}

A kit reaches the normal game as an installed asset pack. The client reads no other
location for it. At startup it lists the packs of `config/game-asset-packs.json` whose
`install_dir` is `game-assets/kits/<name>/<version>` and checks every file against its pin.

- A pack that is not installed is skipped. Generated plants, trees and rocks stay.
- A damaged pack, an unlisted file or content that does not match refuses world entry. The
  message names the pack and the fault, or the repair command.
- Plants and trees are drawings: the simulation never sees them. Kit rocks also block bodies
  and rays, so the host and every client need the same packs. Saves and world generation do
  not change. The collision hash changes only in columns with a kit rock.

A pack holds at most 1024 files and 512 MiB, packed and unpacked. No file is larger than
64 MiB. The pins of all packs share one 1 MiB file, about 250 bytes for each packed file.

It holds:

| Path | Content |
|---|---|
| `kit.json` | What the pack places. See below. |
| `library/` | `pins.json`, `bundles.json` and the fetched bundles, as in the parts library. |
| `installed/`, `cache/` | Compiled LODs from `prepare_kit_browser.py --world`. |
| Tree directories | One `canopy.json` with its meshes for each tree. See @ref parts-canopy. |

```json
{
  "schema": "luminumbra.world_kit.v1",
  "cover": {"bundle": "atlas-v2"},
  "canopy": {"bundle": "atlas-v2", "anchor": "raincomb",
             "trees": [{"directory": "trees/raincomb", "sha256": "<canopy.json sha256>"}]},
  "rocks": {"bundle": "rocks-v1", "parts": ["boulder", "geode"], "glow": []},
  "structures": {"bundle": "ruins-v1", "pieces": {
    "cairn": {"cairn": "cairn_shell"},
    "ruin": {"ruin_base": "ruin_floor", "ruin_pillar": "ruin_column",
             "ruin_wall": "ruin_course"}}}
}
```

Every role is optional, but a pack must name at least one. An unknown role is refused, so
that content for a later engine cannot vanish silently.

**Cover.** The bundle must have the `kit_id` that `data/common/atlas_content.json` names,
because the biome, density and slope rules select its anchors by id. A missing anchor keeps
its generated plant. The cards show every species variant. Near the camera, a share of the
cards also gets the part's real mesh. That needs a last LOD of at most 800 triangles, the
average budget of `ModelDetail.h`. A part without one stays on cards and logs a notice.

Cover can bring its own textures and leaf light, see @ref parts-cover-surface.

Near meshes sway in the same wind as grass and trees. A part with `_WIND` (trunk, branch,
flutter and phase, as in a canopy) uses its own weights. Without it, the engine derives them
from height: the root stands still and the top moves most. Give a stiff plant such as a cactus
an all-zero `_WIND`. A part with a glass slot stands still.

**Canopy.** One tree, or three to five variants of one species. `anchor` names the species
group in the bundle. The generated tree species keep their placement rules. The sound fields
are optional: leave out both for a silent tree. Trees can bring their own textures: add
`"surface": {"directory": "trees/surface", "sha256": "<surface.json sha256>"}`, see
@ref parts-canopy-surface. Without it, they wear the engine's bark and leaf textures. Render
`views.alpha` with the leaf cutout of the texture the tree wears. Startup compares the two. A
mismatch keeps the engine's trees and blocks world entry with the part, level and view.

All trees that are loaded share a limit of 24 draws. A variant takes one draw for each of its
meshes at each level, and one for the baked picture. Three variants with bark and leaves take
3 x (2 x 3 + 1) = 21. With separate branches they would take 30 and be refused. So join the
branches to the trunk and leave `branches` out of `roles`. The refusal names the number.

**Rocks.** Prop parts that replace one in four generated dressing rocks. They keep glass,
emission, subsurface and other finish classes, material library slots, LODs and variation.
The last LOD must have at most 800 triangles, or the pack is refused. An entry in `glow` is
a `luminumbra.emission.v1` profile without `masks` or `hum`. It turns the part's one
emissive texture into an authored light.

A rock blocks with its `prop.proxies`, turned and scaled with the model. Make them cover the
stone that is above ground. The rock stands on its lowest proxy, sunk by 8 percent of the
height of all proxies. Rigid bodies and rays use the exact proxies, with a hull rounded by at
most 5 cm. Characters use boxes: a box stays as it is, a sphere or capsule becomes a box of
equal ground area and height, and a hull becomes its bounding box. Build a slanted rock from
several small boxes. Around each character the nearest 64 solids count, game solids first.

Client and server compute the rocks from the world seed and the installed kits, so both need
the same kits. When two peers connect, a difference in the rock proxies refuses the connection
with "Rock content pack mismatch". A world saved with kit rocks records them in `rockKit` of
`world_info.json`; a dedicated server without a rock kit refuses to open it. Without a rock kit
on either side nothing changes. With one, no rock stands within 24 m of the terrain spawn.
Changed proxies move the solid rocks of existing worlds, so treat them as a new kit version.

**Structures.** Prop parts that enclose the stone of cairns and ruins. The world already
stamps that stone and places the sites, so a part changes the look only. The stone stays
solid and blocks bodies and rays; `prop.proxies` are not used here. The part origin is the
piece origin, in metres, with glTF axes, no turn and scale 1. Each LOD must reach at least
these limits, or the pack is refused:

| Type and piece | Stone boxes, X × Y × Z in metres |
| --- | --- |
| `cairn`, `cairn` | -1.5..1.5 × -0.5..0.5 × -1.5..1.5; -1.5..0.5 × 0.5..1.5 × -1.5..0.5; -0.5..0.5 × 1.5..3.5 × -0.5..0.5 |
| `ruin`, `ruin_base` | -2.5..2.5 × -0.5..0.5 × -2.5..2.5 |
| `ruin`, `ruin_pillar` | -0.5..0.5 × -0.5..3.5 × -0.5..0.5 |
| `ruin`, `ruin_wall` | -0.5..2.5 × -0.5..1.5 × -0.5..0.5 |

Go about 5 cm past each box, so that no stone shows through. The check compares the outer
bounds only, so review the inner steps by eye. The lower side is in the ground and may stay
open. The last LOD must have at most 800 triangles. A piece without a part keeps its plain
stone. A part disappears when somebody digs into its stone. Parts draw up to 220 m
away.

**Caves.** `caves` names the prop parts that may dress a surveyed opening. Without it the
engine uses its own stalagmites, stalactites, rubble and glowing growth.

```json
"caves": {"bundle": "caves-v1", "parts": [
  {"part": "drip_stone", "role": "floor", "attachment": "root"},
  {"part": "lumin_cluster", "role": "wall", "attachment": "root", "glow": {
     "schema": "luminumbra.emission.v1", "material_version": 1, "kit_id": "<bundle kit_id>",
     "part": "lumin_cluster", "material": "LuminCrystal", "linear_rgb": [0.2, 0.8, 0.6],
     "intensity": 3, "radius_m": 4, "aether_response": 1, "pulse_amplitude": 0.05,
     "pulse_hz": 0.2}}
]}
```

- `role` is `floor`, `ceiling` or `wall`. Each part is listed once, at most 64 parts.
- `attachment` names a prop socket. Its origin lands on the surveyed surface and its Y axis
  points away from the rock, so the part grows along +Y.
- Each part is a prop with a complete LOD chain within the visible triangle budget.
- A part that emits light needs `glow`, one glowing material in each level with an sRGB
  emissive texture, `material_id` `glass` and no `soil` slot. Do not give `masks` or `hum`.
- Keep parts small (about 0.8 m tall, 0.5 m wide). A part that would narrow the walking
  route is left out at that mount.
- Cave sounds are not part of this format yet.

**Props.** `props` names the prop parts that lie loose in the world, at most 64 over all packs.
Without it the engine places its own crate, barrel and pot.

```json
"props": {"bundle": "props-v1", "parts": ["crate_small", "clay_pot"]}
```

- A prop is a body of its `prop.proxies`, `mass_g` and `material_id`. Hulls become their
  bounding boxes. All proxies of a prop have the one material.
- Players carry up to 25 kg and drag up to 140 kg. Heavier props can only be knocked.
- Walking into a prop of up to 90 kg pushes it. A heavier one stands in the way like a rock
  while nobody holds it.
- Props rest on terrain and on kit rocks. They do not touch trees or placed structures, and
  neither does the player.
- The `density_kg_m3` of the physical material decides whether a prop floats: below 1000 it does.
- A prop with a `fracture` breaks into its break-stage pieces, at most 8, which share exactly
  its mass. Without one it never breaks. `prepare_kit_browser.py` compiles a mesh per piece.
  Pieces of a pack prepared before that are drawn as boxes until it is prepared again.
- The world seed places props in new worlds only. Untouched ones are not saved. Moved ones
  are, and joining players receive them. The host and every client need the same kits.

**Shadows.** On presets with tree shadows, kit rocks and plants within 40 m cast sun shadows
in the two near cascades, with the LOD the camera sees. They share the tree limit of 1,024
instances and 256 groups per cascade, and trees choose first. Alpha-mask materials cast
their cutout. Glass casts no solid shadow.

Prepare the compiled LODs before the pack is archived and pinned:

```sh
python3 -B tools/assets/prepare_kit_browser.py --world --library <pack>/library \
  --installed <pack>/installed --cache <pack>/cache --processor <asset_processor>
```

Each GLB takes about five files in the pack, and `acquire.py` accepts 1,024 files per pack.
`test/fixtures/world_content/world_kit.py` builds a complete small pack from code, and
`WorldKits` in CTest loads and places it.

## Fetch and test

From the checkout with a configured release tree, run

```sh
python3 -B tools/assets/parts_library.py fetch atlas-fixture-v1
python3 -B tools/assets/parts_library.py fetch atlas-fixture-v1 --offline
cmake --build --preset release --target world_content_kit_test --parallel 2
ctest --preset release -R '^WorldContentKit' --no-tests=error --output-on-failure
```

Omit the key to fetch every pinned kit. The tool checks `--cache` (default
`.asset-cache/`) for `<sha256>.zip`, then the read-only
`$LUMINUMBRA_DEPS_CACHE/parts-library/` if configured. A miss with `--offline`
fails unless an explicit `--archive` supplies the ZIP. Each hit is verified.
Extraction stages under `--root` (default `build/parts-library/`) and publishes
`<key>/<sha256>/` only after the exact inventory and hashes pass.

CTest runs the bundle controls and admits every kit. For Atlas it validates each distinct
GLB against the [kit GLB profile](@ref prop-kit-glb-profiles) with
`tools/blender/validate_glb.py --profile kit`, calls `LoadWorldContentKit` with the
shipping Atlas table, bindings and reviewed pin, then reads back the mesh and
any clips produced by `asset_processor` with `--kit`. No Blender installation is required.
For each pinned sound file, the checker joins the candidate to the shipping
bank and runs `PartAudio.*` against those bindings. The suite uses temporary
mono PCM and the null device at 48 kHz with 480 frames per callback. It
checks both ears on the first mix, LOD continuity, wetness, biome response,
overload in both submission orders, complete allocation-free callbacks,
missing clips and replay hashes with playback disabled.

## Kit turntables {#parts-kit-turntable}

On Linux, CTest runs `WorldContentKitAdmission` before `WorldContentKitTurntable`
on the same shard. The existing Linux GCC test evidence artifact includes
`test-artifacts/kit-turntables/<key>/` for each reviewed bundle. Open
`contact.png` to review the kit. Each part has four rows in manifest
order. The top two show neutral studio light at 15° and 45° elevation. The
bottom two repeat those views at dawn with the production sky LUT, direct
sun and sky ambient. Columns start at +Z and orbit toward +X in 45° steps.
The orthographic frame stays fixed around the transformed LOD0 bounds.
Backs and edges of single-sided cards can be empty. Follow a column down
to compare lighting on the same faces. Scan across a row to spot a broken
silhouette, a missing map or a highlight that sticks to the camera.

In the studio, metals reflect a neutral floor, bright ceiling and two fixed
softboxes. Rougher finishes spread the reflections. The renderer evaluates
the environment analytically, with no image files or random samples. The
`studio_reflections` field records which rig uses it. Dawn uses the production
`ComputeSkyAmbient` and `SurfaceSkyAmbient` functions at the equinox with
no lunar key. The flat specular probe uses its own light.

For a closer look, open `<part>/dawn-15-090.png` or another full 192 × 192
frame beside `<part>/part.json`. Compare matching views and renderer versions
across deliveries. The sidecar records the archive and manifest pins, LOD0
bounds, materials, light settings, GL renderer and each PNG digest.
For static v2 prop bundles, `lods` includes all five levels from the verified
compiler readback. A generated level lists its LOD0 material source in
`glb` and `sha256`. Its own `mesh_sha256` and `triangles` identify the
simplified mesh. Other bundles list their authored levels. Morph props
use the engine's default weights. Wind and response streams stay at rest.

| Measurement | Interpretation |
| --- | --- |
| `coverage` | Fraction of the image covered by depth or visible glass. Glass counts where any channel differs from the empty frame by more than one byte value. Each rig needs at least one view with 2% coverage. |
| `luminance` | Minimum, mean and maximum Rec. 709 weighted RGB after reversing the lighting pass's 2.2 gamma. |
| `saturation` | Minimum, mean and maximum HSV saturation in the delivered PNG. Both distributions exclude the background and are null for empty views. |
| Frame `specular_peak` | Brightest pre-grade specular contribution on the visible mesh. It can be zero for an individual angle. |
| `finish`, `draw_finish`, `texture_roles` | The declared class, the renderer's material model and the bound maps. Matte and painted finishes share `legacy`. The eye uses `clearcoat`. A missing draw response or map fails the gate. |
| Material `specular_peak` and `specular_off_axis` | Unit light at normal incidence and 60° off axis on a flat sample. The peak must exceed the off-axis value by 10%. When the factor or measured `sample_roughness` is at most 0.5, the peak must exceed four times that value. A matte dielectric peak above 0.18 also fails. |
| `glass_transmission_rgb` and `glass_rendered_delta` | Per-channel transmission from two backdrops and the largest visible change through the pane. The change must exceed 1/255. The probe also checks that glass leaves depth intact. |

The gate rejects inverted normals, non-finite inputs or lighting, missing
maps, magenta fallback pixels and surfaces at the shader's black floor.
The static path supports opaque, cutout and blended glass materials.
Meshopt deliveries use the kit decoder. For embedded KTX2 the static
compiler builds its mip chain from the selected map's decoded RGBA pixels.
Material-free fixture geometry gets a neutral matte finish. Repeated GLB
hashes reuse one capture within a kit.

To reproduce one kit on Linux with Mesa llvmpipe and Xvfb, run

```sh
cmake --build --preset release --target world_content_kit_test --parallel 2
python3 -I -B tools/assets/kit_turntable.py atlas-fixture-v1 \
  --renderer build/release/bin/kit_turntable --processor build/release/bin/asset_processor \
  --output build/release/test-artifacts/kit-turntables
ctest --preset release -R '^WorldContentKitTurntable' --no-tests=error --output-on-failure
```

Omit the bundle key for every pin. The standalone command compiles the LOD
chain itself. CTest reuses the admission report for the same canonical pin.
Run `python3 -I -B tools/assets/test_kit_turntable.py TurntableMetrics` for
the Python checks alone. The two rendering tests have the `software-gl` label.
`WorldContentKitTurntableControls` runs the renderer twice in fresh output
directories on the same compressed, textured v2 prop and compares every PNG,
the contact sheet and the sidecar byte for byte. Its `Turntable.test_finish_spheres`
control generates local spheres and checks the darkest studio view of each
polished conductor, including gold. It also measures neighbouring pixels at
the brushed pole and the change in slope across the subsurface terminator.

## Canopy qualification {#parts-canopy}

A tree uses a separate `luminumbra.canopy.v1` document and a reviewed SHA-256
of its exact bytes. The example is `test/fixtures/world_content/canopy.json`.
Keep this extension outside the closed kit ZIP. The content owner supplies
the pin, the admitted Atlas kit and its sound table to `Canopy::Compile`,
then passes the result to `RenderPipeline::set_canopy` before startup.
A binding covers one species and replaces geometry under the existing trunk,
branches and leaves placement and material keys. The engine's generated
trees stand until a replacement is supplied.

Sound is optional. A document with neither `sound_part` nor `sound_id` is a
silent tree and needs no sound table. A document with one of the two, or with
a binding that does not match the kit's sound table, is refused.

For each delivery the producer supplies the following inputs.

- Provide leaf-preserving GLBs for each role at levels 0 through 2 with
  common coordinates, root at local Y zero, compatible UVs, opacity and
  materials, and the corresponding proxy geometry. Validate the GLBs under
  the static profile and process each into `<role stem>_<level>.lmesh`.
  Record full-tree triangle counts and maximum deviation in metres.
  The mesh digest covers each role's vertex bytes followed by its 32-bit
  indices in trunk, branches, leaves order. Lum measures the indices again.
  The caps are 12,000, 6,000 and 2,000 triangles, followed by a single quad.
- Supply switch distances in metres, wind strength and a displacement
  bound. At 1080 rows and a 60° vertical field of view, multiply deviation
  by 540 times the square root of three and divide by switch distance.
  Allow at most two pixels, including the wind bound at the static quad.
- Supply `views.alpha` and its digest. Pack one unsigned byte per texel,
  lower-left row first, at the specified square grid and tile resolution.
  Use the full-sphere directions in `OctaImpostor.h`, a common orthographic
  square of side twice the given radius, and the declared centre. Each
  mesh bake must match every corresponding reference silhouette at IoU
  0.90 or higher. Lum also checks adjacent masks in both directions for
  overlap and projected displacement. The reference grid qualifies the
  meshes independently of the player's hardware. Runtime atlases use level 0
  and the [hardware tier](engine-guide.md). The 12 × 12 layout leaves eight
  clear pixels along the top and right edges of the 2048 px image.
- Optionally set `atlas.max_distance_m` to a positive distance in metres
  (default 3000). Use the same value for every variant of the species. The
  shorter of this distance and the hardware tier limit applies to the quad.
- Optionally supply a tree rustle recording, its bank event and the matching
  pinned part sound binding. Omit both sound members for a silent tree. One site keeps the same loop through all four levels.

The pinned Atlas kit supplies a fern rustle binding and two generic test
meshes. The canopy fixture borrows the binding, synthesizes PCM and builds
an asymmetric tree and independent ray-cast masks locally. Its switches at
28, 48 and 80 metres apply only to the fixture. Lum submits the nearer
mesh levels first, then one cropped quad per far tree. Position and UV
use the same crop, with a texel of filter margin. Run
`world_content_kit_test` for admission and playback and `canopy_render_test`
on software GL for bake, wind, history and submission checks. The latter
renders 16,000 trees from ground, aerial and oblique poses at 256 × 256.
It compares fragment shader invocations with the existing selector on the
same assets where pipeline statistics are available. Repeat qualification
with production inputs before enabling a replacement.

### Tree surfaces {#parts-canopy-surface}

`surface.json` gives the variants of one species their own textures:

```json
{
  "schema": "canopy_kit_surface.v1",
  "pages": [
    {"material": "bark_0",
     "base_color": {"path": "bark_color.ktx2", "sha256": "..."},
     "normal": {"path": "bark_normal.ktx2", "sha256": "..."},
     "orm": {"path": "bark_orm.ktx2", "sha256": "..."}},
    {"material": "leaves_0",
     "base_color": {"path": "leaves_color.ktx2", "sha256": "..."},
     "normal": {"path": "leaves_normal.ktx2", "sha256": "..."},
     "orm": {"path": "leaves_orm.ktx2", "sha256": "..."},
     "transmitted_light": 0.5, "transmitted_tint": [1.0, 0.9, 0.5]}
  ]
}
```

- `material` is the name of the GLB material: `trunk` or `bark`, `branches`, or `leaves`, with
  an optional number such as `leaves_0`. Each mesh takes exactly one page, and all variants
  share it. More pages for one mesh are refused, because each would add draws.
- Images are square KTX2 files with a full mip chain. The side is a power of two from 4 to
  2048. Textures repeat, so UVs may leave the range 0 to 1.
- `asset_processor --encode-ktx2 color` and `--encode-ktx2 orm` write BC7, which the engine
  uses as it is. Encode the normal map as Basis UASTC with a linear transfer function, which
  the engine turns into BC7. A 2048 page then takes about 17 MB of video memory. A BC5 normal
  map, as from `--encode-ktx2 normal`, works but is unpacked to 22 MB, 34 MB for the page. A
  GPU without BC7 needs 67 MB for each page.
- The alpha of `base_color` is the cutout, with a fixed threshold of 0.5 for the near mesh, its
  shadow and the far picture. The far picture applies it twice: to the texture when it is baked,
  and to the baked coverage when it is drawn. `alpha_test` and `double_sided` are optional, and
  default to true for leaves and false for wood.
- `transmitted_light` (0 to 1, default 0) is the share of light that crosses a leaf, and
  `transmitted_tint` (three values from 0 to 1, default white) its colour. The tint is
  linear RGB, not sRGB. A pixel's share is `transmitted_light` x `COLOR_0` alpha x cutout alpha.
  That share is lit from the far side in base colour x tint, the rest as usual. Values outside
  the range are refused.
- `COLOR_0` must be normalized unsigned bytes with four channels. Process every mesh that
  passes light with `asset_processor --leaf-light`, which keeps the alpha in the length of the
  normal. A page that passes light without such meshes is refused.

The far picture is baked from the same pages and keeps the same share. It has one tint and one
roughness for the leaves and one roughness for the wood. The share and tint have 32 steps. The
seasons still tint the leaves. Snow settles on them and stops the light that crosses. A refused
surface keeps the engine's trees and textures.

### Cover surfaces {#parts-cover-surface}

Ground cover from a kit is drawn as pairs of cards. Without a surface the cards are the
engine's drawn blades, which have no colour, normal or surface maps and let no light through.
A kit can give each cover part a surface instead. A part without a page keeps its drawn blades,
and a kit without a surface, such as every kit made before this field, draws as it did.

Add `"surface": {"directory": "cover/surface", "sha256": "<surface.json sha256>"}` to the
`cover` role of `kit.json`. The directory holds a `surface.json` in the same style as
@ref parts-canopy-surface:

```json
{
  "schema": "cover_kit_surface.v1",
  "pages": [
    {"part": "fern",
     "base_color": {"path": "fern_color.ktx2", "sha256": "..."},
     "normal": {"path": "fern_normal.ktx2", "sha256": "..."},
     "orm": {"path": "fern_orm.ktx2", "sha256": "..."},
     "transmitted_light": 0.5, "transmitted_tint": [0.8, 0.9, 0.3],
     "back_tint": [0.8, 0.9, 0.8], "thickness": "orm_alpha",
     "alpha_cutoff": 0.5, "double_sided": true}
  ]
}
```

- `part` is a scatter part of the same kit and appears once. The page is drawn on every card of
  that part, whatever the shape of its leaf or frond: the maps are laid over the card, whose
  root is the bottom edge of the image, and the cut-out alpha shapes it.
- At most 16 pages. Every image of every page is a square KTX2 file with a full mip chain, and
  all of them share one side, a power of two from 4 to 1024. An image is at most 8 MiB.
- `base_color` is sRGB and its alpha is the cut-out. It multiplies the colour of each plant, so
  the seasons and the wetness still change the plant. `normal` is a tangent-space normal in the
  OpenGL convention, laid over the card. `orm` holds occlusion in red, and roughness and
  metallic, which the cover shader carries but does not use. Occlusion darkens the ambient light
  of the card.
- Memory: one page is three images. With BC7 that is about three times side x side x 4/3 bytes,
  4 MiB at 1024 and 1 MiB at 512; 16 pages of 1024 are 64 MiB. A GPU without BC7 needs four
  times as much. The pack limits and the kit residency limits still apply, and the pages are
  counted as pinned texture memory. Use 512 or less for plants that fill a patch.
- Light through leaves follows the tree rules: `transmitted_light` (0 to 1, default 0) is the
  share of light that crosses the leaf, `transmitted_tint` (default white, linear RGB) its colour,
  and the share at a pixel is `transmitted_light` x thickness x cut-out alpha. With
  `"thickness": "orm_alpha"` the thickness is the alpha of the `orm` image, which needs
  `transmitted_light` above 0; without it the thickness is one. The light is lit from the far side
  with the same cosine as a canopy leaf, for the sun and for the moon. Settled snow stops it.
- The back of a card is the side that faces away from the eye. Its normal is flipped, so a
  leaf seen from behind is lit like one seen from the front. `back_tint` (default white, linear
  RGB) multiplies the colour there, for a paler underside. `"double_sided": false` hides the back.
- `alpha_cutoff` (0.05 to 0.95, default 0.5) is the edge of the cut-out. The shader sharpens
  the edge from the screen-space slope of the alpha, so a leaf does not thin out as it shrinks.
  The checker also measures plain RGBA8 images, and refuses one whose coverage in a mip of 8
  pixels or more differs from the full size by more than a fifth plus one percent of the image.
  A block-compressed image cannot be measured by the checker. Build its mips so that each keeps
  the coverage of the one above, as for tree leaves.
- Wind: near meshes use their `_WIND` weights. Cards use the root-to-tip weights of the
  variant, which the surface does not change.

The checker reads and checks the surface with
`asset_kit.py --cover-surface <directory> <surface.json sha256>`. A surface that fails to
transcode or upload at startup is logged and the cover keeps its drawn blades. The pages cost
three more samples a pixel, and a dense patch costs more than blades. Measure it on the graphics
card with `python3 tools/perf/cover_patch_cost.py --binary <build>/shader_scene_render_test
--output cover_patch_cost.json`. It runs the opt-in test `CoverScene.TheCostOfADensePatch` for
each card count (stacked on one spot, the worst case for overdraw), writes the milliseconds of a
frame of blades, of cards with a page and of the same cards lit from behind, and refuses a figure
from software GL. The script sets no limit; the numbers are for the owner to judge.

## Meshopt release candidates {#parts-meshopt}

Build `asset_processor` and use an admitted source key. The fixture is
generated locally on a cold cache. A different reviewed catalog can be
selected with `--library` and a pinned local ZIP with `--archive`.

```sh
python3 -I -B tools/assets/meshopt_bundle.py atlas-fixture-v1 build/candidate.zip \
  --processor build/release/bin/asset_processor
```

The tool verifies the source ZIP, every member and the committed manifest.
It copies growing stages and fracture meshes byte for byte and encodes
each other distinct part once. It updates the manifest's GLB digests,
validates and compiles the encoded parts and checks the resulting ZIP
against the reported member sizes and SHA-256 values. The JSON report also
gives the before and after byte counts and SHA-256 of the new ZIP. Keep
the original delivery. The tool creates a new file and never writes to the
catalog. Use a new key and review the new member, ZIP and world pins as
described below. Preserve any independent sound pin.

The [geometry contract](@ref prop-kit-meshopt) specifies attribute error
limits. The release encoder uses meshoptimizer 0.22, ordered accessors,
compact sorted JSON, fixed ZIP metadata and DEFLATE. The ordinary `pack`
command keeps the original stored ZIP format. Both formats pin the exact
stored ZIP and each complete member, including stream bytes, padding and
extras. On fetch, supply `--processor` or set `LUMINUMBRA_ASSET_PROCESSOR`
for compressed parts. Only the original pinned bytes enter the cache.
Decoding is temporary, including on a cache hit.

The reviewed catalog currently contains one synthetic kit. Its three
triangles illustrate the cost of the extension metadata. All counts below
are bytes, including the complete ZIP headers in the last column.

| `atlas-fixture-v1` | `far.glb` | `near.glb` | `manifest.json` | ZIP |
| --- | ---: | ---: | ---: | ---: |
| Reviewed original | 896 | 932 | 2,141 | 4,275 |
| Original geometry, compact manifest and DEFLATE | 896 | 932 | 1,852 | 1,448 |
| Quantized meshopt candidate, compact manifest and DEFLATE | 1,832 | 1,840 | 1,852 | 1,861 |

Packaging accounts for the saving on these two tiny parts. The
`WorldContentKitMeshopt` test separately checks that a 1,024-vertex grid
shrinks before ZIP compression and pins the entire fixture candidate ZIP
to SHA-256 `4c453d31b9f2e5985cdab5a4a94fc87df0e34e7fb9b32e13393ea833591149a6`.

For a prop-only v2 delivery, `world_content_sha256` holds the reviewed
`AssetKitDigest` of the canonical manifest. The checker uses `LoadAssetKit`
with the shipped physical material registry. A kit with biome bindings
continues to use the full Atlas projection. Use distinct GLBs for morph
and ordinary parts, even when two parts share a mesh.

## Publish a production version

1. Qualify the producer profile under #2246. Review the Atlas surface and
   scatter joins, sound IDs, LOD paths and individual byte hashes. Published
   parts use the repository's MIT licence (owner decision, 2026-12-15). Each
   part's producer record must name MIT and list any third-party input; a part
   with an input that MIT cannot cover is not published. Keep licence fields
   outside the closed v1 schema.
2. Stage exactly `manifest.json` and the GLBs in `build/producer/`. Use a new
   key for each delivery. From the repository root, package the bytes and
   copy the reviewed manifest.

   ```sh
   key=atlas-v1.0.0
   tool=tools/assets/parts_library.py
   python3 -B "$tool" pack build/producer "build/$key.zip"
   cp build/producer/manifest.json "parts-library/manifests/$key.json"
   ```

3. Follow the fixture entries. In `bundles.json` substitute the key in both
   URL positions and record the ZIP size and SHA-256 printed by `pack`.
   In `pins.json` transcribe the independently reviewed member measurements
   and world content digest. For sound deliveries, also copy the producer
   sound file and record its independently reviewed `part_sound` pin.
   The world content digest covers compact key-sorted UTF-8 JSON
   of `[atlas.schema, ordered_rows, bindings, approved_manifest]` with rows
   `[id, name, surface, vegetation.scatter]` in file order. Never take expected
   pins from the incoming manifest, failure output or CI. Admit the exact ZIP
   locally, even if the cache already holds a copy.

   ```sh
   python3 -B "$tool" admit "$key" --offline --archive "build/$key.zip" \
     --checker build/release/bin/world_content_kit_test \
     --processor build/release/bin/asset_processor
   ```

4. The orchestrator sets `revision` to the approved luminumbra-game commit
   SHA and puts the licence and attribution in `build/release-notes.md`.
   Publish the tested bytes as a luminumbra-game release, check the public
   download with an empty cache, then land all reviewed metadata changes
   in this repository together.

   ```sh
   gh release create "parts-$key" "build/$key.zip" -R d-addison/luminumbra-game \
     --target "$revision" \
     --latest=false --title "$key" --notes-file build/release-notes.md
   check=$(mktemp -d build/check.XXXXXX)
   LUMINUMBRA_DEPS_CACHE= python3 -B "$tool" fetch "$key" --cache "$check" --root "$check/tree"
   ctest --preset release -R '^WorldContentKit' --no-tests=error --output-on-failure
   ```

Retain earlier releases and their matching metadata for rollback. Never
overwrite a published asset or refresh pins automatically.

## Shared library handoff and release {#parts-matlib}

The [material and trim contract](@ref prop-kit-matlib) defines the exported
bytes, UVs and [catalogue targets](@ref prop-kit-matlib-catalogue). A library
is a separate release dependency. Keep every kit ZIP, its GLB pins and its
world content digest intact. No game library is pinned yet.

### Blender producer handoff

1. Deliver a directory containing only `matlib.json` and the named raw maps.
   Export RGB base colour in sRGB and normal, ORM and optional R height as
   non-colour data. Pack roughness into green, metallic into blue and AO into
   red. Check opposing tile edges at the authored repeat distance. For trims,
   review the full strip layout and a rail crossing the U seam. Supply sample
   measurements, intended physical and acoustic joins, MIT licence review,
   input attribution and exporter receipts outside the directory.
2. Once the manifest digest is reviewed, assign the reference and explicit
   class on **each** glTF material. Use the same material name as the prop's
   physical slot, or its default physical ID when no slot overrides it. Strip
   Blender's embedded images, PBR factors and unused material blocks. Export
   separate GLBs for legacy materials. Check all LODs and put the final GLB
   hashes in the kit manifest. Re-export any kit moving to another library pin.
3. Run the following checks with the reviewed digest in `pin` and
   `lib=build/producer-matlib`. Use the physical registry from the target
   engine, never a replacement supplied by the library. The GLB validator
   needs the sibling `tools/assets` and `tools/blender` modules for this profile.

   ```sh
   registry=data/common/physical_materials.json
   python3 -B tools/assets/matlib.py "$lib" "$pin" "$registry"
   python3 -B tools/blender/validate_glb.py --profile kit build/producer/part.glb \
     --matlib "$lib" "$pin" "$registry"
   python3 -B tools/assets/asset_kit.py build/producer/manifest.json \
     --glb-dir build/producer --materials "$registry" --matlib "$lib" "$pin"
   build/release/bin/asset_processor build/producer/part.glb build/part.lmesh \
     --kit --matlib "$lib" "$pin" "$registry"
   ```

   For the Atlas qualification command also append
   `--matlib "$lib" "$pin" "$registry"` to `parts_library.py admit`.
   Legacy parts retain the existing finish checks. For multi-material
   reduction, compile each primitive separately with `--primitive` before
   setting a triangle budget that would merge material ranges.

### Publish and acquire

1. Use a fresh numeric version, for example `version=1.0.0`, and set
   `key=matlib-v$version`. Stage the exact checked directory and run
   `python3 -B tools/assets/matlib.py "$lib" "$pin" "$registry" --pack "build/$key.tar.gz"`.
   The tool uses sorted, regular USTAR members and a fixed gzip header.
   Inspect the printed measurements against the independent review. Record
   the approved entry under `packs` in `config/game-asset-packs.json` using
   the versioned key. Set `required` to `true` only when the game needs the
   pack; binary packages then contain it. Keep `kind` equal to `luminumbra.matlib.v1`. Verify
   the archive and expanded sizes, URL, version, install directory and all
   member sizes and SHA-256 values including the manifest. Both sizes must
   fit 512 MiB. Never derive the expected pin from an incoming GLB.
2. Test the candidate with a clean cache before publishing. The reviewed
   `files` entry for `matlib.json` supplies the pin used throughout.

   ```sh
   check=$(mktemp -d build/matlib-check.XXXXXX)
   python3 -B tools/assets/acquire.py --pack "$key" --offline --archive "build/$key.tar.gz" \
     --root "$check" --cache "$check/cache"
   python3 -B tools/assets/matlib.py "$check/game-assets/matlib/$version" "$pin" "$registry"
   ```

3. The game release owner publishes the tested archive as the asset
   `matlib-v<version>.tar.gz` on the matching `matlib-v<version>` tag of
   luminumbra-game. Use the approved revision, attribution and release
   procedure above. Reacquire by key into a second empty cache, repeat
   qualification and land the reviewed pins together. Retain older
   generations for rollback. Keep production bytes out of the engine tree.

### Runtime and deterministic qualification

For a static library part, add `--emit-lods` to the single-file conversion
to generate LOD1 through LOD3 alongside the unchanged LOD0.

```sh
asset_processor part.glb build/preview/part.lmesh --kit --emit-lods \
  --matlib "$lib" "$pin" "$registry"
```

Distribute each LMSH, LMS5 or LMS6 library mesh with its own `.lmesh.matlib.json` companion,
including pairs such as `part.lod2.lmesh` and `part.lod2.lmesh.matlib.json`.
All levels share the library digest and ordered material and strip references.
Each `luminumbra.matlib.draws.v2` companion records its own mesh digest and
index counts after simplification and requires `base_color_space` to be
`"srgb"` (existing v1 companions use the same implicit sRGB convention as
the pinned source maps). Library LODs require an unmodified reference mesh,
so omit `--max-tris` and `--bake-wear`. Use a fresh output directory and
publish only a successful conversion.

For installed kits that use shared materials, supply the reviewed directory
and SHA-256 of its `matlib.json` when preparing the browser cache.

```sh
python3 -B tools/assets/prepare_kit_browser.py --processor build/release/bin/asset_processor \
  --matlib "$lib" "$pin"
```

One preparation run accepts one library generation alongside ordinary LODs.
The tool validates the physical slots against `data/common/physical_materials.json`
and stages the pack once under `matlib/<pin>` in the cache. Each linked LOD
keeps the native compiler's `part.lmesh` and `part.lmesh.matlib.json` together
under `parts/<GLB digest>/<companion digest>`. The companion binds the mesh
digest and ordered index ranges to material IDs and optional strips.

After checking the residency limits, the browser loads each pack once per
scan with `MaterialLibrary::Load`. It checks every linked LOD against the
installed, pinned GLB and resolves its range draws with `LoadPart`. Parts
sharing a GLB must each match its physical slots. A missing receipt, stale
companion, unknown entry, invalid strip or physical mismatch aborts the
refresh and preserves the previous list and preview. The `matlib.*` message
identifies the affected bundle and GLB. Restore the reviewed inputs, prepare
a fresh cache and reload the kits.

Preview and placement share immutable meshes and materials. `Resolve(id, strip)`
exposes the shared material, finish and physical ID. Draw submission does no
file I/O. The first use uploads two arrays per generation. Base colour retains
its original sRGB bytes in `GL_SRGB8_ALPHA8` so sampling decodes RGB to linear
light before filtering. Normal and ORM occupy consecutive `GL_RGBA8` layers
with linear height in normal alpha. Later draws reuse both resident arrays, and
a generation switch can require a new binding.

To reproduce offline with synthetic content, use a clean working directory
under `build` and the fixture-only pin in the `fixtures` section.

```sh
python3 -I -B tools/assets/make_matlib_seed.py build/seed-source --archive build/seed.tar.gz
python3 -I -B tools/assets/acquire.py --pack matlib-seed --offline --archive build/seed.tar.gz
python3 -I -B tools/assets/test_matlib.py --processor build/release/bin/asset_processor
```

With testing and `LUMINUMBRA_ENABLE_STATIC_PREVIEW` enabled on Linux, build
`matlib_render_test` and run `MaterialLibrarySoftwareGL` under CTest.
The test compiles a generated GLB, counts the driver's array uploads and
bindings for 16 parts and reads mean linear colour and roughness from the
production G-buffer under llvmpipe. A dark gradient checks linear sampling
precision directly from the bound array before G-buffer quantization. With Xvfb
available, build `kit_browser_test` and run `KitBrowserModel` and
`KitBrowserCapture` for the placement path. The capture compares a placed trim
strip against the same geometry with ordinary PBR factors. Coverage must match
exactly. Each covered pixel allows one 8-bit step for linear albedo and
roughness and two steps for display RGB. Disabling the placed draw's library
binding must break that match. A second scene renders two strips side by
side and checks that both share two texture uploads across repeated frames.
Repeat the producer and appearance checks on real art before promotion.
