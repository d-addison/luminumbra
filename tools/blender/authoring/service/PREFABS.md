# Static prefab compilation

Service 0.3 adds the optional `glb-static-prefab-v1` profile. It compiles local
meshes, textures and a `luminumbra.asset.prefab.v1` descriptor in one immutable
generation. Use the same sidecar and commands as the [build service](README.md),
with `profile` set to `glb-static-prefab-v1`. Every source mesh, material and scene
node needs its persistent correlation ID. The prefix `slot:` is reserved for vignette empties.

This is an asset compilation contract. The optional
[compiled prefab runtime](../../../prefab_runtime/README.md) loads a pinned
generation into an ECS hierarchy and provides an installed headless inspector.
Rendering, runtime components and engine frames in Blender remain unavailable.
The service's `prefab_runtime_instantiation` capability remains false: it does not
run or discover the separately installed runtime consumer.

## Story slots

Set the collection's string property `vignette_kit` to the kit ID and add
empties named `slot:<pool>`. The pool is a key in `bindings.vignette_slots`
of the kit's variation sidecar. Blender suffixes such as `.001` let multiple
slots share one pool. The collection may also contain static geometry.
Use Mark / Refresh Asset IDs and compile with the static prefab profile.
Each slot keeps its own ID across renames. Set `vignette_id` on the collection
to override the ID derived from the asset.

An empty defaults to one cosmetic piece on the ground. Apply scale and
use only rotation about the vertical axis. The compiler composes parent
transforms in glTF Y-up space and writes position in metres and yaw in
degrees. To place interactive loot, set the empty's `slot_options` string
property to JSON like the following.

```json
{"id":"cache","class":"authority","support":"ground","count":[1,1],
 "position_jitter":[0.25,0,0.25],"yaw_jitter":20,"loot_hook":"rations",
 "story":{"neglect":0.7},"story_jitter":{"neglect":0.1},"trace_stamps":["drag"]}
```

The service publishes `vignette.json` with the prefab and pins both in the
generation manifest. Pool membership, culture filtering and loot references
are checked when the kit is available. Collections participating in a linked
storyline may also set `vignette_storyline` (JSON object with `story_seed`,
`order`, and optional `previous`, `next`, `trace_stamps`, `story`, and
`story_jitter`) to emit the closed `storyline` section validated by
`luminumbra_author.vignette.link_storyline`. See
`docs/schemas/vignette.v1.schema.json` and `docs/prop-kit-contract.md` for
the placement contract.

## Geometry and placement

The selected default glTF scene supplies the hierarchy. The descriptor records
node IDs, parent relationships, local column-major matrices and references
to shared meshes. A null parent identifies a scene root. Coordinates remain glTF
right-handed Y-up meters. Consumers
compose parent transforms once; meshes contain local-space geometry. Each node
also records its world-space handedness for winding selection.

Each material primitive compiles to an LMSH draw. Identical evaluated geometry
with one mesh ID shares compiled draws, including when an exporter stores its
attributes at different buffer offsets. Attribute representations and element
bytes must agree; different geometry under one ID is refused. Mirrored instances
retain their local transforms and share geometry with ordinary instances.

The initial vertex layout retains position, normal and one selected UV set.
All material maps must use that set and the same texture transform. The draw
records `uv_transform_baked: false`: LMSH contains the original selected UVs.
Apply the material's texture coordinates when sampling. Do not replace geometric
UV derivatives with derivatives of transformed sampling coordinates when deriving
the normal-map basis. Renderer fidelity for this contract requires separate
qualification.

Invalid topology and nonfinite attributes are refused by the native compiler and
output readback. The profile also refuses shear, singular transforms, cycles,
repeated scene nodes, skins, morphs, animation, sparse accessors, vertex colors,
tangent attributes and unregistered scene components. Bake or select a separately
qualified profile explicitly when those features are required.

## Materials and textures

The descriptor preserves a declared metallic/roughness material: linear factors,
base color, normal strength, occlusion strength, emissive values, alpha mode,
alpha cutoff and double-sidedness. Texture records identify compiled LTEX files,
color/data interpretation, sampler settings and map coordinates. Color and
emissive images use the compiler's sRGB mode; normal and data maps use their
respective linear modes. This profile accepts embedded PNG and JPEG images.

Samplers retain glTF wrap/filter enumerants. Omitted values resolve to repeat,
linear magnification and trilinear minification. Ordinary prefabs accept
`KHR_texture_transform`. Kit finishes and explicit emission strengths select
kit admission for the entire source GLB. Bake transforms for that profile
and use the factor limits in `docs/prop-kit-contract.md`. The compiler checks
the material-index readback against source fields and binds it by persistent
material ID. Optional `emissive_strength` scales the linear factor and sRGB
mask independently of `finish`, defaulting to 1. The `subsurface` finish
retains thickness, attenuation colour and distance, and diffuse transmission.

For textured MASK materials, coverage-preserving mip construction uses the
authored cutoff divided by the base-color alpha factor. The descriptor retains
both authored values for runtime evaluation. Fully discarded textured cutouts
are refused. This requires the qualified native compiler's `--alpha-cutoff`
support; a manifest hash alone does not establish feature compatibility. LTEX
version 1 remains unchanged. OPAQUE and BLEND interpretation belongs to the
consumer; compilation does not qualify transparent rendering or picking.

## Limits and publication

The profile bounds the GLB JSON to 1 MiB, the selected hierarchy to 4,096 nodes,
each mesh to 64 primitives and compilation to 128 mesh/texture outputs plus the
descriptor and optional vignette sidecar. Image dimensions
must be from 1 through 4,096. Source snapshots and complete output sets each
remain bounded to 256 MiB. Reused attribute extraction has a separate processing
budget. Derived compiler inputs are materialized one at a time and removed after
readback rather than duplicating the complete source buffer for every draw.

Every mesh and complete texture mip chain is validated before publishing the
descriptor and generation. Receipts record each compiler input digest, arguments,
output hashes and actual byte/count metrics. Any failed part, cancellation or
stale source revision preserves the previous generation. Consumers retain their
generation ID; there is no automatic collection of published generations.

## Qualification

Portable tests cover extraction, identity conflicts, malformed outputs and
multipart publication failures. Run the installed native consumer separately:

```sh
python tools/blender/authoring/service/tests/native_prefab.py --service /your/install/luminumbra-author --toolchain /your/install/toolchain.json --output /fresh/evidence/directory
```

The native fixture uses transformed shared instances, mirrored placement, two
materials, alternate UV coordinates, normal data and alpha coverage. It compares
repeat output identity, decodes mesh/texture data, checks source edits with
unchanged installed compiler/library hashes and tests last-generation retention.
Run and record each host/compiler profile independently. Screenshots, GPU memory,
lighting fidelity and production content require their own acceptance evidence.
