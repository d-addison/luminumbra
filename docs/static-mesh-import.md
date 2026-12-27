# Static mesh import

`asset_processor source.glb output.lmesh` compiles unskinned glTF 2.0 geometry
into a static `.lmesh` file. Both `.gltf` and `.glb` inputs are accepted.
Positions remain in glTF's right-handed, Y-up coordinates and meter units.

The importer traverses the default scene, composing each node's transform with
its ancestors. Each mesh instance contributes geometry in scene coordinates.
Normals use the inverse transpose of the composed transform, and negative
determinants reverse triangle winding. Static shear is baked into the vertices.
The importer checks each local transform before composition. A zero scale between
two rotations remains invalid even if rounding makes the product appear invertible.

When no default scene is declared, a single scene is unambiguous and is used.
Multiple scenes require an explicit default. Documents without scenes use their
root nodes; a library with neither scenes nor nodes imports each mesh definition
once at identity. An empty selected scene does not fall back to unused meshes.

This command produces one combined mesh. It flattens node hierarchy and object
identities. Ordinary opaque geometry still uses LMSH and loads as OPAQUE with
zero emission. LMS2 remains reserved for skinned meshes, and LMS3 carries the
optional per-vertex baked wear channel described [below](@ref static-mesh-wear).
MASK, BLEND and emissive materials use LMS4 (`--bake-wear` cannot be combined
with an LMS4 material/glass trailer).

Static `--kit` geometry with [wind weights](@ref prop-kit-wind) alone uses LMS5.
The index buffer is followed by four normalized bytes per vertex for trunk,
branch, flutter and phase. The exact length is `28 + 36 * vertices + 4 * indices`.
The wind and baked wear formats have distinct magic values and cannot be
combined in a single mesh.

For [visibly growing plants](@ref prop-kit-plant-growth), LMS6 adds one
little-endian binary32 growth order per vertex after the entire wind
stream. The first float is at byte `28 + 36 * vertices + 4 * indices`.
The exact length is `28 + 40 * vertices + 4 * indices`. Readers reject
nonfinite values and values outside [0, 1]. The 32-byte vertex records,
index offsets and wind tuples are unchanged. Models without growth order
keep their original format and bytes.

LMS4 retains the 28-byte header and LMSH geometry offsets. A 40-byte record
after the indices holds a 32-bit alpha mode (0 OPAQUE, 1 MASK, 2 BLEND) and
nine floats for base RGBA, cutoff, linear emissive RGB and intensity in [0, 8]
without clipping the RGB factor. Static prefabs store materials and textures
separately from shared LMSH, LMS3, LMS5 or LMS6 geometry. For a standalone kit with distinct
materials, compile each draw with `--kit --primitive N`. Combined multi-material
geometry, wind, wear and library meshes retain their external material bindings.

A textured LMS4 kit adds a 16-byte `KTX1` record immediately after the material.
The tag is followed by three unsigned 32-bit fields giving the zero-based source
material index, map flags (1 for base colour, 2 for emission) and generated LOD
number. Zero selects the mesh's own `.lmesh.textures.json` index. Generated
levels 1 through 4 use the base mesh's index and KTX2 files. Both maps use the
compiled UVs. The loader checks the requested roles, byte counts and digests
before adoption. Older records without this tag require no texture sidecars.

[Refractive glass](@ref prop-kit-refractive-glass) adds a 56-byte trailer
at the end of an LMS4 BLEND mesh. Its `GLS1` tag precedes eight floats in order
of transmission, IOR, thickness, attenuation distance (0 encodes infinity),
linear attenuation RGB and roughness. Five unsigned 32-bit source texture
indices follow for base colour, metallic-roughness, emission, thickness and
transmission. Each index is stored plus one, with zero indicating no map.
All maps use a single UV set. Older exact-size readers reject the trailer.
Existing extension-free files retain their original bytes.

At runtime, visible BLEND instances skip opaque depth writes and enter the
weighted glass pass. The base factor and texture alpha multiply to determine
coverage. MASK instead tests that product against the cutoff, and OPAQUE ignores
alpha. Both deferred and glass draws multiply linear emissive RGB by the decoded
mask and strength before lighting or resolve. A `luminumbra.emission.v1` profile
supplies its own colour and intensity over the source mask. Use a static prefab
for additional optical maps referenced by source glTF indices in `GLS1`.

With a `GLS1` trailer, roughness widens the blur of the lit opaque snapshot.
The index of refraction and transformed thickness control the sample offset.
The transmitted colour is multiplied by
`attenuationColor ^ (worldThickness / attenuationDistance)` per channel.
Omitting the distance disables absorption. Transmission blends this result
with the tinted surface contribution before the Fresnel highlight. Base alpha
controls coverage independently. Without the trailer, BLEND instances use
the legacy glass tint and highlight.

**Known OIT limitation.** A transparent object behind a pane is absent from
the opaque snapshot. Its image cannot be refracted, blurred or tinted through
that pane. Overlapping glass shares the same snapshot and contributes to a
weighted average. Use opaque or masked geometry for details that must appear
in the refraction.

Selected primitives with differing compiled material records cannot share a
single output. Use `--primitive N` for each part. This zero-based index counts
source primitives across mesh definitions. Every selected scene instance of
that primitive contributes to the output.

Each selected primitive must provide indexed triangles, `POSITION`, `NORMAL`
and the base-color material's texture-coordinate set (set zero without a
base-color texture). Refractive glass uses the UV set of its bound maps even
when base colour is flat. For ordinary materials, `KHR_texture_transform`,
including its coordinate-set
override, is baked into the single output UV lane. Missing requested coordinates
are an error. Separate normal/ARM map coordinates and arbitrary shader graphs
are not represented by this format; prepare maps using the same coordinates.

Conversion refuses unsupported required extensions, GPU instancing descriptors,
morph targets, animations on unskinned documents, singular transforms, sparse or
malformed attributes and indices, and nonfinite geometry or bounds. Bake a static
pose, expand sparse accessors or realize procedural instances before conversion.
Diagnostics identify a rule and, where applicable, the source node and primitive.
An invalid selected primitive fails the entire conversion.

Required attributes and indices need explicit buffer views. Check the buffer
payload, component alignment, stride and final element extent when the importer
reports `mesh.buffer` or `mesh.accessor`. Validation failures occur before opening
the output, preserving an existing mesh. The CLI reports a nonzero exit status on
failure. For atomic publication, build and validate in a separate directory.
Output I/O errors and multi-file LOD builds can leave partial results.

Identity geometry retains its existing binary layout. Skinned inputs use the
separate [character asset path](character-assets.md).

## Embedded materials and instancing

For an embedded cutout, use the authoring service's `glb-static-prefab-v1`
profile. Each draw keeps local LMSH vertices. The prefab descriptor carries
the hierarchy, material and texture bindings. The runtime composes the matrices
once and selects winding per instance. Bake local shear before exporting to this
profile. World shear from a rotated child under a nonuniform parent is supported.

The [headless qualification record](assets/prefab-runtime/20261217/verification.json)
identifies the installed tools and generated fixtures used to compare the baked
geometry with runtime bounds, normals, winding and cutout coverage.

## Baked wear channel (LMS3) {#static-mesh-wear}

`asset_processor source.glb output.lmesh --bake-wear` writes an optional LMS3
mesh. The flag is off by default, so every existing command keeps producing the
same LMSH bytes. LMS3 is the LMSH layout with the magic `LMS3` and one extra
block after the indices: four unsigned bytes for each vertex, in vertex order.
The file size is `28 + 36 * vertices + 4 * indices`. Bytes four onward of an LMS3
file that was baked from the same input as an LMSH file match that LMSH file.
`--emit-lods` bakes every LOD separately from its own simplified geometry.
Readers that only know LMSH refuse LMS3 by its magic, and the prefab manifest
records the format as `LMS3`, so an old mesh is never reinterpreted.

| Byte | Name | Meaning |
|------|------|---------|
| 0 | convex | Strongest convex edge turn at the vertex position. 255 is a right angle or sharper. |
| 1 | concave | Strongest concave edge turn. Same scale. |
| 2 | cavity | Ambient openness. 255 is fully open, lower values are enclosed. |
| 3 | relief | Height against the one ring of neighbours. 128 is flat, higher is a local bump. |

The bake is deterministic. It uses IEEE add, subtract, multiply, divide and square
root only, a literal table of sixteen ray directions, and sorts with a total order.
Equal input gives equal bytes, and the result does not depend on vertex order.

1. Vertices at one exact position are welded into a group. Every vertex of a group
   receives the same four bytes, so hard-edged meshes with split normals have no
   seams in the wear.
2. Each edge shared by exactly two triangles gets a turn value
   `clamp(1 + dot(uA, uB), 0, 1)`, where `uA` and `uB` are the unit vectors
   from the edge to the far vertex of each triangle, perpendicular to the edge.
   It is 0 for coplanar faces and 1 at a right angle. The face normal is oriented
   to agree with the vertex normals, then the edge is convex when the far vertex of
   the other triangle lies behind that face and concave otherwise. A group keeps the
   maximum convex and maximum concave turn over its edges. Border and non-manifold
   edges contribute nothing.
3. Cavity casts sixteen cosine-distributed rays, at least ten degrees above the
   tangent plane, around the group's averaged normal. A ray is as long as 0.2 of the
   bounding box diagonal and starts 0.002 of the diagonal above the surface. The
   cavity is `255 * (1 - hits / 16)` against a median-split bounding hierarchy.
4. Relief is the normal component of the vertex minus the mean of its distinct
   neighbours, divided by the mean edge length, clamped to [-1, 1] and stored around 128.

The bake refuses meshes above 262144 triangles with an import error and leaves any
previous output in place. Analytic expectations covered by the unit tests: every
cube corner is convex 255, concave 0 and cavity 255; a floor meeting a wall has
concave 255 at the crease with a lower cavity than the open floor; a flat grid
interior has relief 128.
