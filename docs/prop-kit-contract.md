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

`tools/blender/validate_glb.py --profile ordinary|kit|morph` selects the rule set.
`ordinary` is the asset processor's mesh profile and is unchanged. `kit` adds the
material rules below. The `morph` profile adds the morph subset to the core
kit rules and keeps its extension ban. Only static `kit` glass
admits the three material extensions below. Other extensions, including
`KHR_materials_emissive_strength`, remain outside this profile.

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
shading and coverage rules.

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

### Emission

Core `emissiveFactor` (three finite numbers in [0, 1]) and `emissiveTexture` are
admitted. Intensity above 1 cannot be expressed in core glTF, so it travels as
`materials[i].extras.luminumbra_emission = {"intensity": n}` with `n` in [0, 8].
The prefab compiler pins the `luminumbra.emission.v1` intensity to the material
in the immutable generation. The renderer multiplies the linear RGB factor by
the sampled emission mask and the intensity. A positive intensity needs a nonzero
factor or a texture. A texture alone uses a white multiplier. Core emission
without this companion keeps its glTF factor and a unit multiplier.
Unknown `luminumbra_*` extras keys are refused by the kit validator.

### Static morph targets

`--profile morph` admits the `.lmorph` subset from
[static morph assets](static-morph-assets.md): 1 to 64 targets of dense float VEC3
POSITION and NORMAL deltas with the base vertex count, one mesh with one triangle
primitive, base attributes limited to POSITION, NORMAL and TEXCOORD_0, and no
sparse data, skin, animation, tangent, vertex colour or extra UV set. Mesh weights,
when present, have one entry per target. The `ordinary` and `kit` profiles still
refuse morph targets.

## What the renderer draws today {#prop-kit-renderer-status}

- Compiled static prefabs draw OPAQUE and MASK surfaces in the G-buffer. BLEND
  meshes keep their original indices, winding and texture coordinates in the
  same weighted OIT accumulation and resolve as glass panes. The base color
  tints the opaque scene and its alpha multiplies sampled texture coverage.
- Authored emission reaches lighting through the authored surface buffer for
  opaque and masked materials. Glass adds emission before OIT weighting.
  The standalone `asset_processor` also records the alpha mode, emissive RGB
  and intensity in material-bearing static `.lmesh` files. Refractive parts
  also carry a versioned glass record.
- The world content kit loader has no renderer consumer yet.
- Morph targets are compiled by `asset_processor` into `.lmorph` and evaluated on
  the CPU, but no kit part is wired to that path yet.
