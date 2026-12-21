# Character assets and animation clips

`asset_processor source.glb character.lmesh` compiles a selected skinned scene
to LMS2 and writes sibling `character.<clip-name>.lanim` files. The tool
accepts `.gltf` and `.glb` sources through the same importer; the runtime loads
the compiled assets.

One compiled LMS2 represents one active skin. The importer follows each selected
mesh node's skin reference; unused skin definitions do not choose the palette.
Multiple active skins and unskinned attachments require separate assets.
Joint transforms determine skinned placement; glTF mesh-node transforms do not.

The skeleton contains every joint ancestor, including non-joint armature and
helper nodes, in parent-before-child order. Vertex influences and inverse binds
are remapped together. Ancestors can carry animation tracks. The combined palette
must form one tree of at most 256 transforms. A declared glTF skeleton must
contain every joint. Supply exactly one dense, unnormalized float MAT4 inverse
bind per skin joint. The importer and LMS2 reader require finite affine matrices
whose absolute linear determinant exceeds `1e-12` times the product of the three
column lengths. Non-joint helpers receive identity inverse binds.

Supply consecutive pairs of `JOINTS_n` and `WEIGHTS_n` starting at zero.
Indices must be unsigned bytes or unsigned shorts in range, even in zero-weight
lanes. Weights may be floats or normalized unsigned bytes or shorts. The importer
rejects negative or nonfinite weights and repeated positive weights for one
joint, including in discarded lanes. A single set keeps its lane order.
With multiple sets, the importer keeps the four largest weights in descending
order, breaking ties by lower set number and then lower lane. The separate
Blender export profile in `tools/blender/validate_glb.py` still requires one set.

The retained sum must be positive and fit a float. The importer divides by that
sum and distributes 255 units by largest remainder, breaking ties by output
lane. The stored bytes sum to exactly 255. Decoding them as fractions of 255
gives a unit sum within `1e-6` in float arithmetic, with less than `1/255`
absolute quantization error per retained weight.

Matrix-form bind nodes are decomposed into translation, rotation and signed
scale. Nonfinite or singular transforms, joint shear, duplicate joint identities,
invalid inverse binds, malformed skin attributes and unsupported required
extensions fail conversion. Matrix decomposition accepts orthogonality error up
to `1e-5` in normalized matrix columns. Joint and ancestor names currently use
32-bit FNV-1a identities; duplicates and hash collisions require distinct names.
Persistent authoring IDs are not represented in LMS2.

The output bounding sphere covers the quantized skin in its default bind pose.
It is not an animated-bounds guarantee. Renderer fidelity under animated scale,
morphs, sockets, retargeting, IK and physical animation need their own contracts.
The separate [static morph asset profile](static-morph-assets.md) adds owned
geometry and CPU weight evaluation. Skinned morphs, animated weights and renderer
integration remain outside that profile and are still required for a complete
character baseline.

## Skinned body LODs

Declare one `asset.extras.body_role` per character or creature GLB and set
`meshes[].extras.body_lod` to an integer on every mesh. See the
glTF schema supplement (`docs/schemas/skinned-body-lods.schema.json`).
Instance all levels with the same skin in the selected scene. Multiple meshes,
primitives and instances at one level share that level's triangle allowance.
Use `python3 tools/blender/validate_glb.py source.glb` followed by
`asset_processor source.glb character.lmesh`. Supply authored geometry for each
level and omit the static `--emit-lods` option. Untagged legacy skins retain
their single-mesh LMS2 version 1 layout.

| Role | LOD0 | LOD1 | LOD2 | LOD3 | Final target |
| --- | ---: | ---: | ---: | ---: | ---: |
| `player`, `npc` | 50,000 | 30,000 | 17,500 | 10,000 | 5,000–8,000 |
| `large_creature`, `hero_creature` | 50,000 | 30,000 | 17,500 | 10,000 | 5,000–8,000 |
| `creature`, `mob` | 35,000 | 21,000 | 12,250 | 7,000 | ≤5,600 |

LOD0 through LOD3 are mandatory. Counts must stay positive and never increase.
The percentages apply to the role cap even for smaller assets. The upper end
of the final target is a hard ceiling. Smaller tails such as a large creature
with 40,000 / 20,000 / 10,000 / 4,000 triangles are valid. Supply LOD4 exactly
when LOD3 exceeds the final ceiling. LOD4 must meet that ceiling.

| Budget | LOD0 | LOD1 | LOD2 | LOD3 | LOD4 |
| --- | ---: | ---: | ---: | ---: | ---: |
| Expanded or retained bones | 128 | 96 | 64 | 32 | 24 |
| Positive influences per vertex | 4 | 4 | 2 | 1 | 1 |

The importer counts positive source weights across all sets before quantization.
For coarse meshes it collapses optional finger, facial and twist leaves first,
then removes optional leaves in reverse expanded order until the palette fits.
Every removed joint maps to its nearest retained ancestor. Equal slots merge
and weights are normalized to 255 with deterministic remainder assignment.
Declare gameplay frames and sockets through the sibling `.body_rig_source.json`.
Every bound role and its ancestors must fit every palette, including the bound
parents of virtual roles. An impossible palette fails import. Rig readback
checks all bindings against the stored slots.

LMS2 version 2 keeps the base geometry and full skeleton, then appends the role
index in schema order and total level count as two little-endian `u32` values.
Each successive level stores three `u32` counts for slots, vertices and indices,
followed by ascending full joint indices (`u32`), 40-byte vertices referencing
compact slots, then triangle indices (`u32`). The rig manifest covers the entire
file. The sphere includes every level in the bind pose. At 10, 25, 50 and 100 m
the renderer switches to the next available mesh and gathers its matrices from
the full pose. Local first-person geometry retains its LOD0 interior mask.

## Clip versions

LANM has a 16-byte file header:
magic, version and track count as `u32`, followed by duration as `f32`.
Records use little-endian scalar fields on the supported platforms.

| LANM version | Track header | Playback |
| --- | --- | --- |
| 1 | Four `u32`: joint name hash, target type, key count, component count | Existing vector lerp and quaternion nlerp |
| 2 | Version 1 fields followed by a `u32` interpolation mode | Explicit STEP, LINEAR or CUBICSPLINE |

The importer writes version 2. Existing version 1 clips retain their original
playback math, and the committed legacy pose checksum remains applicable.
Consumers must support version 2 before using newly compiled clips; old consumers
refuse the new version. No committed clip files are rewritten by this change.

The single-rig skinned visual smoke deliberately writes version 1 to preserve its
original bytes and motion. Its CPU regression runs the same fixture producer used
by the visual scenario, reloads the mesh and clip through the runtime readers,
and checks legacy playback. Importer regressions separately exercise version 2
LINEAR, STEP and CUBICSPLINE clips.

Target types are translation `0`, rotation `1`, and scale `2`, with three
components for translation/scale and four XYZW components for rotation.
Interpolation modes in version 2 are STEP `1`, LINEAR `2`, and CUBICSPLINE `3`.
Each header is followed by `keyCount` float times, then float values. STEP and
LINEAR use one vector per key. CUBICSPLINE uses three vectors per key in glTF order:
incoming tangent, value, outgoing tangent. Tangents are multiplied by the interval
duration during Hermite evaluation; quaternion results are normalized without
changing the authored tangent signs.

STEP holds the previous value until the next key, including exact key boundaries.
LINEAR rotation follows the shortest spherical arc using the engine's deterministic
math approximations, with normalized lerp for nearly coincident keys. The angular
error regression limit is `0.001` radians. Legacy nlerp and pose blending retain
their existing arithmetic. Animation sampling keeps contraction disabled.

Times must be finite, nonnegative and strictly increasing; values must be finite.
Version 2 rotation keys must have unit length (squared-norm tolerance `0.001`);
legacy version 1 retains its nonzero-key requirement.
Import requires densely packed float accessors backed by aligned buffer views
for times and values. The importer refuses morph channels and tracks outside
the compiled skeleton. Clip names use
portable ASCII letters, digits, spaces, dots, underscores and hyphens, with no
trailing dots/spaces or case-insensitive duplicates.

The generated rig tests compare sampled local poses and skinning palettes to
a double-precision glTF reference with absolute component tolerance `2e-4`.
The mixed clip fixture samples five frames half a second apart, starting at
zero. For each joint in palette order it rounds local translation, XYZW rotation
and scale to thousandths (ties away from zero) and hashes each signed 64-bit
integer least significant byte first with FNV-1a. This qualification checksum
leaves the runtime's exact-bit pose checksum unchanged.

The importer validates all clips before opening any mesh or clip output. The
readers validate file sizes before allocating from counts and leave the caller's
previous asset intact on rejection. Multi-file writes and I/O failures are still
not atomic publication: callers needing generation guarantees must stage and
validate the complete result before publishing it.
