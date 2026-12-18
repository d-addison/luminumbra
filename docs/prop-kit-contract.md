# Prop kit contract {#prop-kit-contract}

This page is the producer-facing contract for placeable props: the physical
material registry, the `prop` part kind in the asset kit, and the GLB profiles that
admit glass, emission and static morph targets. It states what the engine validates
today and, separately, what the renderer draws today.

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

## Shared material library v1 {#prop-kit-matlib}

A release of `luminumbra.matlib.v1` owns the tile bytes for many parts and
LODs. A part owns its UVs. This follows the [prop surface plan](@ref prop-render)
and the producer's per-material finish declarations. The static importer
normally flattens materials, so the compiler preserves indexed draw ranges
beside the mesh. The renderer can keep their order and change the layer number
within a single [OpenGL array texture](https://wikis.khronos.org/opengl/Array_Texture).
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
