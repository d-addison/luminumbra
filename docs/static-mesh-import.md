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
zero emission. MASK, BLEND and emissive materials use LMS3. LMS2 remains
reserved for skinned meshes.

LMS3 retains the 28-byte header and LMSH geometry offsets. A 40-byte record
after the indices holds a 32-bit alpha mode (0 OPAQUE, 1 MASK, 2 BLEND) and
nine floats for base RGBA, cutoff, linear emissive RGB and intensity. The
`luminumbra.emission.v1` intensity comes from
`extras.luminumbra_emission.intensity` in [0, 8] and can exceed one without
clipping the RGB factor. The consumer supplies texture bindings. Static
prefabs store materials and textures separately from shared LMSH geometry.

[Refractive glass](@ref prop-kit-refractive-glass) adds a 56-byte trailer
only after a BLEND record. Its `GLS1` tag precedes eight floats in order
of transmission, IOR, thickness, attenuation distance (0 encodes infinity),
linear attenuation RGB and roughness. Five unsigned 32-bit source texture
indices follow for base colour, metallic-roughness, emission, thickness and
transmission. Each index is stored plus one, with zero indicating no map.
All maps use a single UV set. Older exact-size readers reject the trailer.
Existing extension-free files retain their original bytes.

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
