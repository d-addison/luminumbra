# Prop kit contract {#prop-kit-contract}

This page is the producer-facing contract for placeable props: the physical
material registry, the `prop` part kind in the asset kit, and the GLB profiles that
admit glass, emission and static morph targets, plus the detail budgets and LOD
rules every kit mesh follows. It states what the engine validates today and,
separately, what the renderer draws today.

How an installed kit reaches the playable world, and what it must contain for that, is in
@ref parts-world-kits.

## Physical material registry {#prop-kit-physical-materials}

`data/common/physical_materials.json` (`luminumbra.physical_materials.v1`, schema in
`docs/schemas/physical-materials.v1.schema.json`) is the single source for how a
material behaves. A prop part names one material ID; everything below follows from it.

| Field | Meaning |
| --- | --- |
| `physics` | `friction`, `restitution` and `density_kg_m3`: Jolt body values and the mass derived from a volume |
| `audio` | `acoustic_class`, plus `footstep`, `impact` and `scrape` events, each with a documented `fallback` to an event that exists in `data/audio/sfx_main.bank.json` |
| `acoustics` | Three fixed bands (low 0 to 800 Hz, mid 800 to 8000 Hz, high 8000 to 24000 Hz) of `absorption`, `scattering` and `transmission` |
| `burn` | Seed for `CombustibleComponent`, or `flammable: false` |
| `wetness` | Darkening, roughness change and drying rate when wet |
| `break_energy_j` | Energy in joules above which the material breaks |
| `albedo_linear_luminance` | Linear albedo band, with a file-level `reference_sources` literature list |
| `transparent`, `translucency` | Whether the material is see-through, for glass-like materials |

The C++ registry (`Luminumbra::Materials::PhysicalMaterialRegistry`) loads strictly
and deterministically: unknown keys, out-of-range values, duplicate IDs and malformed
IDs are refused. `tools/assets/physical_materials.py` is the offline validator and
also checks that every fallback event exists in the audio bank.

`Systems::ApplyPhysicalMaterial` and `Systems::ApplyMassGrams`
(`src/luminumbra_common/systems/PhysicalMaterialBody.h`) copy friction, restitution
and mass onto `JPH::BodyCreationSettings`. The helpers are opt-in: a body that never
calls them keeps Jolt's defaults, so no existing body, hash or baseline changes.
Jolt combines a contact pair as `sqrt(f1 * f2)` for friction and `max(r1, r2)` for
restitution. The body does not store the material ID. A recipe that must survive a
save has to persist the ID itself and call the helpers again when it rebuilds the
body; that persistence belongs to the prop persistence work.

## Asset kit v2 and the prop kind {#prop-kit-v2}

`luminumbra.asset_kit.v2` (`docs/schemas/asset-kit.v2.schema.json`) adds the `prop`
part kind, [vegetation species](#prop-kit-variety) and an optional
`bundle {index, count}`. Version 1 is closed-field and
stays accepted unchanged, so an old engine refuses a v2 manifest cleanly instead of
misreading it. The ID regex `^[a-z][a-z0-9_]{0,63}$` is unchanged.

A prop part requires `id`, `kind`, `lods` and `prop`. Optional `detail_role` and
`detail_tier` select its [budgets](@ref prop-kit-detail-budgets). It has no `sound_id` (audio
comes from the material) and is exempt from biome binding. `prop` carries:

- `bench_frame` and `item_origin`. The frame is an origin plus orthonormal
  right-handed axes in metres, +Z the working direction and +Y up, within 100 m.
- `footprint`: 3 to 32 `(x, z)` vertices forming a simple polygon with positive
  area (counter-clockwise by shoelace sign), edges at least 1 mm. `contact_centroid`
  must lie inside the convex hull of the footprint. `support_normal` is a unit vector.
- `mass_g`: integer grams, 1 to 10 000 000.
- `material_id`, plus optional `material_slots` mapping GLB material names to
  material IDs (1 to 16 slots).
- Optional `variation` sets [per-instance appearance ranges](@ref prop-kit-variation)
  for the whole part, across its material slots and LODs.
- `proxies`: 1 to 8 collision proxies (box, sphere, capsule or convex hull). The cap
  matches the body controller's 8 structural shapes per body; with 16 held-volume
  casts that is at most 128 candidate pairs per held item. A hull has 4 to 32
  distinct, non-degenerate points. Boxes are axis aligned; capsules run along +Y.
- `sockets`: up to 16 named frames, taken from the 48 gameplay frames per held body.
- `fracture`: optional GLB key in the same kit, used by one part only and not a LOD.
  For `props/wall.glb`, ship `props/wall.fracture.json` in the same bundle.
  Pin the GLB in `glbs` and the sidecar in the top-level `fracture_sidecars` map.
  Each map uses the bundle-relative filename as key and the lowercase SHA-256 of
  the exact file bytes as value. Include exactly one sidecar per fracture GLB.
  Kits without fracture GLBs may omit the map. The loader checks both hashes,
  the sidecar's own `glb_sha256` and the fracture contract (`docs/destruction.md`).
- `container`: optional free object, at most 16 KiB canonical. Reserved here; the
  container owner defines its contents.
- `morph`: optional boolean, default false. A morph part's GLBs are validated with
  `validate_glb.py --profile morph` and may carry static morph targets; every other
  part uses the `kit` profile, which refuses them.

A kit can be split over up to 16 bundles. Each bundle is its own manifest with the
same `kit_id`; `LoadAssetKit` loads one and `MergeKitBundles` joins them.
`LoadWorldContentKit` refuses a split kit until it has been merged, because biome
binding needs every part. The loader takes a `KitLoadOptions` resolver for material
IDs, so a prop with no resolver is refused. `tools/assets/asset_kit.py` mirrors the
loader and its refusal messages; a parity test keeps them aligned.

## Shared variation sets {#prop-kit-variation-sets}

An optional variation sidecar (`docs/schemas/variation-set.v1.schema.json`) binds
names in several consumers to the same ordered pool of kit parts. Load it with
`WorldContentKit::loadVariationSets` after admitting the complete kit or merging
its bundles. It works with both asset kit versions. The sidecar is separate
from the manifest and its digest. Kits without it keep their existing choices.
A failed reload leaves the previous bindings intact.

```json
{
  "schema": "luminumbra.variation_set.v1",
  "kit_id": "atlas",
  "sets": [{
    "id": "understory",
    "pool": [{"part": "fern", "weight": 0.5}, {"part": "moss", "weight": 1.5}],
    "tint_ramp": [[0, 0.35, 0.15], [0.75, 1, 0.5]],
    "wear_range": [0, 1],
    "scale_range": [0.8, 1.2],
    "season_ramp": [0.5, 1, 0.75, 0]
  }],
  "bindings": {
    "cover": {"fern": "understory"},
    "canopy": {"fixture_oak": "understory"},
    "vignette_slots": {"bank_edge": "understory"},
    "loot": {"forage": "understory"},
    "soundscape": {"forest": "understory"}
  }
}
```

All four top-level keys and all fields of each set and pool entry are required.
Only the five binding groups shown above are allowed, each optional. All names
use the kit ID syntax. The kit ID must match. Duplicate JSON keys, extra fields,
unknown references and non-finite numbers fail admission.

| Field | Contract |
| --- | --- |
| `sets` | One or more sets with unique IDs |
| `pool` | One or more distinct kit part IDs in selection order. Relative weights are nonnegative with a finite, positive sum. Zero keeps the part in the pool but disables selection. |
| `tint_ramp` | Two linear RGB endpoints with channels in [0, 1] |
| `wear_range` | Minimum and maximum wear in [0, 1], in ascending order or equal |
| `scale_range` | Minimum and maximum scale multipliers in [0.01, 10], in ascending order or equal |
| `season_ramp` | Four intensity samples in [0, 1] in spring, summer, autumn, winter order |

Each binding maps a consumer key to a set ID. For example,
`kit.variations.vignetteSlots.at("bank_edge")`, `kit.variations.loot.at("forage")`
and `kit.variations.soundscape.at("forest")` share one immutable set.
Use `pool->select(seed).part` to resolve a part and look up its event in
`PartSounds` for a soundscape. Ramps are presentation metadata. Cosmetic picks
never consume simulation RNG, change inventory or enter authority hashes.

Pass the kit to `GroundCover::Compile` or `FoliagePass::load_scatter_set` to
bind cover profile keys. Each member needs a matching scatter profile and
approval in every biome that uses the key. The key keeps its density share.
The selected part supplies its own card variants, LOD count and rustle.
Canopy bindings use the tree's part name. They choose a rustle donor by site
across all LODs while retaining the tree's pinned meshes and impostor.

For a 64-bit seed take the high 53 bits of one SplitMix64 step, including
the initial increment, and divide by 2^53. Select the first cumulative weight
divided by the total that strictly exceeds this draw. Accumulate in file
order using binary64. In the example, seed 3 selects fern and seed 4 selects
moss. The offline mirror exposes `load_variation_sets` and `select_variation`.
Validate a sidecar with
`python3 -B tools/assets/asset_kit.py MANIFEST.json --variations SETS.json`.

### Ambient one-shots

The client reads `data/audio/soundscape.json` after loading the audio banks.
Its `variations` object uses the variation set format above. For the
`sfx_main` inventory each part names a spatial one-shot event. A kit host
can instead pass a resolver from part ID to `PartSounds` event to
`Soundscape::Load`.

Each `soundscape` binding has a `no_repeat` count. The scheduler excludes
that many recent events from the binding and renormalizes the remaining
weights in file order. Aliases of one event share the exclusion. The count
must be smaller than the number of distinct positive-weight events.
Zero permits repeats. Silent intervals leave the history intact.

Every four seconds of live play the client samples a nearby 2 m square.
The biome at that site selects a `pool` binding and an ecotope `channel`.
The client blends the biome's `day` and `night` probabilities with the bed
crossfade, then multiplies by the channel byte divided by 255. Channel 0
tracks vegetation away from rivers, 1 takes the greater of vegetation and
river influence, and 2 tracks exposed ground away from rivers. Unlisted
biomes stay silent. World replacement clears the timer and histories.

## Biome culture and ownership

Set `generation_params.biomes.culture_table` alongside `biomes.table` in a
world preset. Both paths and each culture's `kit` path are relative to the
runtime data directory. See `docs/schemas/culture-table.v1.schema.json`
and the two-biome example in `test/fixtures/world_content/cultures.json`.

Each binding assigns one culture key to an exact biome row name. Multiple
biomes can share a key. Unbound rows and unmatched columns are unrestricted.
The loader rejects ambiguous biome names, repeated bindings, unknown keys
and unresolved entries. An empty list grants no choices in that category.

* `structures` maps enabled pool names to piece names. The seeded grid stays
  fixed. Root and socket draws use eligible pieces in pool order. A missing
  type produces no site. A footprint crossing a culture boundary is skipped
  in full, including when only a socket attachment crosses.
* `props` names placed props or scatter parts from the referenced asset kit
  manifest. A nonempty list requires a kit. The ecotope compiler intersects
  each variation pool with the local kit and part list, preserving relative
  weights. Empty intersections emit no sites or influence fields.
* `items` names entries in `common/items/items.json`. Ground spawns check the
  local list before allocating an ID. Existing saved objects keep their state.

The preset captures the table, referenced manifests and any required item
catalogue with its other dependencies. Omit `culture_table` to keep the
original generation streams, preset identity and save format.

## Ecotope placement {#prop-kit-ecotopes}

A host opts in by passing JSON or `.luau` rule paths to `EcotopeRules::Load`.
Both produce documents following `docs/schemas/ecotope.v1.schema.json`.
Load the complete kit's variation sidecar first with
`Authoring::LoadVariationSets` on the server or
`WorldContentKit::loadVariationSets` on the client. Each rule names a set ID
in `pool`. The host classifies the referenced parts from the pinned kit.
Collision, loot, interaction and persistent parts require a `sim_data` file.
A `client_cosmetic` file can only select presentation parts.

### Authoring with Luau

Return one table per script. Use the JSON field names and dense lists starting at
index one. An empty table represents an empty list. `ecotope.file` supplies the
schema when omitted. `ecotope.rule` supplies empty lists for omitted `requires`,
`excludes`, `falloff` and `writes`. `ecotope.landmark` supplies empty lists for
omitted `protect`, `frame` and `attract`. All helpers return the table they update.

```luau
local logs = ecotope.rule {
    pass = 2, pool = "logs", attempts = 8, density = 0.75,
    writes = { "near:log" },
}
return ecotope.file {
    id = "deadwood", kit_id = "atlas", tier = "sim_data",
    ecotopes = {
        {
            id = "forest_floor", biome = "woodland", channel = 3,
            cultures = { "forest" }, rules = { logs },
        },
    },
}
```

Use numeric `for` loops to generate lists. The sandbox rejects generic iteration
and all globals except the read-only `ecotope` table. It opens no libraries and
provides no clock, I/O or gameplay bindings. For a repeatable draw in `[0, 1)`,
pass two unsigned 32-bit integers to `ecotope.random(seed, index)`. Each file
gets a fresh VM with a 2 MiB allocation limit and 200,000 instruction steps.
Source and generated JSON are each limited to 64 KiB per file.

Admission runs each script once and checks the combined rule set, including
cross-file dependencies. Package the JSON returned by `canonicalFiles()` in
file ID order. Pass these strings to `EcotopeRules::Compile` to admit a shipped
pack without executing Luau. Placement retains no script or VM.

### Placement and identity

The host supplies a frozen sampler for the centre of each 2 m square. Use
the local `BiomeTable` ID and eight byte weights. Pass the world's captured
biome table to the compiler so it resolves the culture by name. Without a
culture table the sampler supplies the culture ID. An ecotope matches the
named biome and any listed culture. An empty culture list matches
all cultures. Multiply each rule's density by the selected channel divided by
255. The scheduler assigns ordinals separately per tier in file ID and array
order. The world seed, file revision, signed cell and ordinal determine each
candidate. File revisions include the canonical JSON bytes and the ordered
part IDs and weights of the referenced sets, plus any culture-filtered choices.
Canonical JSON sorts object keys, preserves list order, omits whitespace and
writes integral densities as `0` or `1`. Repacking older files whose original
bytes differed from this encoding changes their revisions and can change
generated sites.

| Pass | Content |
| --- | --- |
| 0 | Authored landmark or scene at the specified XZ sample centre |
| 1 | Structures, roads and rivers |
| 2 | Trees and logs |
| 3 | Vignettes |
| 4 | Dependents such as mushrooms and trash |
| 5 | Client ground cover |

Each accepted site stamps its `writes` for later passes. A `requires` entry
needs a source within the radius. An `excludes` entry rejects that proximity.
Use a pool reference for exact tests up to the 32 m halo. Use a field for
longer distances or for linear `falloff` multipliers. Missing sources give
zero falloff weight and fail requirements. For example, see the log and
mushroom rules in `test/fixtures/world_content/ecotope.json`.

The five R8 channels share a 4 m grid (312,500 bytes per square kilometre).
Each texel stores a nearby source offset or a rounded distance. Reads take
constant time. Conservative bounds can reject borderline sites. Direct
pool tests use up to eight bits per 2 m sample. Schedule windows of at most
64 by 64 cells including dependency padding. All files together get 64
attempts per 32 m cell. Call `step()` until `done()` for at most eight cell
visits and 512 attempts per call.

Use `authorityIdentity` with the host's base mod packages. Only simulation
files enter the solver. The server stages accepted sites into prop deltas
with `EcotopeAuthoritySite::stage` after resolving support height. Pass
frozen server sites covering `clientSourceWindow` to `client` when cosmetic
rules depend on them. Send the finished client result to
`FoliagePass::load_scatter_set` for shared CPU and compute placement. An
active cover pass replaces scatter for the supplied snapshot, even when
it emits no sites. Empty rule lists leave existing scatter and identity
unchanged.

### Landmark protect, frame and attract volumes {#prop-kit-landmark-volumes}

Any `luminumbra.ecotope.v1` file may declare an optional top-level `landmarks`
array (up to 64 unique landmark IDs across the admitted rule set). A file with
non-empty `landmarks` may leave `ecotopes` empty so sightline volumes can be
layered or removed without editing scatter rules. Pass 0 authored landmarks and
scenes always take precedence and are never rejected or thinned by landmark
volumes.

Each landmark declares three lists:

- `protect`: radius volumes (`center`, `radius_m`, `max_height_m`) and vista
  cones (`eye`, `landmark`, `slope`, `max_height_m`). Any non-authored scatter
  taller than `max_height_m` inside a protect volume is rejected before
  stamping influence fields. Pass an optional `EcotopeRules::Measure` callback
  to supply part heights and prop-kit v2 exclusions; derive conservative
  yaw-invariant footprint radii from a prop's `footprint` and
  `contact_centroid` with `EcotopePartBounds::FromPropFootprint`. Authority
  props (`sim_data`) expand protect volumes by their scaled footprint radius.
  Unmeasured parts conservatively count as tall inside protect volumes.
- `frame`: vista cones (`eye`, `landmark`, `slope`). Non-authored scatter that
  is not driven by an attract requirement has its density multiplied by
  `lateral_distance / (along_distance * slope)`, clamped to `[0, 1]`, taking
  the minimum across overlapping cones so density falls monotonically toward
  the vista.
- `attract`: piecewise-linear splines (`spline` of 2 to 64 distinct consecutive
  XZ waypoints toward the landmark, plus `distance_m` up to 120 m). Rules
  consume attract fields with `{"field": "attract:landmark", "radius_m": ...}`
  in `requires`, `excludes` or `falloff`, with an optional `"landmark"` ID
  filter. Exact Euclidean point-to-spline distance is evaluated against
  `min(radius_m, distance_m)`. `attract:landmark` cannot be written in `writes`.

Tier isolation matches rule passes: `sim_data` landmarks enter
`authorityIdentity` and apply to both server and client passes, whereas
`client_cosmetic` landmarks apply only to client passes and cannot be referenced
by `sim_data` rules.

### Preview a region {#prop-kit-ecotope-preview}

Open the developer console, run `widget show assets.kits` and select
**World preview**. The default scene is
`test/fixtures/world_content/ecotope_preview.json`. It brings its own
biome table, variation pools and part classifications. You can preview it
without loading a world or fetching kit bundles.

Drag **Seed** or step through adjacent seeds. **Cell XZ** sets the minimum
corner of a four by four cell region. **Top-down** fits all 128 metres on
each axis. **Walk** places the eye 1.65 metres above a flat plane. Move
with **East** and **South** and turn with **Heading**. Zero faces north
(negative Z). The markers show placement centres. Hover for the part, rule,
tier and world coordinates. The look-dev rigs tint the sky and ground while
the rule colours stay fixed.

Use **Solo** to isolate a rule, pass, field or ecotope. A field includes
both writers and readers. Unchecking a layer hides all its sites, so hiding
logs still lets you inspect the mushrooms that depend on them. Rule labels
give the file ID, ecotope ID, zero-based rule index and pool. The preview
polls the listed rule files every quarter second. A rejected edit leaves
the last good footprint visible and reports the error until the next valid
edit.

To preview your own rules, copy the scene, supply the kit's part tiers,
and set the biome, culture and eight channel weights for the uniform sample.
Paths in the scene resolve relative to its directory. Enter the scene path
and choose **Open scene**. Reopen after changing the inventory, sample,
biome table, pools or list of files. Hosts with spatially varying samples
can pass their frozen sampler directly in `EcotopePreviewInput`.

With `LUMINUMBRA_ENABLE_PREFAB_RUNTIME=ON`, inspect the same default region
without a graphics context. The JSON report includes the world seed, every
site's integer XZ coordinates, selected part and variation seed.

```sh
luminumbra_prefab_inspect --ecotope test/fixtures/world_content/ecotope_preview.json --seed 17
```

## Story vignettes {#prop-kit-vignettes}

The static prefab service turns `slot:<pool>` empties into a
`luminumbra.vignette.v1` sidecar. See `tools/blender/authoring/service/PREFABS.md`
for Blender settings and `docs/schemas/vignette.v1.schema.json` for fields.
Use `Content::LoadVariationSets` with the server's kit part lookup or
`WorldContentKit::variations` on a client. Pass the resulting sets, the same
culture tags and the sidecar bytes from `PrefabAsset::vignette_json()` to
`Props::Vignette::Load`. Omit the call for prefabs without a sidecar.

Each slot names a weighted `vignette_slots` binding. Optional `part_cultures`
maps part IDs to lists of eligible tags. An untagged part is universal.
For example, `{"basket":["hill","coast"]}` permits a basket in either culture.
Admission removes ineligible and zero-weight parts, then normalizes the
remaining weights. Every slot must retain at least two choices. Slot IDs
must be unique. Supply either an inclusive `count` range or a `probability`
of placing one piece. The sum of maximum counts must fit one 64-piece delta.

A site names a world seed, nonzero rule revision, signed 32 m cell and
candidate ordinal. Position is relative to the cell centre. Supply a frozen
support query in world millimetres. Ground and surface queries receive the
jittered horizontal position. A socket query uses the slot ID to resolve
the authored anchor before jitter. An absent anchor skips that copy.
Each piece carries its trace stamps, optional loot binding and five normalized
story values packed as bytes. Story defaults and jitter radii start at zero.
Jitter is symmetric and the result is clamped to the unit interval.

For the opt-in prop profile, negotiate `kStoryCapability` and include authority
recipes in the placement baseline. On the server, `place` applies generated
roots to `Props::State` and returns the delta for `Props::Apply` on replicas.
Use `Compact` and `Resolve` for saves and late joins. Read the live pieces
with `authority`. Each copy retains its original site and persistent ID
after movement. Terminal site records prevent respawn. All interactive
and loot slots must use `authority`. Each client calls `cosmetics` locally
with the same immutable content and site. Cosmetic pieces never allocate
persistent IDs or contribute to the delta or checkpoint.

Equal-weight slots can opt into a spatial cycle. Set `vignette_row_step`
on the collection and `cycle_stride` on each participating empty. The
cycle uses the cell's X coordinate plus `row_step` times Z, a common seeded
offset, and a separate rotation per slot. The quotient by each stride
selects a digit modulo its pool size. The camp in
`test/fixtures/world_content/vignette.json` uses strides 1, 3, 9, 27 and
81 for 243 combinations. With row step 18 the closest repeated combination
is separated by 9 cells on one axis and 13 on the other, over 500 m.
This spacing applies to the declared pools at a fixed candidate ordinal.
Ordinary weighted draws have no minimum repeat distance.

### Linked storylines along attract splines

Vignettes can opt into an ordered narrative chain by adding a closed
`storyline` block to `luminumbra.vignette.v1` with `story_seed`, contiguous
zero-based `order` (`0..63`), optional explicit `previous` and `next` vignette
IDs, outgoing `trace_stamps`, and optional shared `story` / `story_jitter`
channels. Pass the loaded vignettes to `Props::Storyline::Link`, which refuses
mismatched `kit_id` or `story_seed`, gaps or duplicates in `order`, self-links,
unknown or out-of-order `previous`/`next` targets, trailing `next` or
`trace_stamps` on the terminal vignette, and conflicting shared story channel
values.

`Storyline::plan`, `cosmetics`, `traceStamps`, `place`, and `authority` take an
ordered attract spline of world XZ points in metres (such as the output of
`Rendering::LandmarkVolumes::attract`). Linked vignettes are placed at strictly
increasing arc lengths along the spline, with outgoing `trace_stamps` sampled
between consecutive vignettes and forwarded to `Client::TraceEvents::apply_storyline_stamps`
on the client. Shared story channels are sampled once per storyline site so
every vignette and trace stamp in the chain carries consistent story state
(for example, a burnt camp links to a burnt wreck). Authority slots remain
server-placed via transactional prop deltas (`Props::Apply`, `Compact`,
`Resolve`) while cosmetic slots and trace stamps stay client-local.

## Static prop LODs {#prop-kit-generated-lods}

A standalone v2 static prop kit can ship **LOD0 only**. Generation runs at
admission. Each prop resolves to five mesh files. This profile covers
rigid triangle geometry. Keep the existing authored paths for skinned or
morph pieces, rig sidecars and canopy kits.

### Producer delivery

In the pinned `manifest.json`, set `parts[i].lods` to the authored levels
only, in order from zero. This example shows the field for a single bake.

```json
{"lods": [{"level": 0, "glb": "parts/cup/lod0.glb"}]}
```

For an authored LOD1 append `{"level": 1, "glb": "parts/cup/lod1.glb"}`.
Levels must stay contiguous. An entry always wins, including its own UVs,
materials and atlases. The compiler fills the remaining suffix on
the LOD0 atlas. Its first generated level comes from LOD0 and each subsequent
level comes from the previous generated mesh. Four entries generate just
LOD4. Five entries disable generation.
An authored LOD4 must contain 1 to 600 indexed triangles in the selected
scene, counting each instance of a mesh. A missing, unpinned or invalid
authored file fails admission. Never list placeholder files or generated
rows in the delivery. Remove omitted GLBs from the bundle, `glbs` and member
pins unless another part uses them. Re-pin the changed manifest and archive.

| Producer measurement | Authored level | Omitted level |
| --- | --- | --- |
| Triangle count and budget | Keep the measured count and approved budget | Omit both. Admission measures compiled indices and applies the table below |
| UV atlas, resolution and measured texel density | Keep the level's own maps and measurements | Omit the bake, atlas and density fields. Sample the LOD0 material and atlas mip chain |
| Finish class and limits | Keep each material's `extras.luminumbra_material_class` and the level's finish checks | Omit per-level finish records. Inherit the validated LOD0 material |
| Geometric error and generator version | Optional `max_deviation_m` | The engine writes `max_deviation_m`, `error_ppm` and `generator_version` |

These measurements in the producer's bake report stay outside the closed
`luminumbra.asset_kit.v2` input. Each LOD row requires `level` and `glb` and
may include [`max_deviation_m`](@ref prop-kit-lod-error). This leaves
`prop`, sockets, physical material IDs and fracture files unchanged.
The [finish limits](@ref prop-kit-finish) still apply to the retained bake,
including the per-image pixel cap. See the [export steps](@ref parts-static-lods).

### Generator version 3

| Generated level | Triangle limit per part | Projected diameter at nominal switch |
| --- | --- | --- |
| 1 | 60% | 200 px |
| 2 | 35% | 100 px |
| 3 | 20% | 50 px |
| 4 | 600 triangles | 25 px |

Count indexed triangles over the selected scene including repeated instances.
Percentages refer to LOD0. Round down with a minimum of one triangle.
The limits apply to the sum of all draws. A locked island can use triangles
that another draw saves. Adjacent levels can be identical.

Let `D` be twice the bounding sphere radius in the LOD0 mesh header, in
metres. At a projected diameter of `S` pixels, one pixel corresponds to
`D / S` metres. Simplify to that cumulative error target, keeping at least
one triangle per draw. If the triangle limit or a declared deviation
prevents a one-pixel result, ordinary placed props may retry up to
`2 × D / S`. Held items and hero props have a hard one-pixel limit.
Single-file preview assumes an ordinary placed prop.

Weld identical positions, normals, selected UVs and wind bytes per draw
before finding boundaries. Split indexed vertices at UV seams. The compiler
locks open borders and both endpoints of every unpaired directed edge,
including UV and material seams. It verifies the directed edges after
simplification and retains the original vertex attributes. The pinned
meshoptimizer 0.22 simplifier uses absolute error with weights of 1 for
normal components and 10 for UV components.

Measure geometric deviation separately from the weighted collapse cost.
For each draw, sample vertices, edge midpoints and face centres against
the nearest point on the other surface in both directions. Sum the maximum
sample distance of each accepted step along that draw's chain. The part
records the largest cumulative draw error, with the last declared authored
deviation as a lower bound. Sampling estimates the maximum surface distance
and can miss extrema between samples. A changed boundary, excess error or
excess triangle count refuses the chain. Adjust the topology or supply the
affected levels as authored GLBs.

### Compiled kit manifest

`kit.lods.json` is a derived build artifact, separate from the immutable
source inventory. Its fields are `schema` (`luminumbra.kit_lods.v1`),
`kit_id`, `asset_kit_sha256` (the reviewed canonical source digest) and
`parts`, a map from part ID to five ordered rows. Every row contains
`level`, `mesh`, `sha256` of the compiled bytes, `triangles`, `generated`
(boolean) and `material_glb` (the original GLB key for the level's material
and atlas). An authored row copies `max_deviation_m` when declared.
A generated row references the LOD0 GLB and adds integer `generator_version`
(3), nonnegative `max_deviation_m`, integer `error_ppm` (the deviation divided
by `D` and rounded up to parts per million) and ordered `draws`. Each draw
gives its LOD0 `material` index (−1 for the default) and exclusive cumulative
`index_end` in the compiled index buffer. No generator fields appear on an
authored row.

The base file is `<id>.lmesh`. Levels 1 through 4 use `<id>.lodN.lmesh`.
The static draw pass selects LOD3 at 620 world units and LOD4 at 960. If
`<id>.lod4.lmesh` is unavailable it tries LOD3 through LOD0 in that order.
Tree atlas handover keeps its own thresholds. The file-based impostor bake
uses LOD3 where available and the base mesh for older tree packs. Canopy
kits keep their three qualified mesh levels and their full-detail atlas bake.
The rendering limits [below](@ref prop-kit-renderer-status) still apply.

## GLB profiles {#prop-kit-glb-profiles}

Use `python3 -B tools/blender/validate_glb.py --profile kit part.glb` before
`asset_processor part.glb part.lmesh --kit`. For a morph part use `--profile morph`
and a `.lmorph` output with `--kit`. The parts library selects kit validation and
conversion for each GLB. For ordinary meshes omit both switches.

All profiles require the exact `TEXCOORD_n` named by `baseColorTexture.texCoord`,
defaulting to `TEXCOORD_0` even without a base colour texture. Bake static poses
and remove all animation clips from static parts. Skinned parts can carry clips.

### Compressed kit geometry {#prop-kit-meshopt}

Keep stages with `grows: true` uncompressed in one embedded GLB buffer.
The release bundle tool copies these members byte for byte. The following
compression rules apply to other kit geometry.

The `kit` and `morph` profiles accept `EXT_meshopt_compression` and
`KHR_mesh_quantization`. Declare both in `extensionsUsed` when using both.
Quantization must also appear in `extensionsRequired`. Put all stored bytes
in GLB buffer 0. A second, URI-free buffer can describe the decoded space
only when compression is required. Only compressed views may reference it.
An embedded fallback in buffer 0 is also allowed. The compressed stream
always wins and a decode error refuses the part.

Use `ATTRIBUTES` for vertex streams and `INDICES` or `TRIANGLES` for 16-bit
or 32-bit indices. Omit `filter` or use `NONE`. The stream must fit buffer 0
and decode to exactly `count * byteStride` bytes. Keep the expanded GLB,
including the stored data, unpacked views and float copies, within 512 MiB
and respect the existing 256 MiB morph limit. Use dense, four-byte-aligned
vertex records. Positions and UVs admit signed and unsigned bytes and shorts,
normalized or raw. Normals and tangents require normalized signed integers
or floats. Morph deltas stay dense float VEC3s.

The release encoder rounds to the nearest 16-bit normalized integer, with
ties away from zero and zero-filled padding. These are maximum absolute
errors per component against the source float32 accessor after decoding to
float32, before node transforms and normal renormalization.

| Attribute | Encoding | Maximum error |
| --- | --- | --- |
| POSITION | UNORM16 in [0, 1], otherwise SNORM16 in [-1, 1] | 0.0000077 m unsigned, 0.0000153 m signed in mesh space |
| NORMAL | SNORM16 in [-1, 1] | 0.0000153 |
| TANGENT including handedness | SNORM16 in [-1, 1] | 0.0000153 |
| TEXCOORD_n | UNORM16 in [0, 1], otherwise SNORM16 in [-1, 1] | 0.0000077 unsigned, 0.0000153 signed |
| Triangle indices, skin data, morph deltas and other attributes | Lossless | 0 |

A component outside the listed domains keeps that entire accessor in
float32 with zero error. This preserves tiled UVs and avoids changing node
transforms, sockets or inverse binds. The index sequence codec preserves
corner order. Images and material declarations stay with the part.

Set `LUMINUMBRA_ASSET_PROCESSOR` to the built `asset_processor` executable or
put it on PATH when running `tools/blender/validate_glb.py --profile kit`
or `--profile morph` on an encoded file. The validator calls the same native
decoder as `asset_processor part.glb part.lmesh --kit`. Both run the normal
geometry and material checks on decoded data, including texture coverage
with decoded UVs. Ordinary validation stays standalone. See the
[release procedure](@ref parts-meshopt) for packing and pins.

### Surface finishes {#prop-kit-finish}

Declare each surface class in the part's GLB at
`materials[i].extras.luminumbra_material_class` on every LOD. A part may combine
classes. For example, a painted hinge can use the following material.

```json
{
  "name": "hinge",
  "extras": {"luminumbra_material_class": "painted_worn_metal"},
  "pbrMetallicRoughness": {
    "baseColorFactor": [0.45, 0.45, 0.45, 1],
    "metallicFactor": 1,
    "roughnessFactor": 0.6
  }
}
```

A missing class means `matte_dielectric` for wood, stone, plaster, earth, cloth,
foliage, bone, leather and other non-glass surfaces. A glass name still selects
`glass`. An explicit glass class needs a matching glass name. Unknown classes or
one failing material refuse the whole part. Emission is an additional property
of the chosen surface and keeps the emission checks below. The physical
`material_id` and kit manifest are unchanged.

The ranges below are inclusive authoring limits. In the roughness column
`a–b / c` means median in [a,b] and fifth percentile at least c. Y is linear
base luminance, including textures. These bands separate diffuse reflectors,
bright conductor reflectance and dark pupils or joints. They are guardrails for authoring. Compare the reflectance sources
in `data/common/physical_materials.json`. A class never assigns a terrain ID.

| Class and intent | Metallic | Effective roughness | Y | Allowed material extensions and rendering |
| --- | --- | --- | --- | --- |
| `matte_dielectric` for dry wood, earth and stone | 0, texture blue p99 ≤ 0.05 | 0.65–1 / 0.50 | 0.03–0.80 | Optional specular factor ≤ 0.5 when present. Existing base GGX |
| `painted_worn_metal` for exposed patches under paint | 0–1 | 0.45–1 / 0.30 | ≥ 0.35 where effective metallic > 0.5 | Optional specular and sheen. Existing metallic blend |
| `glass` for transparent shells | Glass rules below | Exempt | Exempt | Legacy specular, sheen and clearcoat admission. Separate glass OIT |
| `glossy_dielectric` for polished stone, ceramic, chitin and dark joints | 0 | 0.08–0.64 / 0.05 | 0.005–0.92 | S. Smooth dielectric GGX and sky reflection |
| `clearcoat` for varnish, lacquer, wet glaze or car paint | 0–1 | 0.10–1 / 0.05 | 0.005–0.95 | S and required clearcoat, weight 0.10–1, roughness 0.05–0.45. Second GGX reflection attenuates the base |
| `eye` for iris, pupil and cornea together | 0 | 0.05–0.85 / 0 | 0–0.95 | S and optional clearcoat, weight 0.70–1, roughness 0.05–0.18. Narrow catchlight over opaque pigment |
| `pearlescent` for pearl, nacre or iridescent shell | 0 | 0.10–0.55 / 0 | 0.02–0.95 | S and optional iridescence. Angle-dependent three-wavelength interference tint in the reflection |
| `sheen` for cloth, velvet, moss and dust | 0 | 0.40–1 / 0.25 | 0.005–0.90 | S and required sheen. Linear RGB in [0,1] with peak ≥ 0.05, roughness 0.10–1. Tinted grazing fibre lobe |
| `thin_translucent` for leaves, petals, skin and wax | 0 | 0.20–0.95 / 0.10 | 0.005–0.90 | S and optional diffuse transmission. Share diffuse energy between front and back hemispheres |
| `subsurface` for wax, skin, fleshy petals and fruit | 0 | 0.20–0.95 / 0.10 | 0.005–0.90 | S, optional volume and diffuse transmission. Wrapped diffuse and tinted backlight |
| `polished_metal` for buffed bare conductors | 1 | 0.05–0.35 / 0.05 | 0.35–1 | No reflection extensions. Base RGB is the normal-incidence reflection colour, no diffuse lobe |
| `brushed_metal` for directional tool marks | 1 | 0.15–0.65 / 0.10 | 0.35–1 | Optional anisotropy. Stretch the direct GGX highlight along the rotated UV tangent, use average roughness for sky light |
| `iridescent_metal` for tempered, anodised or oil-filmed metal | 1 | 0.05–0.55 / 0.05 | 0.35–1 | Optional iridescence. Interference dips tint the metal colour and shift with angle |

Extension names in the table omit the `KHR_materials_` prefix. S permits
optional [specular](https://github.com/KhronosGroup/glTF/tree/main/extensions/2.0/Khronos/KHR_materials_specular)
(`specularFactor` 0.25–1, default 1) and `ior` (`ior` 1.30–1.80,
default 1.5). Dielectric normal reflectance is
`specularFactor * ((ior - 1) / (ior + 1))²`. The
[clearcoat](https://github.com/KhronosGroup/glTF/tree/main/extensions/2.0/Khronos/KHR_materials_clearcoat)
uses IOR 1.5 and the base normal. Only the class with
[sheen](https://github.com/KhronosGroup/glTF/tree/main/extensions/2.0/Khronos/KHR_materials_sheen)
in its name adds the fibre response. Existing classes keep their original
rendering even when a legacy extension was accepted. For legacy painted
metal and glass, a supplied specular factor must be in [0,1]. Their
admitted sheen and glass coat fields still have no effect on lighting.

For new finishes use constant extension factors only. Leave specular colour
white. Omit all extension maps and unlisted fields. A missing optional layer
uses the class preset below. Inside a supplied extension glTF defaults apply.
The limits can require explicit values, including finite attenuation distance.

- Eye preset uses clearcoat weight 1 and roughness 0.08. On eyes and
  pearls a map may include mirror-smooth patches down to zero. The median
  still has a floor and the renderer clamps individual samples to 0.05
  to keep the specular peak finite.
- [Iridescence](https://github.com/KhronosGroup/glTF/tree/main/extensions/2.0/Khronos/KHR_materials_iridescence)
  uses `iridescenceFactor` 0.10–1, `iridescenceIor` 1.2–1.8 and
  `iridescenceThicknessMaximum` 100–800 nm. Preset 0.65, 1.3 and 400 nm.
  Without a map only the maximum contributes. The minimum may be 0–800 nm.
- [Anisotropy](https://github.com/KhronosGroup/glTF/tree/main/extensions/2.0/Khronos/KHR_materials_anisotropy)
  uses `anisotropyStrength` 0.10–1 and `anisotropyRotation` within one
  turn either way in radians. Preset 0.65 and 0. Use non-degenerate UVs.
  Where U converges at a curved UV pole, the highlight fades to isotropic
  as the tangent loses its direction.
- [Diffuse transmission](https://github.com/KhronosGroup/glTF/tree/main/extensions/2.0/Khronos/KHR_materials_diffuse_transmission)
  uses `diffuseTransmissionFactor` 0.05–0.80, preset 0.35. Base colour
  tints both sides. Use MASK for holes. The sheet still writes depth.

For `subsurface`, use the same diffuse transmission fraction as the sheet.
The optional `KHR_materials_volume` supplies a constant optical path.
When present it requires `thicknessFactor` in [0.001, 0.1] and
`attenuationDistance` in [0.001, 1], both in metres at authored scale.
Apply object scale before export. The scatter tint is linear
`attenuationColor` in [0.01, 1] per channel, default white.
Omitting the volume selects 0.01 m, 0.02 m and [1, 0.4, 0.2].
Use OPAQUE or MASK. No thickness map, specular transmission or refraction.

The sheet keeps its sharp cosine boundary. Subsurface spreads the front
diffuse lobe across the terminator with a normalised wrap of 0.45.
Both diffuse lobes ease into shadow over a half-width of 0.45 in light
cosine, preserving each lobe's integral and avoiding a crease at grazing light.
Backlighting uses the transmitted fraction times
`attenuationColor ^ (thicknessFactor / attenuationDistance)` per channel.
This approximates scattering locally at one depth. There is no transport
between pixels, measurement of exit surfaces or diffusion through shadows.

The eye and general coat share a shader because the deferred surface has one
normal and one depth. There is no second refracting iris plane. Nacre uses
one effective film to approximate stacked layers. The sky is hemispherical, so no class promises a mirrored scene.

Use explicit factors. glTF defaults metallic and roughness to 1 and base colour
to white. For textures, multiply the factors by the green (roughness) and blue
(metallic) channels of `metallicRoughnessTexture`. The matte blue-channel
limit checks the texture itself. Bare metals require blue 1 on every used
texel. Decode base colour from sRGB before multiplying by the linear RGB
factors and taking luminance with weights 0.2126, 0.7152 and 0.0722.
Without a texture use the factors directly.

Embed non-interlaced 8-bit RGB or RGBA PNGs or
[kit KTX2 images](@ref prop-kit-textures) in buffer views for these two maps
(up to 16,777,216 pixels each). Use the named UV set for each map. Each texel
covered by the material's indexed UV triangles counts once after sampler wrapping.
Unused atlas regions do not count. Percentiles use nearest rank and an even
median averages the middle two samples. Keep coverage within 67,108,864 texel
visits per material, including repeated triangles and colour checks.

Only the kit and morph admission profiles allow the listed material
extensions and the [emission layer](@ref prop-kit-emission). Other material extensions,
including `KHR_materials_transmission`, remain outside these profiles. Keep
`tools/blender/kit_finish.py` and `tools/blender/kit_finish.json` beside
the validator for kit checks. The processor embeds the same JSON limits
at build time.

### Authoring finishes in Blender {#prop-kit-finish-blender}

Set the string custom property `luminumbra_material_class` on the **material**
and enable Custom Properties on GLB export. Check the resulting material
`extras` on each LOD. Apply the [surface limits](@ref prop-kit-finish) to the
exported data, including the texels covered by the actual mesh. The following
are starting values for Principled BSDF. M means Metallic, R means Roughness.
Leave unused layers at zero and IOR at 1.5. Where S is allowed, Specular IOR
Level 0.5 gives the default weight. To reduce it, use 0.125–0.5 and check the
exported `specularFactor`. See the
[Blender glTF exporter guide](https://docs.blender.org/manual/en/latest/addons/scene_gltf2.html)
for supported node connections.

| Material class | Blender starting point and export checks |
| --- | --- |
| `matte_dielectric` | Bark or shale, M 0, R 0.82. Keep the median at least 0.65. Leave coat and sheen off. Omit the specular extension or keep its factor at most 0.5 |
| `painted_worn_metal` | Weathered copper, M 1 on exposed patches, R 0.60. Keep R p5 at least 0.30 and every exposed metal texel at Y ≥ 0.35 |
| `glass` | Name the closed shell `glass_lamp`, use Alpha 0.35, enable backface culling and export BLEND. Keep Transmission Weight zero |
| `glossy_dielectric` | Chitin, polished stone or glazed ceramic, M 0, R 0.08–0.64 median. Use 0.45 for tideback shell and 0.47 for joints |
| `clearcoat` | Wet pith, varnish or car paint, R 0.50, M 0 for wood or 1 for a metal base. Set Coat Weight 0.10–1 and Coat Roughness 0.05–0.45, with no coat normal map |
| `eye` | M 0, R 0.105 for tideback. Leave coat off for the engine preset or use Coat Weight 0.70–1 and Coat Roughness 0.05–0.18. Paint the pupil in the opaque base |
| `pearlescent` | Nacre, M 0, R 0.23 for tideback. Use the preset or export a constant iridescence layer with maximum thickness 100–800 nm |
| `sheen` | Velvet, dust or moss, M 0, R 0.80. Use Sheen Weight 1, a coloured Sheen Tint and Sheen Roughness 0.10–1. Check the exported linear RGB peak is at least 0.05 |
| `thin_translucent` | Leaf, petal or soft wax, M 0, R 0.55. Disable backface culling for a sheet. Use the 0.35 preset when the exporter lacks diffuse transmission. Leave volume and specular transmission off |
| `subsurface` | Balm wax, M 0, R 0.55. Omit volume for the warm wax preset. For a lilac portrait use R 0.65, thickness 0.006 m, attenuation distance 0.012 m and tint [0.75, 0.4, 1]. Check exported factors, since the renderer uses no Blender skin nodes |
| `polished_metal` | Buffed metal, M 1, R 0.05–0.35, Y ≥ 0.35. Use the conductor reflection colour for Base Color |
| `brushed_metal` | Satin metal, M 1, R 0.15–0.65, Y ≥ 0.35. Align UV +U with the highlight stretch. Use the preset or set Anisotropic 0.10–1 and verify the exported rotation in radians |
| `iridescent_metal` | Tempered or anodised metal, M 1, R 0.05–0.55, Y ≥ 0.35. Export a constant iridescence layer with factor 0.10–1, IOR 1.2–1.8 and maximum thickness 100–800 nm |

The four tideback materials can use their existing roughness maps with just
the class declarations, subject to the measured limits. The legacy default
still applies if a declaration is missing. For smoked or coloured glass use
core BLEND and the glass profile. OIT composites colour and coverage without
simulating refraction, dispersion or a participating volume.

For a lantern, start with a matte housing at M 0, R 0.75. Paint an sRGB
emission mask with black around the apertures. Use linear Emission Color
[1, 0.55, 0.2] times the mask and Strength 3. Check for the following
fields on the exported material, replacing 0 with the actual mask index.

```json
{
  "emissiveFactor": [1, 0.55, 0.2],
  "emissiveTexture": {"index": 0},
  "extensions": {"KHR_materials_emissive_strength": {"emissiveStrength": 3}}
}
```

For a static prefab, retain persistent IDs in `extras` on nodes
(`luminumbra.object_id`), meshes (`luminumbra.asset_id`) and materials
(`luminumbra.material_id`). Use one UV set across the material's maps and
bake texture transforms into the UVs. A new finish or explicit emission strength opts
the entire GLB into kit material checks. Inspect the resolved defaults in material index order
with `asset_processor part.glb part.finishes.json --kit`. For parts with emission
or new finishes the parts library compares this `luminumbra.kit_finishes.v1`
table against the validator's `finishes` report and refuses a mismatch.
The `glb-static-prefab-v1` compiler runs the processor on the original GLB before
splitting primitives and binds each new finish to its persistent material
ID in `prefab.json`. The readback keeps authored `emissiveFactor` and
`emissiveTexture` fields and resolves either strength input to `emissiveStrength`.
The prefab stores the factor as `emissive`, the mask as an sRGB texture binding
and the optional scalar as `emissive_strength` alongside the surface finish.
A missing scalar preserves the previous unit multiplier.

### Kit texture delivery {#prop-kit-textures}

Use an embedded PNG, or put `KHR_texture_basisu` on the glTF texture
and point its `source` to an embedded `image/ktx2` image. List the extension in
`extensionsUsed` and require it if there is no core PNG source. When both are
present the Basis image wins, including during finish validation. A broken
Basis image fails admission even if the PNG is valid. The ordinary GLB profile
is unchanged. Keep `tools/blender/kit_basis.py` beside the validator. For KTX2
inputs put `asset_processor` on PATH or set `LUMINUMBRA_ASSET_PROCESSOR` to the
executable so Python can use the same decoder as native admission.

Producers can supply direct BC blocks with the optional texture extension
`EXT_luminumbra_texture_bc`. Put it on a bound entry of `textures` and list it
in `extensionsUsed`. Never list it in `extensionsRequired`. Its `source` is a
zero-based image index pointing to an embedded `image/ktx2` buffer view.
Keep an embedded PNG in the core `source` for standard viewers, as in this
GLB JSON fragment.

```json
{
  "extensionsUsed": ["EXT_luminumbra_texture_bc"],
  "images": [
    {"bufferView": 3, "mimeType": "image/png"},
    {"bufferView": 4, "mimeType": "image/ktx2"}
  ],
  "textures": [{
    "source": 0,
    "extensions": {"EXT_luminumbra_texture_bc": {"source": 1}}
  }]
}
```

A `KHR_texture_basisu` source on the same texture also qualifies as a fallback.
If the PNG is absent, list `KHR_texture_basisu` in both declaration arrays.
Each supplied fallback must decode to the same width and height as the BC map.
For PNG use non-interlaced 8-bit RGB or RGBA. Admission compares mip zero
against each decoded fallback in byte units using the RMS limits below.
Treat absent alpha as 255. Check only red for masks and red and green for
normals. A Basis fallback for a mask uses the linear ORM profile.
An invalid BC source fails admission even when the fallback is valid.

The processor selects direct BC before Basis and PNG for finish checks and
output. Both texture modes preserve the complete supplied KTX2 file byte for
byte. To produce one from a PNG, run
`asset_processor --encode-ktx2 color albedo.png albedo.ktx2` with the kind
appropriate to the binding. The parts-library verifier checks the compiled
image index, size and SHA-256 against the selected GLB image for each binding.

`asset_processor part.glb part.lmesh --kit` emits `part.lmesh.textures.json`
and numbered `part.lmesh.N.ktx2` files. For PNG-only inputs the default
`--texture-mode bc` writes direct BC payloads and `--texture-mode basis`
writes Basis Universal ones.
Ship these together. The index records
the source material, slot, UV set, sampler, map kind, image index, SHA-256 and
byte counts. A shared packed image for occlusion and metallic-roughness uses
one output. The mesh ABI, ordinary PNG import and standalone `.ltex` stay
unchanged. Existing KTX2 payloads pass through byte for byte after validation.
New encodes also carry a `luminumbra.payloadSha256` KTX key for the bytes
following the key/value section, covering the codebook and all mip levels.
The loader checks it when present. External GLBs retain the bundle SHA-256 pin.

Direct BC payloads store one Zstandard level 9 frame per mip. Each map kind
has exactly one Vulkan format and data format descriptor. The loader refuses
any other pairing, a descriptor that differs from the one the processor writes,
and Zstandard frames whose size does not match the level.

| Map | Kind | Vulkan format | `vkFormat` | Maximum RMS error per channel |
| --- | --- | --- | ---: | ---: |
| Base colour, emissive | `color`, `emissive` | BC7 sRGB | 146 | 10 (alpha 4) |
| ORM | `orm` | BC7 UNORM | 145 | 8 (alpha 4) |
| Tangent normal | `normal` | BC5 UNORM | 141 | 8 |
| Image used only for occlusion | `mask` | BC4 UNORM | 139 | 8 |
| Linear HDR data | `hdr` | BC6H unsigned float | 143 | 5% of the RGB RMS |

BC7 blocks come from the slowest UASTC search transcoded for the lowest BC7
error. BC4 and BC5 use the Basis BC4 encoder and BC6H uses its fast encoder.
An image shared between occlusion and metallic-roughness stays ORM. No glTF
material slot carries HDR, so BC6H remains a standalone map format. Use
`asset_processor --encode-ktx2 hdr in.hdr out.ktx2` for HDR and
`asset_processor --decode-ktx2 KIND in.ktx2 out` to decode any map.
Decoding writes mip zero as RGBA8, or RGBA16F for HDR. `KHR_texture_basisu`
images must contain Basis payloads, never direct BC.

Basis mode uses these encodings:

| Map | Transfer | PNG encoding | Maximum RMS error per RGB channel | Preferred GPU format |
| --- | --- | --- | ---: | --- |
| Base colour | sRGB | ETC1S quality 200 for opaque inputs, otherwise UASTC | 10 | BC1 for opaque ETC1S, BC7 otherwise |
| Emissive | sRGB | Same as base colour | 10 | Same as base colour |
| Tangent normal | Linear | UASTC | 8 | BC5, storing red and green |
| Occlusion, roughness, metallic (ORM) | Linear | UASTC | 8 | BC7 |

Basis mode uses UASTC level 3 with Zstandard level 6. The pinned encoder runs single threaded.
Measure mip zero after decoding to RGBA8 against the source PNG in byte units.
The alpha bound is 4 for every map. Retry over-budget ETC1S with UASTC and
refuse over-budget UASTC. Generate box-filtered mips down to 1×1, with colour
filtered in linear light and normals renormalized. Supply a complete chain
for embedded KTX2 as well. Use 2D images with the default right/down orientation,
straight alpha and no swizzle. The maximum axis is 16,384 texels.

`Kit::LoadTextures` verifies and transcodes all levels at load. The OpenGL static
pass reconstructs positive normal Z from BC5. Backends can use BC7 if BC1 or
BC5 is unavailable and RGBA8 when no suitable block format is supported.
Direct BC levels upload as stored. A backend without the format gets a CPU
decode to RGBA8, or RGBA16F for BC6H. The index kind must match the binding
role, and only `occlusionTexture` accepts a mask.
The software GL gate compares the same triangle rendered from PNG, encoded
Basis, encoded BC and producer-supplied BC, with desktop formats and with
forced RGBA8. Coverage must be identical. Over covered RGB samples the mean
absolute error must be at most 5 and the maximum at most 20 in 8-bit output.

`tools/assets/parts_library.py admit` sums actual selected input image bytes once
per image in each GLB and subtracts the emitted KTX2 payload sizes. VRAM savings
compare all RGBA8 mip bytes with all desktop block bytes, including partial
4×4 blocks. Both counts exclude geometry, metadata and driver allocation overhead.
The two GLBs in `atlas-fixture-v1` have no maps, so both savings are zero bytes.
For a textured control, `WorldContentKitTextures` generates a 64×32 part with
four distinct images and five bindings. On the Linux reference build the PNGs
total 8,784 bytes and the KTX2 files 7,348 bytes. The complete chains use
43,696 bytes as RGBA8 and 8,304 bytes as BC1, BC5 and BC7. In the default
direct mode the KTX2 files total 10,146 bytes and the chains 11,072 bytes
as BC5 and BC7.

Enable `LUMINUMBRA_ENABLE_STATIC_PREVIEW` for `WorldContentKitTextureSoftwareGL`
on Linux. It calls `StaticRenderer::LoadKitTextures` with the authored material
index. With `LUMINUMBRA_ENABLE_DILIGENT`, `WorldContentKitDiligent` also creates
sampled textures through the headless GL and Vulkan devices.

### Glass

Glass is core glTF `alphaMode: BLEND` on a material named `glass` or
`glass_<suffix>` (lowercase). The rules:

- `BLEND` is admitted only for glass names; anything else uses `MASK` for cutouts.
- A glass-named material must really blend: `OPAQUE` or `MASK` glass would fake
  transparency and is refused.
- Glass is single sided (`doubleSided` false). Model a closed shell with real
  thickness instead of a two-sided pane.
- For extension-free glass, keep `baseColorFactor` alpha in (0, 1) unless a
  base colour texture carries the coverage.
- There is no sort key to author. The engine's glass path is order independent
  (weighted blended OIT), and glass does not write depth.

#### Refractive glass {#prop-kit-refractive-glass}

Keep the glass name, single-sided shell and BLEND path. The optional
`extras.luminumbra_material_class` for these materials is `glass`. To opt in,
set `metallicFactor` to 0 and add
[`KHR_materials_transmission`](https://github.com/KhronosGroup/glTF/tree/main/extensions/2.0/Khronos/KHR_materials_transmission).
The base alpha now represents coverage in (0, 1], multiplied by texture
alpha. Use 1 for an unbroken slab. Extension-free glass keeps its original
shading and coverage rules. Static kits and standalone static meshes admit
these three extensions. Morph targets still exclude transmission.

| Material input | Kit limits and interpretation |
| --- | --- |
| `transmissionFactor` | Required in (0, 1]. Optional linear `transmissionTexture` red multiplies it. |
| [`KHR_materials_ior`](https://github.com/KhronosGroup/glTF/tree/main/extensions/2.0/Khronos/KHR_materials_ior) | `ior` in [1, 2.5], default 1.5. At 1 the offset is zero. |
| [`KHR_materials_volume`](https://github.com/KhronosGroup/glTF/tree/main/extensions/2.0/Khronos/KHR_materials_volume) | `thicknessFactor` in [0, 2] mesh metres, default 0 for a thin sheet. Optional linear `thicknessTexture` green multiplies it. |
| Volume absorption | `attenuationColor` is three linear values in [0, 1], default white. `attenuationDistance` in [0.001, 1000] world metres, omitted for infinite distance. |
| Frost | `roughnessFactor` in [0, 1], default 1, multiplied by metallic-roughness green. Set it explicitly to 0 for clear glass. |

Use the same UV set (0 through 7) for all maps. Choose the look per material
using the examples in `tools/blender/kit_finish.glass.json`. A clear lens
uses white base and attenuation. Tint the attenuation for coloured glass or
lower all three channels together for smoke. Raise roughness towards 1 for
frosted or fogged glass. Paint stained panes in the sRGB base colour texture,
which modulates transmitted light independently of thickness. These variants
can be combined. For a blue-green pane, a material entry can look like this.

```json
{
  "name": "glass_vigil",
  "alphaMode": "BLEND",
  "extras": {"luminumbra_material_class": "glass"},
  "pbrMetallicRoughness": {"metallicFactor": 0, "roughnessFactor": 0.08},
  "extensions": {
    "KHR_materials_transmission": {"transmissionFactor": 0.98},
    "KHR_materials_ior": {"ior": 1.52},
    "KHR_materials_volume": {
      "thicknessFactor": 0.1,
      "attenuationColor": [0.3, 0.8, 1.0],
      "attenuationDistance": 0.1
    }
  }
}
```

List the extensions used in the GLB's `extensionsUsed` array. Both the
prefab compiler and the standalone mesh compiler accept these names in
`extensionsRequired` when the corresponding glass properties are present.
The prefab descriptor pins the optics as `luminumbra.glass.v1` and compiles
the data maps with linear mip levels. It keeps the original mesh UVs.

Each visible fragment samples the lit opaque scene captured before water.
The slab approximation projects a displacement along the view-space normal
scaled by world thickness and `1 - 1/ior`. Perspective divides by view depth.
A 5 by 5 binomial blur widens with squared roughness up to a six-pixel
radius. Clear glass takes one sharp sample. As the footprint reaches a
screen edge, the shader fades to the unshifted sharp sample. Off-screen
content, water and other glass are unavailable, and opaque foreground edges
can leak into the displaced sample. Shared reverse-Z depth still hides
occluded glass.

**Known OIT limitation.** Transparent occluders behind glass are missing
from the opaque snapshot. A second pane may contribute to the weighted
composite, but the front pane cannot refract or attenuate its image. This
also applies to [standalone runtime meshes](static-mesh-import.md).

The approximation uses the authored thickness scaled by the distance
between transformed parallel faces along the normal as the path length
`d`. It does not trace an exit face. Beer–Lambert transmission per channel is
`attenuationColor ^ (d / attenuationDistance)`. A zero path or infinite
distance gives unit transmission. Each layer contributes its own filtered
snapshot, base stain, transmission, edge highlight and emission to weighted
OIT. Overlaps give a weighted average with combined coverage, without
recursive bending or cumulative absorption across separate shells. Glass
writes no depth. Subsequent weather and aerial fog see the resolved colour
and use the existing scene depth, so fog distance follows the background.

### Close-up grain {#prop-kit-grain}

Set `materials[i].extras.luminumbra_grain` to `none`, `cloth`, `wood`,
`leather` or `stone` on every material that does not use the shared library.
It picks the fine relief drawn within a few metres of the camera. A library
entry carries the same value as `grain`. Any other value fails. A material
without the field still loads: the client guesses from the words in its ID
and logs that once, so an exporter should write it always.

### Emission {#prop-kit-emission}

Emission layers over any surface without changing its reflectance limits.
Multiply linear `emissiveFactor` (three numbers in [0, 1], default black)
by the sRGB-decoded `emissiveTexture` (default white) and one strength.
Use `KHR_materials_emissive_strength` with only `emissiveStrength`
(default 1), or `materials[i].extras.luminumbra_emission = {"intensity": n}`.
Supplying both is an error. Explicit strengths must be finite in [0, 8].
A positive strength needs a non-zero factor or a texture. Always set a
non-zero factor when painting a glow mask. Unknown `luminumbra_*` keys fail.

The ceiling matches the emissive LUT scale and planned
`luminumbra.emission.v1` in [world content layers](plans/world-content-layers.md).
A white factor and mask at strength 1 reach unit linear intensity.
Only the portion above a peak channel of 1 feeds bloom. The filter gathers
12 neighbouring authored texels within two pixels and adds 8% of the
weighted excess with the original hue. It preserves the studio background,
coverage and ordinary world surfaces.
The HDR contribution and halo share exposure before filmic tone mapping.
Keep bright areas small because the display curve compresses the top end.
Static materials have no authored night or flicker controller. Pulse profiles,
night gating, nearby lights and sound remain follow-ups for the part and
material version binding.

### Static morph targets

`--profile morph` admits the `.lmorph` subset from
[static morph assets](static-morph-assets.md): 1 to 64 targets of dense float VEC3
POSITION and NORMAL deltas with the base vertex count, one mesh with one triangle
primitive, base attributes limited to POSITION, NORMAL and TEXCOORD_0, and no
sparse data, skin, animation, tangent, vertex colour or extra UV set. Mesh weights,
when present, have one entry per target. The `ordinary` and `kit` profiles still
refuse morph targets.

## Detail budgets and LOD rules {#prop-kit-detail-budgets}

Admission checks each v2 prop and rig against the triangle and texture
limits for its declared role and tier, including the 600-triangle cap on
authored and generated LOD4. Renderer policies below are targets for
display and streaming. Count compiled indexed triangles over all visible
pieces of each legal state,
including repeated modules. Counts never decide existence, contact or
inventory.

### Triangle budgets {#prop-kit-triangle-budgets}

LOD1 to LOD3 have upper bounds of 60 / 35 / 20 percent of the LOD0 budget.
Every static chain ends in a LOD4 of at most 600
triangles (see the [far tail](@ref prop-kit-far-tail)).

| Role | Tier | LOD0 / LOD1 / LOD2 / LOD3 | LOD4 | GTX 1060 tier |
| --- | --- | --- | --- | --- |
| Held item | Default | 30,000 / 18,000 / 10,500 / 6,000 | ≤600 | Same as desktop |
| Held item | Hero, opt-in | 60,000 / 36,000 / 21,000 / 12,000 | ≤600 | Draws LOD1 where other tiers draw LOD0 |
| Placed prop | Default | 12,000 / 7,200 / 4,200 / 2,400 | ≤600 | Same as desktop |
| Placed prop | Hero, opt-in | 24,000 / 14,400 / 8,400 / 4,800 | ≤600 | One LOD coarser at every distance |

On a v2 `prop` part, set `detail_role` to `held` or `placed` and `detail_tier`
to `default` or `hero`. Both keys are optional and default to `placed` and
`default` respectively. A held flagship item declares
`"detail_role": "held", "detail_tier": "hero"`. Surface and scatter parts
refuse both keys. A [rig sidecar](@ref prop-check-rig) describes one part
and uses the same keys at its root. A shared GLB must fit every use.

For a held part, register the kit key and part ID in the catalogue and supply the
[item contract](item-contracts.md) for the nearest model. CI checks hand custody
and the pinned model bytes along with the actor, actions and effects.

All held items in one view share a budget of **150,000 submitted triangles**,
including every shadow pass. Each scheduled cascade that sees the item uses
LOD2, falling back to the coarsest resident level if LOD2 is missing.
The renderer counts triangles per instance from resident index buffers.
When over budget it steps through cheaper shadow levels first, starting
with the farthest cascade, then through cheaper main-view levels. Within
each pass, instances take one step per round in entity order.

The Low preset substitutes LOD1 only when a held hero would draw LOD0.
Aiming down sights in the local body view takes priority over this
substitution and pins the main view to LOD0. If the available levels still
exceed the cap, the renderer omits shadow draws before main-view draws.
These choices leave the distance history unchanged. A dropped item uses
the placed rules and switch distances.

In `RenderPassFrameStats::held_items`, `main_triangles` and `shadow_triangles`
count submitted triangles. `main_trimmed` and `shadow_trimmed` count
triangles saved by budget enforcement, including any `omitted_draws`.
Runtime snapshots expose the same counters under `render_pass.held_items`
along with the budget and submitted total.

### Characters and creatures {#prop-kit-character-budgets}

| Role | LOD0 cap | Lowest LOD |
| --- | --- | --- |
| Player or NPC | 50,000 | 5,000 to 8,000 |
| Large or hero creature | 50,000 | 5,000 to 8,000 |
| Creature or mob | 35,000 | At most 5,600 |

Characters keep the 100 / 60 / 35 / 20 percent chain of their role cap and
add a LOD4 only when LOD3 is still above the lowest-LOD target. A chain such
as 40,000 / 20,000 / 10,000 / 4,000 fits the large-creature tier without a
LOD4. Skin cost shrinks with each level: up to 4 influences per vertex at
LOD0 and LOD1, 2 at LOD2 and 1 at LOD3 and LOD4 (proposed). Coarser levels
merge leaf bones such as fingers, face and twist bones into their parents;
the body controller work sets the bone caps per level. The placed
representation of worn gear still meets the placed caps.

### Texture sets {#prop-kit-texture-budgets}

| Role | Material set | Density at LOD0 |
| --- | --- | --- |
| Held item, default | Up to 2,048 × 2,048 per map | 2,048 px/m |
| Held item, hero | Up to 4,096 × 4,096 per map | 2,048 px/m or more |
| Placed prop | Sized by density | 512 px/m |

Admission measures both axes of every embedded map. A 4k set requires
the hero tier. Placed props still size their maps by density.

A 4k set costs about 64 MiB of video memory against about 16 MiB at 2k. On the
6 GB tier the engine streams hero held sets one mip down. Under memory
pressure the engine follows the player's texture pool setting, then lowers
mips automatically, then biases LOD, and shows the state on an on-screen VRAM
meter. It never silently drops a mesh LOD first.

Compressed kit textures are KTX2 in one of two admitted forms. The default
uses direct BC payloads with Zstd supercompression. BC7 colour, BC5 normal,
BC4 mask and standalone BC6H HDR data upload without transcoding.
Producers can embed material maps using
[`EXT_luminumbra_texture_bc`](@ref prop-kit-textures) with a standard fallback.
Basis Universal (`KHR_texture_basisu`) is also admitted and is transcoded at
load. The asset processor emits either form per
kit or per texture, and admission checks that the stored format matches the
declared map kind. Except for growing stages, meshes may use
`EXT_meshopt_compression` with `KHR_mesh_quantization`. Draco is not admitted.
PNG and uncompressed GLB buffers stay admitted.

### LOD error and switch distances {#prop-kit-lod-error}

Each LOD has a maximum geometric deviation `e` in metres from LOD0. The
allowed on-screen error is **2 px for world props and characters** and **1 px
for held items and hero props**. The engine derives each switch distance from
`e` and the live projection:

`d = e × (screen_height_px / (2 × tan(fov_y / 2))) / allowed_px`

At 1080p and a 60° vertical field of view this is about `467 × e` at 2 px
and `935 × e` at 1 px. A LOD with 5 mm deviation switches at about 2.3 m as
a world prop and 4.7 m as a held item. The field of view is the live one,
including aiming down sights and zoom, so a 2× zoom doubles every switch
distance. Held items stay at LOD0 while aiming down sights.

A part may declare the deviation for each authored LOD as an optional
`max_deviation_m` on its v2 LOD row. Values are finite, positive and
non-decreasing by level, comparing declared values across omitted ones.
A generated level records its cumulative deviation directly in metres.
An unchanged surface can have zero generated deviation.
A LOD without a known deviation keeps today's distance selection.

The generator targets about 1 px of error at each switch distance, with the
allowed error above as the hard cap. It welds vertices first, simplifies each
level from the previous one, accumulates error across levels, locks borders
on modular seams and weights UVs well above normals. Every LOD is checked at
its switch distance against LOD0 by silhouette and per-pixel difference.

### Visual admission at the switch distance

On Linux, pass `--renderer` to `tools/assets/parts_library.py admit` to check
static v2 prop bundles. The Linux admission CTest supplies the renderer.
The engine fixture test `WorldContentKitLodVisual` runs without a download.

```sh
python3 -I -B tools/assets/parts_library.py admit "$bundle" \
  --processor build/release/bin/asset_processor \
  --renderer build/release/bin/kit_turntable \
  --lod-reports build/test-artifacts/kit-lod-visual
```

The turntable uses llvmpipe and a 512 × 512 perspective view with a 60°
vertical field of view. It samples six azimuths 60° apart at the equator,
then looks down from 60° above the front and up from 60° below the back.
For each comparison, the camera targets the LOD0 bounding sphere centre
and both draws use the same view, projection and studio light. A positive
deviation sets the distance through the runtime projection rule with unit
bias. For zero or missing deviation there is no measured switch. The
harness still compares the level at three LOD0 radii and records
`distance_source` as `reference_fit`.

Admission writes `<bundle>.json` with schema `luminumbra.kit_lod_visual.v1`
even when a comparison fails. Each level records the maximum of each metric
across views and the zero-based `worst_view`. The largest fraction of either
limit wins, with ties going to the first view.

* `silhouette_px` is the symmetric Hausdorff distance between foreground
  masks in eight-neighbour pixel steps. It must fit the 2 px world or
  1 px held and hero limit. Depth marks opaque and cutout pixels. Glass
  also counts where any RGB channel differs from the empty view by more than
  one code value. Each view includes the raw disagreement area in
  `mask_xor_pixels`. A one-sided empty mask costs the frame width. LOD0
  must be visible in at least one view.
* `rgb_mae` is the mean absolute channel difference on shared foreground
  pixels in the graded 8-bit RGB images. It is zero for empty overlap.
  The studio tolerance is four code values per allowed pixel, giving
  limits of eight for world parts and four for held and hero parts.

### Transitions {#prop-kit-lod-transitions}

LODs switch hard, with a 10% distance band: move to the coarser level beyond
1.1 × `d` and back to the finer one inside 0.9 × `d`. Hero props and the
tree-to-impostor handover use a dithered cross-fade when temporal
anti-aliasing is on, and the hard switch otherwise. A runtime toggle applies
the cross-fade to every LOD change for comparison. No transition may draw a
double shadow, double alpha or a missing blocker.

### Far tail and merged proxies {#prop-kit-far-tail}

The frame ceilings of 8,192 visible instances and 4 million submitted prop
triangles average about 488 triangles per instance, so a 2,400-triangle LOD3
cannot be the far end. The engine generator adds a **LOD4 of at most 600
triangles** to every static chain. An authored LOD4 wins, like any authored
level. Distant clusters of buildings and rocks draw as engine-built merged
proxies (HLOD), one mesh and material set per cluster, until the camera
comes close enough to need the parts. Proxies are presentation only.

The developer console GPU profiler and the frame recorder's
`render_pass.model_detail` show static prop counts for the camera's
`gbuffer` and `glass` passes and for each entry in `shadow_cascades`.
The five `lod_histogram` bins run from LOD0 to LOD4 and reflect the resident
mesh after fallback. A tree billboard contributes two triangles at LOD3.
Each merged cluster contributes one `merged_proxies` instance in place of
its members. Multiple primitives of an authored placement contribute all
their triangles and one instance per pass.

Each world visual sweep cell records the same counts. The sweep and strict
visual critique fail when either camera pass exceeds **800** submitted
triangles per visible instance. Both compare the triangle count directly
with `800 * visible_instances`. Empty passes report zero. Shadow counts
describe work submitted to each light view separately, including casters
outside the camera frustum. Reused cascades report zero submissions.

#### Placed cluster imports

`BuildClusterProxy` takes placed static draws and a triangle ceiling. It sorts
by instance, node and primitive, transforms vertices into cluster-local metres
and welds coincident positions within each primitive. Each primitive gets at
least one triangle of the budget. The importer uses `meshoptimizer` separately
on each primitive to keep material boundaries intact, then merges the results
into one indexed mesh. A single nearest-filtered palette holds base colour,
roughness and metallic values. The bake uses flat face normals and omits
fine wear and normal maps.

The recorded `max_deviation_m` is the largest per-primitive bidirectional
surface deviation measured by the kit LOD sampler, including an allowance
for position rounding. `ClusterProxy::Bytes` writes the error, transform,
bounds, vertices, indices, sidedness and palette in little-endian order.
The resulting content digest identifies the immutable render resource.

`ClusterLod` groups placed kit instances, including building and rock parts,
in 32 m cells centred on multiples of 32 m. The default ceiling is the
smaller of 600 triangles and half the source count. Single instances,
mixed sidedness, non-opaque or emissive materials and failed reductions
keep their original draws. Selection uses the distance to the nearest point
of the source bounds and the live 2 px rule with 10% hysteresis. An exact
zero-error reduction can switch immediately outside those bounds.

After simulation, the client imports the latest immutable placement snapshot
before selecting draws. To replace a broken part, publish its fracture draws
under the same ground ID through `KitGroundDraws::Track`. Replacement,
movement and removal discard the previous selection and synchronously rebuild
the affected cells. Unchanged cells retain their history. The original parts
continue to own interaction, collision and saved state.

### Wind attribute {#prop-kit-wind}

Plant, tree and grass parts carry wind weights as the glTF custom vertex
attribute `_WIND`: `VEC4`, `UNSIGNED_BYTE`, normalized.

| Channel | Meaning |
| --- | --- |
| R | Trunk bend weight: 0 at the base, rising to 1 toward the tip of the main stem |
| G | Branch sway weight: 0 where the branch meets its parent, 1 at the branch tip |
| B | Leaf or needle flutter weight |
| A | Per-branch phase offset, 0 to 1 |

Grass tufts set only R and leave G, B and A at 0. Carry `_WIND` on every LOD
of a part; a generated LOD keeps the values of the LOD0 vertices it retains.
The attribute is separate from the response mask wind weight in the
[surface channels](@ref prop-render), which stays the single freedom value
for rigid props. Plant parts ship both: `_WIND` drives the wind deformation,
and the response mask keeps G water retention, B detail modulation and A
transmitted-light weight. On a part that carries `_WIND`, author the response
mask R as the largest of `_WIND` R, G and B at that vertex, so consumers that
read only the mask, such as bakes, still see a consistent freedom value. Wood
that sways with the canopy follows the same rule; only wood with all-zero
`_WIND` weights keeps the rigid default (0,1,1,0).

The static kit profile accepts `_WIND` among underscore-prefixed attributes.
Only [growing stage models](@ref prop-kit-plant-growth) also accept
`_GROWTH_ORDER` during kit admission and compilation. When wind is present, every primitive
must supply one normalized unsigned-byte tuple per `POSITION`.
Kit admission and manifest compilation check all authored levels of each
part together. A single-file validation checks only that GLB. Skinned
meshes and morph targets use separate profiles.

`asset_processor --kit` writes wind-bearing static geometry without growth order as `LMS5`.
The 28-byte header, 32-byte vertices and 32-bit indices use the `LMSH`
offsets. Immediately after the indices come four unsigned bytes per compiled
vertex in RGBA order. Welding includes those bytes. Without `_WIND`, an
RGBA8 normalized `COLOR_0` response mask supplies R alone, with the other
wind channels zero. An explicit wear bake on a color-only mesh still produces
`LMS3`. Kits with neither input keep their existing mesh layout.

The instanced and shadow shaders read the normalized stream at location 8.
The trunk uses a shared gust at the instance origin. Branch sway and faster
flutter use A as a fraction of a full cycle. Zero RGB anchors the vertex
even with nonzero A. The motion vector uses the same deformation at the
previous frame time. Meshes without a stream retain their procedural sway
and draw strength. Canopy level digests include the wind bytes after each
role’s indices when present, followed by its growth bytes when present.

### Plant life stages {#prop-kit-plant-growth}

A v2 `scatter` part can carry one `plant_growth` object. Leave it out to
keep the ordinary part contract. The following example shows the fields
on one variant. Supply its usual species group and pin every named GLB
in the same bundle's `glbs` inventory.

```json
{
  "id": "sapling",
  "kind": "scatter",
  "sound_id": "sapling_rustle",
  "lods": [{"level": 0, "glb": "adult.glb"}],
  "plant_growth": {
    "schema": "luminumbra.plant_growth.v1",
    "root": [0, 0, 0],
    "up": "+Y",
    "texture_page": "leaves",
    "grows": true,
    "stages": [
      {"stage": "sprout", "lods": [{"level": 0, "glb": "sprout.glb"}]},
      {"stage": "young", "lods": [{"level": 0, "glb": "young.glb"}]},
      {"stage": "adult", "lods": [{"level": 0, "glb": "adult.glb"}]},
      {"stage": "old", "lods": [{"level": 0, "glb": "old.glb"}]},
      {"stage": "dead", "lods": [{"level": 0, "glb": "dead.glb"}]}
    ]
  }
}
```

Keep that exact stage order. Give every stage the same contiguous levels
starting at zero, up to level four, with a distinct GLB key per stage and
level within the part. The part's own `lods` must equal the adult rows,
including any `max_deviation_m`. These are the levels the client still draws.
Kit admission checks every chain. The client picks the stage from the
plant's saved state (see [life stages](@ref prop-kit-life-stages)). A
change of stage plays as growth: the incoming model is the only one drawn,
and its points settle in the order of `_GROWTH_ORDER`. Nothing dissolves or
cross-fades at a stage change. The kit adds no save data.

Use metres and keep the selected scene roots at the origin with local +Y
pointing up. The page is a kit identifier shared across all stages and
levels. If exporting `asset.extras.texture_page`, give it the same value.
Keep the ordered material names and any material library references,
texture table, texture bindings and embedded image bytes identical.
Put the plant in the same region of the page at every level. Check UV
placement and the actual root contact visually.

Every primitive at every level must carry [wind](@ref prop-kit-wind),
including on a dead plant. Use zero weights for a rigid plant. Export
static indexed triangles without joints, skins, animation or morph targets.
In every GLB named by `plant_growth` or carrying `_GROWTH_ORDER`, write
property names and semantic strings such as `SCALAR` literally. Reserve
JSON escapes for descriptive `generator` and `copyright` values.

* With `grows: true`, every primitive also needs one `_GROWTH_ORDER` value
  per `POSITION`. Export glTF `SCALAR`, `FLOAT` (5126), unnormalized.
  Every value must be finite and in the inclusive range 0 to 1.
  Use one embedded GLB buffer without `EXT_meshopt_compression`. The checker,
  compiler and browser reject this extension even for indices alone, views
  with embedded fallbacks or a declaration without a compressed view.
  The geometry encoder refuses growing stages.
* With `grows: false`, omit `_GROWTH_ORDER` on all five models and all
  their levels. These plants still have distinct stage models.

For single-file compilation use `--kit --plant-manifest manifest.json`.
The processor checks the selected member's path, digest and declaration
and validates every primitive, including those omitted by `--primitive`.
Sharing a growth-bearing GLB with any part that lacks `grows: true` is
invalid. Run whole-kit admission to check the other stages and budgets.
See [authoring plant stages](@ref parts-plant-growth) for the commands.

Growing meshes use `LMS6`. The header, vertices, indices and wind offsets
match `LMS5`. A contiguous stream of little-endian 32-bit floats follows
the last wind tuple in compiled vertex order. Welding compares growth
order as well as wind. Each generated LOD copies both values from the
vertices it keeps. Even an all-zero growth stream is present in full.
The client reads the stream only while a plant changes stage and never
uploads it for a plant at rest.

### Life stages {#prop-kit-life-stages}

`plant_visual.life_stages` in the foliage scatter set maps the saved state
to sprout, young, adult, old or dead. Each simulation stage maps to one of
sprout, young or adult. A plant turns old once `old_from_permille` of its
mortality or ripe lifespan is used, and dead when it is burnt, withered or
flagged dead. Species listed in `wild_species` age slowly: they stop at
`wild_cap` unless the plant carries its own mortality counter, so a world
saved before this table draws the same plants. `change_seconds` sets how long
a change into each stage plays, and `animate_within_m` the distance beyond
which a change settles at once. The table is refused whole when any field
is missing, unknown or out of range.

The generated plants follow the table today. A kit's own stage models are
chosen the same way once the kit's variants are bound to `PlantVisuals`;
the game binds none yet, so a kit's plant stages are checked and kept but not
drawn. A generated plant has no dead model: it keeps its shape and takes the
withered tint.

| Stage | LOD0 triangles | Maximum LOD0 GLB | LOD1 | LOD2 | LOD3 | LOD4 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| sprout | 1,200 | 1 MiB | 720 | 420 | 240 | 600 |
| young | 4,000 | 2 MiB | 2,400 | 1,400 | 800 | 600 |
| adult | 12,000 | 4 MiB | 7,200 | 4,200 | 2,400 | 600 |
| old | 10,000 | 4 MiB | 6,000 | 3,500 | 2,000 | 600 |
| dead | 6,000 | 3 MiB | 3,600 | 2,100 | 1,200 | 600 |

Count all indexed triangles in the selected scene, including repeated
instances. Count the complete stored GLB in bytes, with 1 MiB equal to
1,048,576 bytes. Stricter limits for the part's kind still apply. LOD1,
LOD2 and LOD3 use 60%, 35% and 20% of the **normal** LOD0 ceiling.

For variants of an anchor explicitly listed in `tree_species`, an adult
or old stage row can add both `"closeup_triangles": 18000` and
`"closeup_reason": "Low branches frame the player's view"`. Supply a
positive integer up to 20,000 and a nonblank explanation. Only that
stage's LOD0 uses the declared ceiling and 6 MiB allowance. The table's
other columns still apply.

At growth value zero the layout and outline should resemble the finished
preceding stage. Admission compares each LOD with the same preceding LOD
after scene transforms. It measures height as Y span and width as the
larger of X and Z spans. If no single positive uniform scale puts both
zero-order spans within 25% of their previous values, it warns. A zero
extent matches only another zero extent. An empty starting set also warns.
The sprout has no predecessor. These warnings remain advisory under every
admission policy. See [authoring plant stages](@ref parts-plant-growth)
for the visual checks.

### Variety {#prop-kit-variety}

Declare ordered lists of one to five distinct scatter part IDs in the v2
`species_variants` object. Aim for three to five variants per tree and at
least two for other scatter. The optional `tree_species` array identifies
tree anchors. Each must occur once and resolve in the same bundle. Omitting
the array keeps the three-variant minimum for every vegetation group.

```json
{
  "species_variants": {
    "rock": ["rock", "rock_b"],
    "oak": ["oak", "oak_b", "oak_c"]
  },
  "tree_species": ["oak"]
}
```

The key is the first part ID. Biome scatter bindings and plant profiles
reference this key. Each listed ID resolves to a full scatter part with its
own sound ID and contiguous LOD chain starting at zero. Every scatter part
belongs to exactly one list in its bundle. The list order is significant.
Admission checks ownership and references before checking the content pin.
Prop-only and surface-only manifests need no lists.

**Admission policy** comes from the caller. Both checkers default to `--admission mod`
and report variety warnings. Use `--admission first-party` for project assets or
`--admission official-server-list` for listed mods. Either policy rejects a kit
with any variety finding. Release receipt checks remain independent of this choice.
Malformed groups, unresolved references and repeated IDs always fail.

| Source | Variety check |
| --- | --- |
| Scatter groups | At least two variants, or three for trees. A v1 scatter part counts as one. |
| [Variation sets](@ref prop-kit-variation-sets) | Each cover key and vignette slot needs two positive weights. Canopy keys need three. |
| All weighted pools | A part may carry at most 60% of the total, inclusive. Check a shared pool once and report each short binding separately. |
| [Library materials](@ref prop-kit-matlib) | Enable macro tint above four distinct parts per material ID. Slots, strips, LODs and fracture meshes of a part count once across the merged kit. |

Supply `--glb-dir` to `tools/assets/asset_kit.py`. It reads `variation_sets.json`
in that directory when present. Use `--variations FILE` for a separate sidecar.
For the offline checker, include the optional `variation_sets.json` in the delivery
and its receipt. Supply `--matlib DIR SHA256 REGISTRY` for library references.
Check every complete kit in a listing together. A failure in any input rejects the set.

```sh
python3 -I -B tools/blender/kit_check.py --admission official-server-list --input grove shore
```

Set `KitLoadOptions::admission` to `KitAdmission::FirstParty` or
`KitAdmission::OfficialServerList` for the same checks in C++. Resolve
`hasMacroTint` against the slot's pinned library and strip. An absent resolver
counts as disabled. Mod warnings appear in `WorldContentKit::warnings`.
`ValidateOfficialModSet` checks the currently bound pools of previously loaded
mods. A rejected sidecar replacement preserves the previous bindings and warnings.
The narrower `--strict` and `KitLoadOptions::strictVariants` options still reject
undersized species groups, including legacy singletons.

The renderer chooses the zero-based slot with
`DeterministicRng::mix(seed ^ 0x56415249414E5401) % count`. The choice consumes
no simulation randomness and adds no entity or save fields. Distance changes
only the selected part's LOD.

- Pass the kit to `FoliagePass::load_scatter_set`. A matching cover profile
  supplies one card per variant in list order. The placement hash selects a
  slot uniformly. Species weights and the shared cover rustle stay unchanged.
  Legacy profiles retain weighted card selection.
- A kit may add `cover_kit_surface.v1` pages for its cover parts: colour, normal and surface
  maps, light through leaves from the same rules as `canopy_kit_surface.v1`, a back tint and a
  coverage check of the mips. See @ref parts-cover-surface. A cover part without a page keeps
  the drawn blades.
- `PlantVisuals::bind_variants` takes static mesh payloads by GLB path. Live
  plants use their persistent simulation ID and clamp to the last available LOD.
- For trees authored in a kit, compile one canopy per part with `Canopy::Compile`
  and supply the group to `RenderPipeline::set_canopy_variants` before startup.
  Each canopy owns its mesh levels and by default a separate impostor pair.
  With `shared_tree_impostors` enabled, the first part in the species list
  supplies the pair and quad bounds for every variant. All variants still
  undergo [canopy qualification](@ref parts-canopy). All three roles use
  the same site seed, formed from the float bits of world X in the
  high word and Z in the low word. Terrain height changes preserve the choice.
- Props vary tint, dirt and edge wear deterministically from the instance seed
  without changing authority state.
- Clump-coherent grass and variance maps remain optional. See
  [ecotope placement](@ref prop-kit-ecotopes) for the rule sidecar.

## What the renderer draws today {#prop-kit-renderer-status}

The static prefab pass supports the listed non-glass finishes and emission
on OPAQUE and MASK draws. It packs the layer into the two spare static normal channels and the
half-float authored tag. Tags 256–2047 identify the finish and carry one
byte of data. Subsurface uses even tags 2048–2558 because the half-float
spacing doubles at 2048. It stores five bits per attenuated colour channel,
five for the diffuse split and four for reflectance. World tag 0 and legacy
static tag 1 keep their encodings.
The lighting pass decodes the layer before interpreting marker or terrain
fields. It uses the surface normal for direct and hemispherical lighting.
Layer values are quantised for shading, including five bits per sheen
component and four to eight bits for dielectric reflectance. The existing
RGBA16F authored target carries linear HDR emission in RGB. Motion vectors,
attachment layouts and mesh bytes stay unchanged.

The following integration limits still apply.

- Compiled static prefabs draw OPAQUE and MASK surfaces in the G-buffer. BLEND
  meshes keep their original indices, winding and texture coordinates in the
  same weighted OIT accumulation and resolve as glass panes, compositing over
  the linear HDR lit scene before post-processing. The base color tints the
  opaque scene and its alpha multiplies sampled texture coverage; refractive
  glass additionally refracts, blurs and absorbs the pre-water snapshot.
- Authored emission (`emissive_strength`) reaches lighting through the authored
  surface buffer for opaque and masked materials, and glass adds emission before
  OIT weighting. The standalone `asset_processor` records the alpha mode,
  emissive RGB and intensity in material-bearing static `LMS4` `.lmesh` files,
  with an optional `GLS1` trailer for refractive glass (`LMS3` remains the
  per-vertex wear bake format).
- Vegetation bindings are opt-in until the producer ships variant groups.
  The existing authored tree pack binds one species at a time.
- Morph targets are compiled by `asset_processor` into `.lmorph` and evaluated on
  the CPU, but no kit part is wired to that path yet.
- Deferred decals and prop stamps (maker marks, glyphs, cracks, repairs, scorch,
  splatter) have a renderer pass and a placement contract, described in
  [deferred decals](@ref decals). Nothing feeds live part state to that pass yet.

## Shared material library v1 {#prop-kit-matlib}

A release of `luminumbra.matlib.v1` owns the tile bytes for many parts and
LODs. A part owns its UVs. This follows the [prop surface plan](@ref prop-render)
and the producer's per-material finish declarations. The static importer
normally flattens materials, so the compiler preserves indexed draw ranges
beside the mesh. The renderer keeps their order and uses the material index
to select layers in two [OpenGL array textures](https://wikis.khronos.org/opengl/Array_Texture),
one for sRGB base colour and one for linear data.
This also works on the software renderer without a bindless extension.

### Release and map contract

The closed UTF-8 `matlib.json` (up to 1 MiB, unique keys) follows
`docs/schemas/matlib.v1.schema.json`. Supply `schema`, `version` (numeric
major.minor.patch), `edge` (square resolution, power of two 4 through 2048)
and 1–63 `materials` sorted by unique `id`. Use the kit ID grammar for
all identifiers. A release has a single edge and at most 16,777,216 texels
summed over its entries. Split larger catalogues by independently pinned
release. SHA-256 values are lowercase hex over exact bytes. Review the
manifest digest separately from the kit and pin the archive and every member
as described in [library publication](@ref parts-matlib). Issue a fresh
version for any byte change. Increment patch for corrections, minor for
additions and major for removed IDs or changed UV or channel semantics.
Never reassign an ID. The schema tag changes for incompatible formats.

| Entry field | Producer contract |
| --- | --- |
| `id`, `family`, `finish_class` | Stable surface ID, grouping ID and enabled [kit class](@ref prop-kit-finish). A family can contain several classes. |
| `physical_material_id` | Existing opaque [physical registry](@ref prop-kit-physical-materials) ID, also the acoustic link. Use the same ID for the prop material or its named slot. Rendering never changes contact or save state. |
| `texels_per_m`, `repeat_m` | Positive density and horizontal repeat distance. Their product must match the edge within 1%. A square tile repeats at that distance on both axes. |
| `maps` | Digests keyed by `base_color`, `normal`, `orm` and optionally `height`. Files are named `<id>.<key>.rgb8` except `<id>.height.r8`. |
| `strips` (optional) | Makes the entry a trim sheet. Give 1–32 bands in increasing row order, each with a unique `id`, zero-based `first_row` and `rows` of at least two. Partition the entire height without gaps or overlaps. |
| `macro_amplitude` (optional) | World-space tint strength from 0 through 0.5. A positive value enables tint for the whole tile or trim sheet without a wear bake. Zero or omission disables it. |
| `grain` (optional) | Close-up relief: `none`, `cloth`, `wood`, `leather` or `stone`. Set it on every entry. Without it the client guesses from the words in the ID and logs the entry once. |

Supply tightly packed headerless bytes, top row first, no padding. Base RGB
is sRGB. Normal is linear tangent-space XYZ encoded as 0–255 for −1 to +1
with positive Z and +Y green. Linear ORM stores occlusion, perceptual
roughness and metallic in RGB. Height is linear relative height from 0 to
255, reserved for later use. No alpha or displacement. These conventions
follow [glTF PBR](https://www.khronos.org/gltf/pbr). Check finish percentiles
and per-texel luminance on every tile or individual strip, including areas
unused by a given mesh. Dielectrics have zero metallic response. The mean
linear luminance must also lie in the physical row's band. A missing map,
bad extent, changed byte, unknown physical ID or disabled finish refuses the
generation before any draw.

### Part references and UVs

Export an opaque static kit GLB with an explicit material on every primitive,
no baked textures, extensions, factors or emission. Each material carries
only a name, optional explicit OPAQUE mode and these two extras. Replace the
example digest with the independently approved manifest SHA-256.

```json
{
  "name": "rail",
  "extras": {
    "luminumbra_material_class": "matte_dielectric",
    "luminumbra_matlib": {
      "id": "wood_raw",
      "sha256": "0000000000000000000000000000000000000000000000000000000000000000"
    }
  }
}
```

Use one library generation per GLB. Match the class exactly on every LOD.
Use float `TEXCOORD_0` in repeats, with seams split at hard edges and
non-degenerate charts. Tile U and V may go outside the unit square. For a
sheet add `strip` with the band ID inside `luminumbra_matlib`. Repeat U,
keep local V in [0, 1] and split vertices between bands. V maps to the
centres of the first and last row of that band. The sampler stays at level
zero on trims to prevent bleed. Match edge colours and normals in each
repeating direction. Reject a strip on a tile or an unnamed strip on a
sheet. Keep skinned, morph, blended and embedded materials in separate GLBs
under their existing profiles.

### V1 catalogue plan {#prop-kit-matlib-catalogue}

These are production targets for the Blender producer. The engine ships no
production tiles. Start at 512 texels/m for props and 1024 texels/m for narrow
trims. Numbers below are target median roughnesses, subject to the enabled
class and physical band. Hold any class absent from the finish table until
its lane admits it. Do not approximate gloss with matte.

| Family | Material IDs in target order | Class and roughness | Physical targets |
| --- | --- | --- | --- |
| Wood | `wood_raw`, `wood_weathered`, `wood_polished`, `wood_painted` | matte 0.80, matte 0.88, glossy dielectric 0.32, matte 0.70 | `wood_dry` |
| Stone | `stone_rough`, `stone_dressed`, `stone_polished`, `stone_salt_crusted` | matte 0.85, matte 0.72, glossy dielectric 0.28, matte 0.79 | `stone` |
| Copper | `copper_polished`, `copper_brushed`, `copper_worn`, `copper_corroded` | polished metal 0.20, brushed metal 0.40, painted worn metal 0.60 and 0.78 | `copper` |
| Bronze | `bronze_polished`, `bronze_brushed`, `bronze_worn`, `bronze_corroded` | same four metal targets | `alloy` |
| Iron | `iron_polished`, `iron_brushed`, `iron_worn`, `iron_corroded` | same four metal targets | `steel`, oxide crust `rusted_steel` |
| Steel | `steel_polished`, `steel_brushed`, `steel_worn`, `steel_corroded` | same four metal targets | `steel`, oxide crust `rusted_steel` |
| Fibres and hide | `cloth_woven`, `leather_grain`, `rope_twisted`, `thatch_dry` | matte 0.84, 0.70, 0.82, 0.87 | `cloth`, `leather`, `rope`, `thatch` |
| Fired and built | `ceramic_fired`, `glaze_salvaged`, `plaster_lime` | matte 0.74, glossy dielectric 0.23, matte 0.86 | `fired_clay`, `fired_clay`, `stone` |
| Organic | `wax_balm`, `bone_dry`, `chitin_shell` | glossy dielectric 0.45, matte 0.72, glossy dielectric 0.45 | `wax`, `bone`, `gourd_shell` |
| Trims | `wood_trim` with `rail` and `bead`, `copper_trim` with `rim` and `strap` | matte 0.78, painted worn metal 0.60 | `wood_dry`, `copper` |

For soils, match the five textured layers in `data/common/materials.json`
and the linear bands in `data/common/albedo_calibration_reference.json`.
Use the edge divided by repeat metres as the density. Keep terrain IDs,
weights and world generation unchanged.

| Matte ID | Terrain byte / layer | Repeat m | Roughness | Physical target |
| --- | --- | --- | --- | --- |
| `soil_stone` | Stone 1 / 0 | 4 | 0.85 | `stone` |
| `soil_earth` | Soil 2 / 1 | 3 | 0.90 | `soil` |
| `soil_grass` | Grass 3 / 2 | 3 | 0.80 | `soil` |
| `soil_sand` | Sand 4 / 3 | 2.5 | 0.75 | `sand`, whose 0.30–0.45 band holds dry sand above the soil limit of 0.25 |
| `soil_deepslate` | Deepslate 5 / 4 | 4 | 0.95 | `stone` |

## Per-instance appearance {#prop-kit-variation}

Set `prop.variation` to an object such as
`{"tint": 0.08, "dirt": 0.35, "edge_wear": 0.2}`. Each field is an optional
finite number. Missing fields and an omitted object give zero variation.
Unknown fields, booleans and values outside these inclusive limits are errors.

| Field | Maximum allowed | Effect |
| --- | ---: | --- |
| `tint` | 0.25 | A signed shift `t` multiplies linear RGB by `(1 + t, 1, 1 - t)`. |
| `dirt` | 1 | Adds up to this much grime gain in crevices. |
| `edge_wear` | 1 | Adds up to this much edge gain on convex surfaces. |

The minimum for every amplitude is zero. The client takes the first three
SplitMix64 outputs from the unsigned 64-bit instance seed in table order.
For each output, its upper 23 bits select a bin with midpoint
`u = (2 * bin + 1) / 2^24`. Multiply the amplitude by `2u - 1` for tint
and by `u` for dirt and wear. Disabling a channel leaves the others unchanged.
The sample stays fixed as the prop moves or changes LOD.

Use `Rendering::PropAppearance{prop.variation, seed}` with `StaticScene::Replace`
or `StaticInstanceDescription::appearance`. For instanced meshes, add or
replace that component alongside the client's `StaticMeshComponent`. Browser
capture accepts an optional unsigned `seed` (default zero). The finish debug
view suppresses variation. The manifest digest covers the declared amplitudes.
The seed and sampled values stay out of placement requests, server authority,
save files and replication.

Opaque and masked draws apply tint before wear. With enabled authored wear,
the extra gains use the existing masks and layer controls below. Otherwise,
the shader uses a light, smooth exposed layer and dark, rough dirt. It uses
baked convexity and cavity masks when present. On unbaked meshes, occlusion
increases dirt coverage and the difference between the smooth normal and the
face normal identifies bevels. Flat faces with matching normals get no edge
highlight. The forward glass pass is unchanged.

### Prop story and cosmetic decay

Each `Props::StoryState` uses eight bytes. Age, neglect, burn, flood line
and damage each use one linear byte from 0 to 255. The next byte holds
`decay` and `repaired` flags. The final two bytes must be zero. An absent
story and an all-zero story preserve the original finish indefinitely.

For an authority prop, pass `root.Placement()` as the third field of
`Rendering::PropAppearance`. The root retains its birth tick and nonzero
base story across saves. Only explicit edits change those bytes. For a
cosmetic prop use `PropAppearance::Cosmetic(ranges, seed, placement_tick)`.
The stable seed gives initial age and neglect in the range 0 to 31.
Browser capture opts a prop into this mode with an unsigned `placement_tick`
alongside the seed. Switching LOD preserves the story. The finish debug
view hides it.

With `decay` enabled, the client adds one age step per 5,400 elapsed world
ticks and one neglect step per 1,800, saturating at 255. Sampling uses the
absolute clock and the original base even after reload or rewind. No decay
updates enter saves, replication, physics or loot.

Opaque and masked draws apply damage, scorch and repair stamps after tint.
Wear and crevice grime follow, then silt, exposed top dust and moss, metal
rust and char, before surface weather. A nonzero flood line maps linearly
to a horizontal stain up to two metres above the placement origin. For
projected role stamps pass the sampled story to `AppendPartDecals`.
Damage weights cracks and repairs, and `FractureWeight()` exposes the
same fraction to visual fracture or morph consumers.

### Fire, frost and grime

`PropAppearance::surface` holds a charred fraction, an ember glow and an edge
grime amount, each from 0 to 1. Zero leaves the finish unchanged. Char spreads
from patches until it covers the prop. Embers show through its cracks and add
light to the emissive target. An entity with `CombustibleComponent` and
`PropCombustionComponent` also takes both values from the running fire, never
below the authored amounts. The renderer only reads fire state. The packed
copy uses the two spare story bytes on the GPU; saved stories keep them zero.

Static draws add the grime amount at a strength fixed by the material id, so
neighbouring wall zones do not match. While snow lies on the ground, surface
films freeze: standing water turns to smooth ice and damp pores to pale frost.
Both need open sky and an upward face, and lying snow covers them. No ambient
temperature reaches the renderer yet, so snow cover stands in for freezing air.

### Ground contact

Soil climbs the foot of a grounded prop in a ragged skirt, so a wall, rock or
ruin stands in the ground instead of on it. The client keeps a map of 64 by 64
one-metre cells around the viewer (`GroundPatch`). Each cell holds the terrain
height at its centre and the average colour of the surface material there. The
prop shader reads that map under every pixel, blending between cells, and takes
the colour, the soil's roughness and part of the terrain normal near the
terrain line. The skirt is 8 percent of the
prop's height, from 4 to 45 cm; instanced props share 20 cm. It fades out 21 to
28 m from the viewer. Upward faces keep most of their finish, so floors look
walked clean. Leaf cards and surfaces more than 2.5 m under the terrain are
left alone. Digging shows up within about two seconds.

## Edge wear, grime and layering {#prop-kit-wear}

Kit props can draw procedural wear from the baked channel described in
[Baked wear channel](@ref static-mesh-wear). The compiled static prefab path
reads LMS3 meshes and applies the shared include `res/shaders/static_wear.glsl`
once, just before the G-buffer write in `static_asset.frag`. The effect needs both
a mesh with bake data and a material whose `wear` object is enabled. Without
both, the base values stay unchanged unless the part opts into variation.

The include does four things to the base albedo, roughness, metallic and occlusion:

- Edge wear. The convex byte, scaled by `edge_gain` and thresholded at
  `edge_threshold`, exposes a second layer (`layer_albedo`, `layer_roughness`,
  `layer_metallic`), for example bare metal under paint.
- Layering. The coverage is height blended: the relief byte moves the threshold, by
  `layer_height_influence`, so raised areas wear first, and `layer_contrast` sharpens
  the transition. A contrast of 1 is a plain linear blend.
- Grime. The larger of the concave byte and the closed part of the cavity, scaled by
  `grime_gain` and thresholded at `grime_threshold`, tints toward `grime_color` and
  adds `grime_roughness`. `cavity_ao` mixes the cavity into the occlusion value.
- Macro tint. A world-space noise at `macro_scale` cycles per meter changes the
  albedo by at most `1.5 * macro_amplitude` per channel, so large surfaces stop
  looking uniform without a texture.

Knobs live in the prefab material `wear` object. `finish_class` picks the defaults
from the table in `src/luminumbra_common/authoring/WearFinish.h`, and any other key overrides
one default:

| Finish class | Edge wear | Grime | Macro tint |
|--------------|-----------|-------|------------|
| `matte_dielectric` | light, rough chips | medium | 0.06 |
| `painted_worn_metal` | strong, bare metal | strong | 0.08 |
| `glass` | disabled | disabled | 0 |

A producer disables the effect by omitting `wear`, by writing `"enabled": false`,
or by not passing `--bake-wear`. It overrides a class default by naming the key,
for example `{"finish_class": "painted_worn_metal", "edge_gain": 0.4}`. Unknown keys
and out-of-range values are refused at load time like every other material key.

## Seasonal foliage colour

Cover archetypes and individual keyed variants in `data/common/foliage/scatter_set.json`
and leaf materials in `data/models/trees/tree_textures.json` accept an optional
`season_ramp`. Supply four linear RGB multipliers in spring, summer, autumn and
winter order. For example, `[[1, 1, 1], [1, 1, 1], [3, 0.75, 0.25], [1, 0.6, 0.5]]`
turns green leaves gold in autumn. Each component ranges from 0 to 255/64.
Cards round each component to the nearest 1/64. Omit the field to keep the
original albedo year round.

The clock starts in summer and interpolates cyclically between keys. Roots in the
same 8 m square share a date offset of up to 1/16 of a cycle in either direction.
Wind and camera movement leave the offset unchanged.

## Surface weather at runtime {#prop-kit-surface-weather}

Snow, surface film and pore water share a 4 by 4 grid around the camera.
Samples are spaced 3 m apart in world coordinates. Crowns shelter the ground
below them and hollows collect more precipitation. The local adjustment fades
back to the surrounding weather beyond the grid.

Author kit textures for a clean, dry surface. Keep intrinsic colour, grain and
permanent wear. Leave rain, standing water, accumulated dust and living moss to
the [runtime surface model](@ref surface-weather). The physical material's
optional `wetness.retention` runs from 0 for sealed surfaces to 1 for absorbent
surfaces. Omitted values in a v1 registry default to 0.5.

The `water_retention` table in `tools/blender/kit_finish.json` supplies defaults
for surfaces without a physical binding. The initial values are 0.65 for
`matte_dielectric`, 0.08 for `painted_worn_metal` and 0 for `glass`.
The client reads these defaults at configure time. Changing the registry
changes its content digest. Regenerate any kit pin that covers the edited data.

### Authored prop surface shader contract

The CPU reference lives in `rendering/kit/SurfaceStateModel.h`,
`rendering/kit/SurfaceDetail.h` and `rendering/PropSurface.h`. Inputs come from
the current render snapshot. Sample in linear space. Keep these values out
of the material registry, saved props and replay records.

1. For grounded props, rocks and ruins, subtract the terrain height at world
   XZ from fragment Y in metres. With a positive band, use
   `smoothstep(0, 1, 1 - height / band) * clamp(terrainNormal.y, 0, 1)` for
   terrain albedo, roughness, metalness and AO. Multiply that weight by
   `smoothstep(0, 1, dot(propNormal, terrainNormal))` for normals. Use geometric
   normals for the weights and normalize the blended normal in a common frame.
   Keep opacity and response channels. Skip terrain sampling for ungrounded
   instances, disabled bands and heights at or above the band.
2. Composite marks, then apply `Modulate` using the authored zone ID. Multiply
   colour by the albedo scale, then blend toward the componentwise minimum of
   authored char and one quarter of that colour. Move roughness toward 1 by
   the roughness gain. Copy `char_fraction` and `ember_glow` from `PresentFire`
   into the exposure. Heat and char use the simulation's milli-unit scales.
   Burning and residual embers emit at most the chosen ember radiance times
   normalized heat to the fourth power. Quenching preserves char.
3. Apply wetting once. Use `surfacePrecipitation(position)` for sky visibility
   and collection, and the geometric normal Y for upward alignment.
   `WeatherExposure` reads the accumulated `SnowCover::State` and surface
   history. Supply ambient temperature in degrees Celsius. For each reservoir,
   clamp its product with collection before multiplying by sky visibility,
   positive normal Y and `smoothstep(0, 5, -ambientC)`. Film gets one more
   normal Y factor and blends roughness toward 0.08 for ice. Pore water
   supplies frost. Combine frost and snow as
   `cover = 1 - (1 - 0.5 * frost) * (1 - snow)`. Blend toward the snow colour
   and roughness 0.9 and attenuate ember emission by `1 - cover`. Apply snow
   once on any path that also runs deferred snow.

#### Detail sampling

`DetailParameters` occupies two consecutive std140 vec4s. The opt-in
`sampler2DArray` uses repeating linear RGBA8 with a full mip chain. In layer
order the tiles are cloth weave, wood grain, leather grain and stone grain.
Use the authored detail mask when resolving `Detail`. The first vector carries
layer, repeats per metre, normal scale and roughness scale. The second carries
mip bias, height in tile UV units, step count and fade. A negative layer skips
the sample. Use the original gradients through parallax traversal.

```glsl
void applyGrain(sampler2DArray tiles, vec4 grain, vec4 relief,
                vec2 uvMetres, vec3 tangentView,
                inout vec3 tangentNormal, inout float roughness) {
    vec2 uv = uvMetres * grain.y;
    vec2 dx = dFdx(uv) * exp2(relief.x);
    vec2 dy = dFdy(uv) * exp2(relief.x);
    if (grain.x < 0.0 || relief.w <= 0.0) return;
    int steps = clamp(int(relief.z), 0, 24);
    if (steps > 0 && tangentView.z > 0.0) {
        vec2 ray = tangentView.xy * (relief.y / max(tangentView.z, 0.2));
        for (int i = 0; i < steps; ++i) {
            float h = textureGrad(tiles, vec3(uv, grain.x), dx, dy).a;
            if (float(i) / float(steps) >= 1.0 - h) break;
            uv -= ray / float(steps);
        }
    }
    vec3 data = textureGrad(tiles, vec3(uv, grain.x), dx, dy).rgb * 2.0 - 1.0;
    vec3 mapped = tangentNormal + vec3(data.xy * (grain.z * relief.w), 0.0);
    if (dot(mapped, mapped) > 0.0) tangentNormal = normalize(mapped);
    roughness = clamp(roughness + data.z * grain.w * relief.w, 0.0, 1.0);
}
```

#### Tangent finish and distance policy

Use the rotated UV tangent and its orthogonal bitangent. Signed anisotropy
exchanges the axes for negative values. Square the returned perceptual
roughnesses for the two GGX widths. Reciprocal stretching preserves their
product before the evaluation floor. For the half-vector H in this frame,
use the normalized distribution in `SurfaceDetail.h`.

For metallic film, multiply the conductor F0 by `Iridescence` before Fresnel.
With film IOR clamped to 1.2–1.8 and thickness clamped to 100–800 nm, the
round-trip path is `2 * thickness * sqrt(ior² - 1 + cosView²)`. Divide by
650, 530 and 460 nm respectively. For the fractional cycles t, attenuate
each channel by `1 - 0.85 * amount * smoothstep(0, 1, 2 * min(t, 1 - t))`.
Amount is metalness times film strength times distance fade. Zero strength
or absent film gives white. Keep the base diffuse budget and emission separate.

| Effect | Last mesh level | Full through | Off at |
| --- | --- | --- | --- |
| Parallax, 4–24 steps and at most 0.04 UV height when enabled | LOD0 | 3.75 m | 5 m |
| Grain normal and roughness | LOD1 | 15 m | 20 m |
| Anisotropy and film | LOD1 | 30 m | 40 m |

Fade with a smooth cubic between the distance limits. Static submissions
measure to the nearest point of the world bounds. They scale the existing
brushed and pearl strengths and select polished (metal) or glossy at
the cutoff, on merged proxies or from LOD2. The base roughness, metalness
and dielectric F0 remain available.

`static_asset.frag` samples grain on unit 15 as `u_grain`. The engine generates
the four tiles in `rendering/kit/GrainTiles.h`, so kits ship none. The words of
the material ID choose the tile: `wood`, `stone`, `cloth`, `leather` and close
relatives such as `oak` or `linen`. Other IDs take no grain.
`rendering/static_scene/StaticGrain.h` measures metres per UV unit from the
mesh, so grain keeps its real size on any chart. A mesh without UVs takes none.

Creatures wear a coat chosen by the words of their species ID in
`rendering/kit/CreatureCoat.h`: feathers for birds, fur for most mammals, none
for skinks and unknown IDs. `g_buffer.frag` writes finish 9 with the axis across
the hairs, and the lighting pass stretches the highlight along that axis with
the same distribution and distance fade. It never changes the simulation.

Metallic film ships as the `iridescent_metal` class. It uses the pearl finish
tag with metalness 1, and the lighting pass switches to the conductor formula by
metalness. Beyond the cutoff it becomes polished metal, not glossy dielectric.
