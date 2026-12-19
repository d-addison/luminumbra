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

Embed non-interlaced 8-bit RGB or RGBA PNGs or
[kit KTX2 images](@ref prop-kit-textures) in buffer views for these two maps
(up to 16,777,216 pixels each). Use the named UV set for each map. Each texel
covered by the material's indexed UV triangles counts once after sampler wrapping.
Unused atlas regions do not count. Percentiles use nearest rank and an even
median averages the middle two samples. Keep coverage within 67,108,864 texel
visits per material, including repeated triangles and colour checks.

Only the kit and morph profiles admit the material extensions
`KHR_materials_specular`, `KHR_materials_sheen` and `KHR_materials_clearcoat`
where the table allows them. Other material extensions, including transmission and
emissive strength, remain outside these profiles. Keep `tools/blender/kit_finish.py`
and `tools/blender/kit_finish.json` beside the validator for kit checks. The
processor embeds the same JSON limits at build time.

### Kit texture delivery {#prop-kit-textures}

Use an embedded PNG as before, or put `KHR_texture_basisu` on the glTF texture
and point its `source` to an embedded `image/ktx2` image. List the extension in
`extensionsUsed` and require it if there is no core PNG source. When both are
present the Basis image wins, including during finish validation. A broken
Basis image fails admission even if the PNG is valid. The ordinary GLB profile
is unchanged. Keep `tools/blender/kit_basis.py` beside the validator. For KTX2
inputs put `asset_processor` on PATH or set `LUMINUMBRA_ASSET_PROCESSOR` to the
executable so Python can use the same decoder as native admission.

`asset_processor part.glb part.lmesh --kit` emits `part.lmesh.textures.json`
and numbered `part.lmesh.N.ktx2` files. The default `--texture-mode bc` writes
direct BC payloads and `--texture-mode basis` writes Basis Universal ones.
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

| Map | Kind | Format | Maximum RMS error per channel |
| --- | --- | --- | ---: |
| Base colour, emissive | `color`, `emissive` | BC7 sRGB | 10 (alpha 4) |
| ORM | `orm` | BC7 | 8 (alpha 4) |
| Tangent normal | `normal` | BC5, red and green | 8 |
| Image used only for occlusion | `mask` | BC4 | 8 |
| Linear HDR data | `hdr` | BC6H unsigned float | 5% of the RGB RMS |

BC7 blocks come from the slowest UASTC search transcoded for the lowest BC7
error. BC4 and BC5 use the Basis BC4 encoder and BC6H uses its fast encoder.
An image shared between occlusion and metallic-roughness stays ORM. No glTF
material slot carries HDR. Use `asset_processor --encode-ktx2 hdr in.hdr
out.ktx2` and `--decode-ktx2 KIND in.ktx2 out` to convert one map of any kind.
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
The software GL gate compares the same triangle rendered from PNG and from
both KTX2 modes, with desktop formats and with forced RGBA8. Coverage must be
identical. Over
covered RGB samples the mean absolute error must be at most 5 and the maximum
at most 20 in 8-bit output.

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
