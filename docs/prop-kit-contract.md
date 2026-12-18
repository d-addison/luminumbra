# Prop kit contract {#prop-kit-contract}

This page is the producer-facing contract for placeable props: the physical
material registry, the `prop` part kind in the asset kit, and the GLB profiles that
admit glass, emission and static morph targets, plus the detail budgets and LOD
rules every kit mesh follows. It states what the engine validates today and,
separately, what the renderer draws today.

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
part kind and an optional `bundle {index, count}`. Version 1 is closed-field and
stays accepted unchanged, so an old engine refuses a v2 manifest cleanly instead of
misreading it. The ID regex `^[a-z][a-z0-9_]{0,63}$` is unchanged.

A prop part has keys `id`, `kind`, `lods` and `prop`. It has no `sound_id` (audio
comes from the material) and is exempt from biome binding. `prop` carries:

- `bench_frame` and `item_origin`. The frame is an origin plus orthonormal
  right-handed axes in metres, +Z the working direction and +Y up, within 100 m.
- `footprint`: 3 to 32 `(x, z)` vertices forming a simple polygon with positive
  area (counter-clockwise by shoelace sign), edges at least 1 mm. `contact_centroid`
  must lie inside the convex hull of the footprint. `support_normal` is a unit vector.
- `mass_g`: integer grams, 1 to 10 000 000.
- `material_id`, plus optional `material_slots` mapping GLB material names to
  material IDs (1 to 16 slots).
- `proxies`: 1 to 8 collision proxies (box, sphere, capsule or convex hull). The cap
  matches the body controller's 8 structural shapes per body; with 16 held-volume
  casts that is at most 128 candidate pairs per held item. A hull has 4 to 32
  distinct, non-degenerate points. Boxes are axis aligned; capsules run along +Y.
- `sockets`: up to 16 named frames, taken from the 48 gameplay frames per held body.
- `fracture`: optional GLB key in the same kit, used by one part only and not a LOD.
  The fracture owner defines what the GLB contains.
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

## Static prop LODs {#prop-kit-generated-lods}

A standalone v2 static prop kit can ship **LOD0 only**. Generation runs at
admission. Each prop still resolves to four mesh files. This profile covers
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
materials and atlases. The compiler only fills the remaining suffix, always
from LOD0. Four entries disable generation. A missing, unpinned or invalid
authored file fails admission. Never list placeholder files or generated
rows in the delivery. Remove omitted GLBs from the bundle, `glbs` and member
pins unless another part uses them. Re-pin the changed manifest and archive.

| Producer measurement | Authored level | Omitted level |
| --- | --- | --- |
| Triangle count and budget | Keep the measured count and approved budget | Omit both. Admission measures compiled indices and applies the table below |
| UV atlas, resolution and measured texel density | Keep the level's own maps and measurements | Omit the bake, atlas and density fields. Sample the LOD0 material and atlas mip chain |
| Finish class and limits | Keep each material's `extras.luminumbra_material_class` and the level's finish checks | Omit per-level finish records. Inherit the validated LOD0 material |
| Geometric error and generator version | No generator fields | The engine writes `error_ppm` and `generator_version` |

These measurements in the producer's bake report stay outside the closed
`luminumbra.asset_kit.v2` input. Its exact LOD row keys remain `level` and
`glb`. No change to `prop`, sockets, physical material IDs or fracture files.
The [finish limits](@ref prop-kit-finish) still apply to the retained bake,
including the per-image pixel cap. See the [export steps](@ref parts-static-lods).

### Generator version 1

| Generated level | Maximum triangles as a share of LOD0 | Maximum relative object-space error | Protected edges |
| --- | --- | --- | --- |
| 1 | 60% | 5,000 ppm (0.5%) | All borders, UV seams and material boundaries |
| 2 | 35% | 10,000 ppm (1%) | Same |
| 3 | 20% | 20,000 ppm (2%) | Same |

Count indexed triangles over the selected scene including repeated instances.
Round each part cap down with a minimum of one triangle. Simplify each
primitive independently in baked object space. The error is meshoptimizer
0.22's geometric quadric error relative to the largest referenced axis
extent of that primitive. Record the worst primitive value rounded **up**
to parts per million. This metric estimates geometric error and gives no
screen-space guarantee. Split indexed vertices at UV seams. The compiler
locks both endpoints of each unpaired edge before simplification and checks
the directed boundary edges again afterward, separately for every draw. It
retains original positions, normals and selected UVs. An empty draw, changed
boundary, excessive error or excess triangle count refuses the chain. If
locks or curvature prevent reduction, adjust the topology or supply the
affected levels as authored GLBs.

### Compiled kit manifest

`kit.lods.json` is a derived build artifact, separate from the immutable
source inventory. Its fields are `schema` (`luminumbra.kit_lods.v1`),
`kit_id`, `asset_kit_sha256` (the reviewed canonical source digest) and
`parts`, a map from part ID to four ordered rows. Every row contains
`level`, `mesh`, `sha256` of the compiled bytes, `triangles`, `generated`
(boolean) and `material_glb` (the original GLB key for the level's material
and atlas). A generated row always references the LOD0 GLB and adds integer
`generator_version` (1), integer `error_ppm` and ordered `draws`. Each draw
gives its LOD0 `material` index (−1 for the default) and exclusive cumulative
`index_end` in the compiled index buffer. No generator fields appear on an
authored row.

The base file is `<id>.lmesh`. Levels 1 through 3 use `<id>.lodN.lmesh`
through the existing `LodMeshPath` convention. LOD3 remains geometry for
the mesh fallback and impostor bake. This adds no runtime generation, extra
distance band or change to when an impostor replaces a mesh. The rendering
limits [below](@ref prop-kit-renderer-status) still apply.

## GLB profiles {#prop-kit-glb-profiles}

Use `python3 -B tools/blender/validate_glb.py --profile kit part.glb` before
`asset_processor part.glb part.lmesh --kit`. For a morph part use `--profile morph`
and a `.lmorph` output with `--kit`. The parts library selects kit validation and
conversion for each GLB. For ordinary meshes omit both switches.

All profiles require the exact `TEXCOORD_n` named by `baseColorTexture.texCoord`,
defaulting to `TEXCOORD_0` even without a base colour texture. Bake static poses
and remove all animation clips from static parts. Skinned parts can carry clips.

### Interim finish limits {#prop-kit-finish}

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

| Class | Metallic | Effective roughness | Linear base luminance | Finish extensions |
| --- | --- | --- | --- | --- |
| `matte_dielectric` | Set `metallicFactor` to 0. Texture blue p99 at most 0.05 | Median at least 0.65 and p5 at least 0.50 | 0.03 through 0.80 | No clearcoat or sheen. If present, `KHR_materials_specular.specularFactor` at most 0.5 |
| `painted_worn_metal` | At most 1 | Median at least 0.45 and p5 at least 0.30 | At least 0.35 wherever effective metallic exceeds 0.5 | No clearcoat |
| `glass` | Glass rules below | Exempt | Exempt | Exempt from matte limits |

Use explicit factors. glTF defaults metallic and roughness to 1 and base colour
to white. For textures, multiply the factors by the green (roughness) and blue
(metallic) channels of `metallicRoughnessTexture`. The dielectric blue-channel
limit checks the texture itself. Decode base colour from sRGB before multiplying
by the linear RGB factors and taking luminance with weights 0.2126, 0.7152 and
0.0722. Without a texture use the factors directly.

Embed non-interlaced 8-bit RGB or RGBA PNGs in buffer views for these two maps
(up to 16,777,216 pixels each). Use the named UV set for each map. Each texel
covered by the material's indexed UV triangles counts once after sampler wrapping.
Unused atlas regions do not count. Percentiles use nearest rank and an even
median averages the middle two samples. Keep coverage within 67,108,864 texel
visits per material, including repeated triangles and colour checks.

Only the kit and morph profiles admit the material extensions
`KHR_materials_specular`, `KHR_materials_sheen` and `KHR_materials_clearcoat`
where the table allows them. Other extensions, including transmission and
emissive strength, remain outside these profiles. Keep `tools/blender/kit_finish.py`
and `tools/blender/kit_finish.json` beside the validator for kit checks. The
processor embeds the same JSON limits at build time.

### Glass

Glass is core glTF `alphaMode: BLEND` on a material named `glass` or
`glass_<suffix>` (lowercase). The rules:

- `BLEND` is admitted only for glass names; anything else uses `MASK` for cutouts.
- A glass-named material must really blend: `OPAQUE` or `MASK` glass would fake
  transparency and is refused.
- Glass is single sided (`doubleSided` false). Model a closed shell with real
  thickness instead of a two-sided pane.
- Glass needs real translucency: `baseColorFactor` alpha in (0, 1), unless a base
  colour texture carries the coverage.
- There is no sort key to author. The engine's glass path is order independent
  (weighted blended OIT), and glass does not write depth.

### Emission

Core `emissiveFactor` (three finite numbers in [0, 1]) and `emissiveTexture` are
admitted. Intensity above 1 cannot be expressed in core glTF, so it travels as
`materials[i].extras.luminumbra_emission = {"intensity": n}` with `n` in [0, 8].
This is the same range as the planned `luminumbra.emission.v1` in
[world content layers](plans/world-content-layers.md), which will carry it by part
and material. An intensity needs a non-zero factor or a texture to scale, and an
unknown `luminumbra_*` extras key is refused.

### Static morph targets

`--profile morph` admits the `.lmorph` subset from
[static morph assets](static-morph-assets.md): 1 to 64 targets of dense float VEC3
POSITION and NORMAL deltas with the base vertex count, one mesh with one triangle
primitive, base attributes limited to POSITION, NORMAL and TEXCOORD_0, and no
sparse data, skin, animation, tangent, vertex colour or extra UV set. Mesh weights,
when present, have one entry per target. The `ordinary` and `kit` profiles still
refuse morph targets.

## Detail budgets and LOD rules {#prop-kit-detail-budgets}

These are the owner's budgets for every kit mesh and texture set. Today
only the rig checker (`tools/blender/prop_rig.py`) enforces a triangle cap,
the placed default chain, for every rigged prop. Admission,
the generator and the renderer adopt the remaining rows in later slices;
until then the rows are targets for producers, not admission rules. Count
compiled indexed triangles over all visible pieces of each legal state,
including repeated modules. Counts never decide existence, contact or
inventory.

### Triangle budgets {#prop-kit-triangle-budgets}

LOD1 to LOD3 follow the 60 / 35 / 20 percent chain of LOD0, the same ratios
the engine generator uses. Every static chain ends in a LOD4 of at most 600
triangles (see the [far tail](@ref prop-kit-far-tail)).

| Role | Tier | LOD0 / LOD1 / LOD2 / LOD3 | LOD4 | GTX 1060 tier |
| --- | --- | --- | --- | --- |
| Held item | Default | 30,000 / 18,000 / 10,500 / 6,000 | ≤600 | Same as desktop |
| Held item | Hero, opt-in | 60,000 / 36,000 / 21,000 / 12,000 | ≤600 | Draws LOD1 where other tiers draw LOD0 |
| Placed prop | Default | 12,000 / 7,200 / 4,200 / 2,400 | ≤600 | Same as desktop |
| Placed prop | Hero, opt-in | 24,000 / 14,400 / 8,400 / 4,800 | ≤600 | One LOD coarser at every distance |

A part opts into the hero tier per part. The planned field is `detail_tier`
(`default` or `hero`). The closed `luminumbra.asset_kit.v2` schema refuses
it until admission adopts it, so hero parts wait for that slice. Hero is for
a few flagship items, not a whole kit.

All held items in one view share a budget of **150,000 submitted triangles**,
including every shadow pass. Held items cast shadows from LOD2. A held item
that is dropped or placed in the world uses the placed rules and switch
distances from then on.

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

A 4k set costs about 64 MiB of video memory against about 16 MiB at 2k. On the
6 GB tier the engine streams hero held sets one mip down. Under memory
pressure the engine follows the player's texture pool setting, then lowers
mips automatically, then biases LOD, and shows the state on an on-screen VRAM
meter. It never silently drops a mesh LOD first.

Compressed kit textures are KTX2 in one of two admitted forms. The
first-party default is direct BC payloads with Zstd supercompression: BC7 for
colour, BC5 for normals, BC4 for single-channel masks and BC6H for HDR data,
uploaded without transcoding. Basis Universal (`KHR_texture_basisu`) is also
admitted and is transcoded at load. The asset processor emits either form per
kit or per texture, and admission checks that the stored format matches the
declared map kind. Meshes may use `EXT_meshopt_compression` with
`KHR_mesh_quantization`. Draco is not admitted. PNG and uncompressed GLB
buffers stay admitted.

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
`max_deviation_m` on its LOD row (planned, refused by the closed v2 schema
until admission adopts it). Values are finite, positive and non-decreasing
by level. A generated level records its own error, which the engine converts
to metres. A LOD without a known deviation keeps today's distance selection.

The generator targets about 1 px of error at each switch distance, with the
allowed error above as the hard cap. It welds vertices first, simplifies each
level from the previous one, accumulates error across levels, locks borders
on modular seams and weights UVs well above normals. Every LOD is checked at
its switch distance against LOD0 by silhouette and per-pixel difference.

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

The renderer reports the visible-instance LOD histogram and the average
submitted triangles per visible instance. A reference scene fails the
quality gate when that average exceeds **800**. This is a deterministic count,
not a timing.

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
`_WIND` weights keeps the rigid default (0,1,1,0). Today the kit profile checks only its vertex count and the
processor drops it; format checks and the renderer consumer are planned.

### Variety {#prop-kit-variety}

- Each plant or tree species ships **3 to 5 mesh variants**, each its own
  part ID. Each variant gets its own impostor by default.
- Props vary per instance: tint, dirt and edge wear come from the instance
  seed, deterministically, and never change authority state.
- Clump-coherent grass and variance or ecotope maps are approved. Their
  rules belong to the world variety work and add no producer rule yet.

## What the renderer draws today {#prop-kit-renderer-status}

Admission is not rendering. As of this contract:

- The world content kit loader has no renderer consumer yet; only its tests call it.
- Alpha-blended meshes are not drawn. The weighted blended OIT glass pipeline
  (`glass_oit` shaders, `GlassOitPass`, `OitModel.h`) only draws `GlassPaneItem`
  quads. The compiled static prefab path (`StaticScene`, `StaticDrawPass`) accepts
  only OPAQUE and MASK and refuses BLEND outright, and `asset_processor` ignores
  `alphaMode` for the `.lmesh` path. A `glass` kit prop therefore renders opaque or
  not at all until a renderer slice routes blended kit meshes through the OIT pass.
  The engine does not substitute an opaque or masked stand-in.
- Emission is partly drawn. The static prefab path uploads `emissiveFactor` in
  [0, 1]; the `.lmesh` path reads only the base colour texture. Intensity above 1
  needs the emission route described in the world content layers plan.
- Morph targets are compiled by `asset_processor` into `.lmorph` and evaluated on
  the CPU, but no kit part is wired to that path yet.
