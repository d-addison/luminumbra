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
It does not guarantee animated bounds. The separate
[static morph asset profile](static-morph-assets.md) covers CPU evaluation of
unskinned geometry.

## Skinned morph targets

Use the explicit `skinned_morph` validation profile and the matching compiler
switch. Ordinary skin, kit and static morph conversions keep their existing
restrictions. The shared triangle fixture exercises both paths.

```sh
python3 -I -B tools/blender/validate_glb.py --profile skinned_morph test/fixtures/skinned_morph.glb
build/release/bin/asset_processor test/fixtures/skinned_morph.glb creature.lmesh --skinned-morph --emit-lods
```

Supply one embedded GLB buffer without extensions, one skin with inverse binds
and one instance of one indexed triangle primitive. Use dense float POSITION,
NORMAL and TEXCOORD_0 with one JOINTS_0 and WEIGHTS_0 pair. The limits are
one million vertices and three million indices. Each of the one to four targets
supplies POSITION, NORMAL or both as dense, finite, unnormalized float VEC3
deltas matching the base vertex count. Missing streams contribute zero.
Give each target a distinct name in `mesh.extras.targetNames` in target order.
Use 1–63 printable ASCII bytes without leading or trailing spaces.

Mesh and node defaults, when present, each have one finite value in [0, 1] per
target. Node defaults take precedence, followed by mesh defaults and then zero.
Weights are independent. A clip may contain one `weights` channel on the mesh
node alongside the joint tracks. Its STEP or LINEAR sampler uses tightly packed
float SCALAR streams. Each strictly increasing nonnegative time has one complete
set of weights in target order. Cubic interpolation remains available for joint
tracks only.

The compiler preserves source vertex order, including equal base vertices with
different deltas. Bind bounds include simultaneous target displacement. With
`--emit-lods`, `creature.lod1.lmesh` and `creature.lod2.lmesh` retain all
vertices, influences and targets. Only the index list is simplified, aiming for
half and a quarter of the original triangle count within 10% relative error.
Topology can prevent reduction. An empty result uses the original indices.
Select the desired mesh path explicitly and share the base clips across levels.
Use LOD0 when variants are absent. This profile emits no coarser levels.

LMS2 version 2 inserts a u32 target count immediately after the 36-byte header.
The original vertex, index and joint blocks follow. Each target then has a
64-byte zero-padded name and a float32 default. After all target records come
the target-major deltas in vertex order, six float32 values each (position XYZ,
normal XYZ). A clip with weights uses LANM version 3 and the version 2 track
layout. Target type 3 stores the target count as its component count and the
32-bit FNV-1a of the concatenated padded names in the joint hash field.
A missing track or mismatched count or signature leaves defaults in effect.

Fixed-tick sampling writes `Pose::morphWeights`. For replication between peers
using the same asset, copy its first `Skeleton::morph.count` bytes in target
order. Each byte is the nearest integer to 255 times the sampled weight,
rounding ties up. Spare lanes stay zero. Transport and asset identification
belong to the caller. Rendering divides the bytes by 255 and applies the
weighted deltas in bind space before the joint palette. Zero lanes skip the
addition. Normals are normalized after skinning, with a cancelled bind normal
falling back to the base normal. The body shadow caster uses the same positions.

## Clip versions

Ordinary skins still use LMS2 version 1. LANM has a 16-byte file header with
magic, version and track count as `u32`, followed by duration as `f32`.
Records use little-endian scalar fields on the supported platforms.

| LANM version | Track header | Playback |
| --- | --- | --- |
| 1 | Four `u32`: joint name hash, target type, key count, component count | Existing vector lerp and quaternion nlerp |
| 2 | Version 1 fields followed by a `u32` interpolation mode | Explicit STEP, LINEAR or CUBICSPLINE |
| 3 | Version 2 fields with one weights track | Joint playback plus STEP or LINEAR weights |

The importer writes version 2 for clips with only joint tracks.
Existing version 1 clips retain their original
playback math, and the committed legacy pose checksum remains applicable.
Consumers need version 2 support for newly compiled joint clips and version 3
for clips containing weights. Existing clip files need no conversion.

The single-rig skinned visual smoke deliberately writes version 1 to preserve its
original bytes and motion. Its CPU regression runs the same fixture producer used
by the visual scenario, reloads the mesh and clip through the runtime readers,
and checks legacy playback. Importer regressions separately exercise version 2
LINEAR, STEP and CUBICSPLINE clips.

Joint target types are translation `0`, rotation `1`, and scale `2`, with three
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
for times and values. Ordinary skin conversion refuses morph channels and tracks
outside the compiled skeleton. Clip names use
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
