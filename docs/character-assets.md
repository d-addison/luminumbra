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
and one instance of one indexed triangle primitive per level.
Use dense float POSITION, NORMAL and TEXCOORD_0 with one JOINTS_0 and
WEIGHTS_0 pair. The limits are one million vertices and three million
indices. Each of the one to four targets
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
different deltas. Bind bounds include simultaneous target displacement across
all levels. For an untagged mesh with `--emit-lods`,
`creature.lod1.lmesh` and `creature.lod2.lmesh` retain all
vertices, influences and targets. Only the index list is simplified, aiming for
half and a quarter of the original triangle count within 10% relative error.
Topology can prevent reduction. An empty result uses the original indices.
Select the desired mesh path explicitly and share the base clips across levels.
Use LOD0 when variants are absent.

For automatic distance selection, supply the authored body levels described
below and use `--skinned-morph` without `--emit-lods`. Each level has its own
geometry and deltas. Keep the vertex count at or below the index count and
use the same ordered names and effective defaults at every level. Animate the
LOD0 mesh node. The renderer applies those weights to the selected level in
both the main and shadow passes. All body budgets apply before morphing.

LMS2 version 3 keeps the 36-byte header, base vertices, indices, joints and
the complete version 2 body chain described below. For a standalone mesh,
the role and level count are `0xffffffff` and `1`, with no coarse records.
A `u32` target count follows the chain. Each target has a 64-byte zero-padded
name and a float32 default. The table is followed by one block per level in
ascending order starting at LOD0. Each block stores the deltas in target order,
then vertex order, with six float32 values per delta (position XYZ, normal XYZ).

A clip with weights uses LANM version 3 and the version 2 track layout.
Target type 3 stores the target count as its component count and the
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

The 16-byte LANM header stores magic, version and track count as `u32`,
followed by duration as `f32`.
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
Version 2 and 3 rotation keys must have unit length (squared-norm tolerance `0.001`);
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

## Creature delivery

A creature model reaches the game through `data/models/creatures/<id>/`. The
tests `CreatureModelAdmission` and `CreatureModelGate` run
`tools/assets/validate_creature.py`, which refuses a delivery that breaks any
rule below. Check one folder before committing it:

```
python3 -I -B tools/assets/validate_creature.py --delivery data/models/creatures/<id>
```

Each species row names its `coat`: `fur`, `feathers` or `none`. It decides how
light stretches across the animal, and a row without one is refused.

Add `--table data/common/creatures/presentation.json` to measure every species
that the table draws with this model, using its scale, joint proportions and
`gait_speed`. The repository check does this whenever the table exists.

`<id>.glb` (or `<id>.gltf` with its buffer embedded) must have:

- one skin of at most 128 joints counting ancestors, exported as translation,
  rotation and scale, facing +Z with +Y up, in metres
- `asset.extras.body_role` `creature` or `mob` and authored levels
  `mesh.extras.body_lod` 0 to 3, with at most 35,000, 21,000, 12,250 and 7,000
  triangles; a level 3 over 5,600 also needs a level 4 of at most 5,600 (the
  importer's limits)
- at most four influences per vertex, with weight sums within 0.0001 of one
- one opaque or masked material with base colour and normal textures
- looping clips named `idle` and `walk`, without root travel

`<id>.gait.json`:

```json
{
  "schema": "luminumbra.creature_visual.v1",
  "species": {
    "dusk_heron": {
      "source": "citation for the measurements below",
      "contact_sound": "creature_grovestrider_footstep",
      "profile": "ground",
      "speed_mps": 1.0,
      "speed_range_mps": [0.8, 1.2],
      "cadence_hz": [0.9, 1.1],
      "duty_factor": [0.55, 0.65],
      "height_m": [0.9, 1.1],
      "feet": {
        "foot_l": {"stance": [[0.0, 0.6]], "events": [0.0]},
        "foot_r": {"stance": [[0.5, 0.1]], "events": [0.5]}
      }
    }
  }
}
```

Cadence counts strides per foot per second. `stance` windows and `events` are
phases of the `walk` clip from 0 to 1, with one event where each window starts.
`feet` names the joint that carries each foot's sole. `height_m` bounds the
drawn height of the bind pose.

Every contact event must be handled. `contact_sound` (or a foot's own `sound`)
names an event with files in a `data/audio/*.bank.json` bank, or is `surface`,
which uses the footstep response of the material stood on. `surface` needs every
material in `data/common/physical_materials.json` to have a footstep fallback
that a bank can play. The runtime does not yet play creature contact events. A flyer uses `"profile": "flight"` with
`beats_per_cycle` in place of `duty_factor` and `feet`; its `walk` clip is the
wingbeat.

The check samples two strides of `walk` at 120 Hz while the body travels at the
species' speed. In stance, a sole may drift 2 cm horizontally and sit 2 cm above
or below the ground. It may never sink deeper, and the time it spends within
2 cm of the ground must be within 0.1 of the declared duty factor. Feet must
stay planted through `idle`.

The producer's motion approval is a separate `<id>.motion_review.json`. It names
the `reviewer`, gives `"verdict": "approved"` and records `source_sha256` and
`gait_sha256` (SHA-256 with CRLF read as LF for `.gltf` and JSON). Changing either
file voids it. Its schema is `luminumbra.creature_motion_review.v1`.

The `grovestrider` stand-in predates this gate. It is admitted only while its
source matches the digest pinned in the validator.

## Character models installed on a machine

The game shows a character model when a pack for the race is installed below
`game-assets/characters/<name>/character.json`. Nothing is committed and nothing
is needed: without a pack, or for a race with none, players keep the box
stand-ins and the own view has no body.

```json
{
  "schema": "luminumbra.character_pack.v1",
  "race": "dipsnout",
  "scale": 1.0,
  "clip_speeds_m_s": { "walk": 1.25, "jog": 3.6, "run": 6.0, "crouch_walk": 1.4, "crawl": 0.6 },
  "roles": {
    "player":  { "kit": "dipsnout_player.body_rig.manifest.json",
                 "albedo": "player_albedo.ktx2", "normal": "player_normal.ktx2",
                 "orm": "player_orm.ktx2",
                 "head_hidden": [{"first": 4200, "count": 900}, {"first": 1800, "count": 300}],
                 "hand": "grip_r" },
    "visitor": { "kit": "dipsnout_npc.body_rig.manifest.json" }
  }
}
```

- A role is `player`, `visitor` or `villager`. Player and visitor can substitute for one
  another. Only one pack per race may supply these roles. A villager-only pack never
  supplies a player. The player menu draws its choices from selectable races in `races.json`.
- A resident uses the exact pack folder named in `data/common/game/residents.json` and its
  `villager` role, with idle and walk clips. Install the village pair under `villager_a`
  and `villager_b`. They can share a race and have independent meshes and textures. Missing
  art leaves the standing box figure in place. Pack installation has no simulation effect.
- `kit` is the manifest of a published body kit. The `albedo`, `normal` and `orm`
  files are textures as described under
  [Textures of moving models](#textures-of-moving-models). All paths stay inside the pack.
- The kit needs an `idle` clip. It picks `walk`, `jog`, `run`, `crouch`,
  `crouch_walk`, `crawl`, `grip` and `wall_pull` by speed and stance, and a
  missing clip falls back to the nearest one (crawl to crouch walk to walk to
  idle). The `jog` is optional.
- `clip_speeds_m_s` is the ground speed in metres per second each locomotion clip
  (`walk`, `jog`, `run`, `crouch_walk`, `crawl`) was authored at, a number above 0 and at most
  20. Every locomotion clip the kit has needs one: the loader refuses a role that has a clip
  without a speed, and `tools/check_model_pack.py` reports it. The clip plays at
  ground speed / its authored speed, so its feet stay put on the ground at any speed (the
  rate is held between 0.1 and 2.5). They are the speeds of the clips, not the body's top
  speeds, which the simulation owns (`kBalancedSpeedsMmS` in `BipedGaits.h`, or a race's own
  `speeds_mm_s` in
  `races.json`). At its top speed the body plays each clip at this rate:

  | Clip | Authored, Lowhead / Dipsnout (m/s) | Body's top speed (m/s) | Rate |
  | --- | --- | --- | --- |
  | `walk` | 1.25 / 1.25 | none of its own, shown below 2 | |
  | `jog` | 3.62 / 3.6 | 3.6 | 1.0 |
  | `run` | 6.04 / 6.0 | 6.0 | 1.0 |
  | `crouch_walk` | 1.42 / 1.4 | 1.4 | 0.99 / 1.0 |
  | `crawl` | 0.6 / 0.6 | 0.6 | 1.0 |

  `tools/assets/character_kit.py` copies
  them from `clip_speeds_m_s` in `<name>.body_rig_source.json`, the character lane's source,
  and refuses a clip without one (the field is left out of the copy that goes to the
  asset processor).
- **Gaits**: below 2 m/s the walk is shown, above it the jog up to halfway between the jog's and
  the run's authored speeds (4.8 m/s for 3.6 and 6.0), then the run. A gait changes only when the
  speed is 0.15 m/s past the boundary, so a speed that hovers on a boundary does not flicker.
  A kit without a jog changes from the walk to the run where the rate changes least (the
  geometric mean of the two authored speeds, 2.7 m/s for 1.25 and 6.0); one with only some
  gaits uses those. Walk, jog and run are cycles of the same steps: when one gives way to another
  the new clip starts at the phase of the old one (fraction of its length), and the old one
  runs on at its own rate for the blend, so the feet go on from where they were. Author the
  three clips with the same foot first. Crouching, crawling, grip and wall pull are not gaits.
- Footsteps: the sounds of the player's feet and the tracks come from the simulation's stride
  (body sound events), not from the clip, so the clip choice and phase change nothing there;
  the animals' steps follow the drawn foot contacts of their walk clip, in separate code.
  The clip cadence now follows the authored speeds while the sound cadence follows the body's
  stride, so they match in pace only as far as the two agree.
- `head_hidden` is the triangle range of the own view that is left out (the head and the neck's
  skin), as `first` and `count` in whole triangles of indices, one entry for each detail level
  with the full detail first. `hand` is the kit socket that carries the held item.
- The manifest of an installed pack is its own digest; the files it lists are
  still checked. A pack that cannot be used is reported at start and skipped.

### Optional held actions

Put `<model>.actions_source.json` beside the GLB or glTF. Its two fields are
`"schema": "luminumbra.actions.v1"` and `entries`, an array of up to 256 rows.
For each item and action, supply both `realistic` and `animated` styles, each with an
`upper` and a `full` variant. The character recipe's `action_style` selects one style
for all roles and defaults to `realistic`. A single upper row looks like this.

```json
{
  "item": "tool", "action": "chop", "style": "realistic", "variant": "upper",
  "clip": "swing", "rate": 60, "first": 0, "last": 60,
  "mask": {"spine": 0.25, "chest": 0.75, "upper_arm_r": 1, "forearm_r": 1, "hand_r": 1},
  "grip": "grip_r", "contact": "grip_r",
  "markers": [{"kind": "sound", "frame": 6}, {"kind": "hit", "frame": 30},
              {"kind": "link", "frame": 51}],
  "pivots": [{"id": "hinge", "parent": null, "axis": [0, 0, 1], "point_m": [0, 0.1, 0],
              "keys": [[0, 0], [60, 20]]}],
  "camera": [[0, 0, 0, 0], [30, 1, 0, 0], [60, 0, 0, 0]],
  "response": [20, 4, 0.03]
}
```

- Name the clip as exported. Frames are absolute in that clip, inclusive, at `rate` frames
  per second. All four rows share timing, up to 32 ordered `hit`, `link`, `sound` or `flame`
  markers, sockets and pivots. Different events can share a frame. At every hit, the two
  styles of each variant must place the grip and contact frames identically.
- Use the rig's bound socket IDs. The grip must match the role's `hand`. For `upper`, give
  the rig's role IDs weights above zero through one. Give the grip role weight one and omit
  the root, support chains and their ancestors. Unmapped children inherit their parent's
  weight. For `full`, set `mask` to `"full"`. Movement keeps control of root translation.
- Up to three pivots can rotate around unit axes through points in metres. List parents
  first. A null parent means item space. Keys hold frame and angle in degrees. Camera keys
  hold frame, pitch, yaw and roll in degrees. Curves interpolate linearly. Empty arrays
  disable curves. Response holds stiffness, damping and the displacement limit in metres.
- The processor checks decoded motion against imported motion at 480 Hz and at every
  marker. It publishes `<model>.actions.json` with the generation's `manifest_sha256`.
  The character compiler updates that digest after reordering head triangles and writes
  the action file's relative `file` and `sha256` in each role's `actions` object. Omitting
  that object leaves the role on its ordinary movement clips.

### Named contacts and moving item parts

Use `luminumbra.actions.v2` for items with an explicit tip, named markers or sliding parts.
Every entry adds a `tip` such as `{"point_m":[0,0,1],"pivot":"blade"}`. Give the rest
point in metres relative to the grip. Set `pivot` to the carrying part or `null` for a
rigid item. The model scale moves the grip. The held item keeps its own dimensions.

- Give simultaneous hits different names, such as `{"frame":30,"kind":"hit","name":"edge"}`
  and `{"frame":30,"kind":"hit","name":"haft"}`. Names are optional. Each combination of
  frame, kind and name must be unique. These markers drive presentation only.
- List up to 32 pivots, parents first. The optional `motion` defaults to `"rotate"`.
  Use `"translate"` for a button or slide. Its key values are distances along the unit
  axis in metres. Keep markers, pivots and the tip identical across variants and styles.

The processor compares the final joint and socket positions and the articulated tip over
the allowed model scales, with the action applied to the bind pose and movement clips.
Joint and socket errors can reach 1 mm and the tip error can reach 2 mm. At hits these
limits halve. For v1 the processor bounds motion within one metre of the grip in every
direction. Use v2 for longer items. Character packs have a 256 MiB budget for decoded
animation tracks and key data across roles, including staged and bound copies.

## Textures of moving models {#textures-of-moving-models}

People, animals and the player's own body use the same three textures: `albedo` (sRGB),
`normal` (OpenGL, +Y up) and an optional `orm` (red occlusion, green roughness, blue metal).

| Rule | Limit |
|---|---|
| Shape | Square, the side a power of two from 4 to 4096 pixels |
| Mip levels | All of them, down to 1 x 1 |
| File | `.ktx2` (recommended), or `.ltex` version 1 with four channels |
| Set | `normal` and `orm` need an `albedo`; each may have its own size |

Make the files with the asset processor, which adds the mip levels:

```
asset_processor --encode-ktx2 color  base.png   name_albedo.ktx2
asset_processor --encode-ktx2 normal normal.png name_normal.ktx2
asset_processor --encode-ktx2 orm    orm.png    name_orm.ktx2
```

A `.ktx2` stays compressed on the graphics card (BC7, and BC5 for normals), at one byte per
pixel. A `.ltex` takes four. An `.ltex` of 256 x 256 may have a single mip level; sets of only
such plates share one array, as the shipped animals do.

The file always holds the largest size. The game loads the mip levels it needs:

| Graphics preset | Largest side | Memory for all moving models |
|---|---|---|
| Low | 512 | 32 MiB |
| Medium | 1024 | 64 MiB |
| High | 2048 | 192 MiB |
| Ultra | 4096 | 384 MiB |

The memory is also never more than a quarter of the texture pool. Within the limit a model
gets about two texels for each pixel of its height on screen, so a distant or small one holds
a small copy. Every model keeps a copy of 128 pixels from the start and shows it until a
larger one is complete; larger copies arrive at 2 MiB per frame at most. When the models on
screen want more than the budget, the one with the most texels per pixel is halved first,
until all fit. A model that has not been seen for 300 frames gives its large copy back.

A texture that cannot be used is an error in the log with the file and the reason, and the
model is drawn with a magenta and black checker. It is never replaced by a plain colour.
`tools/check_model_pack.py` finds the same problems before delivery.

## Animal models installed on a machine

Every species is drawn with a shared model, reshaped and tinted by its row in
`data/common/creatures/presentation.json`. A species can also have a model of its
own. Its row gets an `own` entry that names the files, and the files are installed
below `game-assets/creatures/<species>/`. Nothing is committed and nothing is needed:
a species whose files are not all there keeps the shared model with its build, and
so does one whose files cannot be loaded (that is reported at start).

```json
"own": {
  "mesh": "cairnpicker.lmesh", "idle_clip": "cairnpicker.idle.lanim",
  "walk_clip": "cairnpicker.walk.lanim", "albedo": "cairnpicker_albedo.ktx2",
  "normal": "cairnpicker_normal.ktx2", "gait": "cairnpicker.gait.json",
  "clips": { "unfold": "cairnpicker.unfold.lanim", "take_off": "cairnpicker.take_off.lanim",
             "fly": "cairnpicker.fly.lanim", "glide": "cairnpicker.glide.lanim",
             "land": "cairnpicker.land.lanim", "fold": "cairnpicker.fold.lanim" },
  "scale": [1, 1, 1]
}
```

- Names are plain file names inside that folder. `scale` is the model's own size
  (default 1) and `tint` multiplies its texture (default 1, so no tint);
  `joints` and the row's `scale` and `tint` belong to the shared model and do not
  apply. `gait_speed` defaults to the row's. Textures are 256 x 256 RGBA `.ltex`. The `gait`
  file names the species under `species`, as in a delivery.
- The row stays in the table, so a species is still named there and registered in
  `data/common/creatures/species/`.
- A flyer follows the simulation's flight mode: `unfold` then `take_off` while taking
  off, `fly` while flying, `glide` while circling, `land` while landing, and `fold`
  after it lands. Each is optional and falls back to a neighbour (unfold to take_off,
  take_off to fly, glide to fly, land to glide, fold to the ground clips). A species
  with none of them draws its idle and walk clips in the air, as before.

## What a model maker delivers

For a held item, follow the [item contract workflow](item-contracts.md). Keep the
attachment in the assembled actor export so its surfaces and motion can be checked
against the item model, hand contacts and published actions.

Run the checker on the output before handing it over. It prints one line per problem
and fails (exit 1) on errors only; a missing optional clip is a warning.

```
python3 tools/check_model_pack.py kit <kit>.body_rig.manifest.json
python3 tools/check_model_pack.py character <pack dir> --races data/common/game/races.json
python3 tools/check_model_pack.py creature <species dir> <species id> [--own own.json]
```

It cannot see which way a model faces, whether the head ranges cover the head, or whether
the textures look right. Those are checked by eye from the turnaround and first-person
pictures.

### Characters (Lowhead, Dipsnout)

- **File set**, per role (`player`, `visitor`; `villager` falls back to them): the compiled
  body kit (`<name>.lmesh`, `<name>.body_rig.json`, one `<name>.<clip>.lanim` per clip and
  `<name>.body_rig.manifest.json` that lists them all with sha256 and size), the albedo,
  normal and orm textures, and the pack's `character.json` as above. A GLB and its
  `body_rig_source.json` are the source, not the delivery: the game reads only the compiled kit.
- **Textures**: as under [Textures of moving models](#textures-of-moving-models), up to
  4096 x 4096.
- **Clips**, by file name `<mesh stem>.<clip>.lanim`: `idle`, `walk`, `run` and `stance`
  are the core clips; `tools/check_model_pack.py` accepts a `crouch` clip in place of `stance`.
  `crouch`, `crouch_walk`, `crawl`, `grip` and `wall_pull`
  are chosen by speed and stance and each falls back to the nearest one when missing
  (`wall_pull` to `grip`, `crawl` to `crouch_walk` to `walk`, `crouch_walk` to `walk`,
  `crouch` to `idle`; `jog` to `run` to `walk`). The locomotion clips play at ground speed over
  the speed the pack states for them in `clip_speeds_m_s`; the table above has both speeds.
- **Facing and size**: the model faces +Z with +Y up and stands on y = 0. Its eye is at the
  race's `eye_height_mm` (Lowhead 1500, Dipsnout 1620), the view starts `view_forward_mm`
  ahead of the root (Lowhead 368, the model's own standing eye; Dipsnout 90) and the standing body is `body_height_mm`
  tall (Lowhead 1620, Dipsnout 1850). A race whose model differs changes its row in
  `races.json`, not the model.
- **View and action ray, per race**: `stance_eye_mm` lists the eye height standing, crouching and
  prone (Lowhead 1500, 958, 284; absent means the standing eye minus what the capsule has
  sunk) and an optional `view_forward_by_pitch` lists `[pitch in degrees, millimetres]`, level
  first and equal to `view_forward_mm`, so the eye comes forward as the view tips down. Lowhead
  has none: its eye sits where the model's eye is in every stance, so tipping the view adds
  nothing. Looking up holds the level value; `stance_forward_mm` gives the level offset
  standing, crouching and prone (Lowhead 368, 533, 357; measured in the model's idle, crouch and
  crawl clips by `tools/assets/character_kit.py`) and the pitch list, when a race has one, adds
  what it adds to its level entry on top. The camera eases between stances, so the eye never
  jumps. The wall probe reaches past the eye and the near plane: each `wall_reach_mm` is larger
  than the stance's forward offset plus 100 mm, with the pitch curve's furthest point included.
- **Dipsnout's view**: stance eyes 1620, 1098, 419 and level offsets 63, 350, 107. Its head tips
  the eye into the cowl when the view looks down past about 65 degrees, so
  `view_forward_by_pitch` is [[0,63],[-45,83],[-90,333]]: the eye comes forward on that curve in
  every stance (crouching straight down: 350 + 270 = 620 mm). The camera wall clamp (below) holds
  the camera back from walls at any of these offsets; the action ray starts at the same settled
  eye. `wall_reach_mm` [700, 900, 700] is set so the probe reaches past the furthest eye.
  Measured from the second-build pack (the head pitched as the game pitches it, millimetres, level
  / 45 down / 90 down): the model's own eye goes down and slightly back when the head tips
  (standing 1620/63, 1538/43, 1494/-29; crouched 1098/350, 1016/328, 973/255; crawling 419/107,
  341/90, 300/25), so the curve is not the model's eye but the way the camera leaves the body.
  The front of the visible body below the eye (head and neck hidden) is 204 (standing), 494
  (crouched) and 569 (crawling, the hands) mm ahead of the axis. The camera looking straight down
  is 112 to 129 mm past it standing (333) and 121 to 126 mm past it crouched (620), so the one
  curve serves both; crawling it sits 377 mm, behind the hands. No per-stance curve is needed.
- **Camera against walls** (client only, `player/CameraClearance.*`): the camera sits up to
  368 mm (Lowhead) ahead of the body axis, so a wall nearer than that would show through the near
  plane. Each frame a sphere sweeps from the axis at eye height to the wanted eye through the same
  cover the body sweeps use (terrain, rocks, trunks, structures and props that block the body; not
  the own body, held item or passable plants). Its radius is the near plane's corner distance at
  the widest view the settings allow (110 degrees vertical, 3440x1440, 0.1 m: 384 mm); when
  something is nearer to the axis than that the sphere shrinks to fit, down to 50 mm, below which
  the camera stays on the axis. Standing, crouching and crawling, and low ceilings, are covered.
  The camera comes in in the same frame and goes back out at 1.5 m/s, so it does not flicker along
  rough rock. The head triangle range stays hidden at every distance; the torso is seen from
  inside and is culled by its back faces. The action ray still starts from `SettleEye` and
  `HoldBack` and does not depend on the clamp. With the body pressed to a side wall at the widest
  view, the near plane's side edge can still reach the wall's inside.
  `wall_reach_mm` is how far ahead of the body centre the wall probe of the `wall_pull` clip
  reaches by stance (Lowhead 700, 900, 650, past the snout of the clip: 0.774 m crouch
  walking, 0.516 crawling), at two thirds of the stance's eye height. The camera follows
  them smoothed. The action ray does not: the host, the player and every guest start it at the
  same settled point, worked out in whole millimetres from the race, the stance and the pitch
  (`SettleEye` in `game/SettledEye.h`): the body's position at the stance's eye height, moved
  ahead by the stance's forward offset plus the pitch curve. What the player aims at on screen is
  what the ray reaches. The point is swept as a small sphere from the body axis, so it stops
  before a wall and never lies inside or behind one; where the cover cannot be read it stays on
  the axis. The reach is measured from that point and, so that leaning or looking down gains
  nothing, also from the axis point at the stance's eye height with only the stance's level
  forward added to the limit. All machines must agree on the selectable rows of `races.json`.
  Their digest (`RaceBodies::SessionDigest`) is part of the runtime checkpoint fingerprint.
  `RaceBodies::Digest` includes the villagers as well for diagnostics. Walk and run eye
  heights of a clip (Lowhead 1411 and 1350) are not read: the camera holds the standing eye
  and the hidden head moves under it.
- **Head ranges**: the `player` role's `head_hidden` lists the hidden triangles (the head and
  the neck's skin: everything weighted mostly to the recipe's `hide_joint`, default the head
  joint), in whole triangles of the index buffer, once per detail level with the full detail
  first. The mesh compiler reorders triangles (vertex cache, overdraw, the lower detail levels),
  so the order of the GLB does not survive; `character_kit.py` therefore moves the hidden
  triangles to the front of every detail level's index array, in place, and refuses a pack
  whose hidden triangles are not one run from index 0. Cloth weighted mostly to the neck
  joint (a collar) is hidden with it; a body part that is not under that joint stays out. `hand` names the socket (default `grip_r`) that carries the held item.
- **Today**: Dipsnout has `idle`, `walk`, `run`, `stance`, `crouch_walk` and `grip`; it lacks
  `crouch`, `crawl` and `wall_pull`. Lowhead has all eight moves and is compiled into an
  installed pack by `tools/assets/character_kit.py` (below).

#### Building a pack from a delivered model

`python3 -I -B tools/assets/character_kit.py lowhead --source <folder> --asset-processor
<path>` reads the recipe `tools/assets/character_kits/lowhead.json` and writes the pack into
`game-assets/characters/lowhead/`, which Git ignores. It can be rerun for a fixed model with the
same skeleton: point `--source` at the new folder and, when that folder has no rig source,
`--rig-source` at the earlier one.

- Maps must be square, a power of two and at most 4096 pixels; the encoder sizes them for the
  detail levels.
- The rig source is never edited. A copy is corrected from the recipe's `rig_corrections` (the
  `eye` role's offset from the head joint) before the compile.
- The authored speed of each locomotion clip comes from `clip_speeds_m_s` in the rig source and is
  copied to `character.json`; a clip without a speed stops the build. That field is not given
  to the asset processor.
- A recipe lists the maps it has: Dipsnout's delivery has an albedo and a normal map and no orm
  (`tools/assets/character_kits/dipsnout.json`, source `.../dipsnout-v2`, hide joint `neck`,
  hand `grip_r`, eye as the rig source has it). No Dipsnout pack is built until its clips are
  final. A normal or orm map needs an albedo.
- The head range is the smallest run of triangles that holds every triangle weighted mostly to
  the head joint or what hangs from it, per detail level.
- The pack is checked with `tools/check_model_pack.py character`, which accepts a `crouch` clip
  where a `stance` clip is missing. The eye is then measured in the idle, crouch and crawl clips
  and printed beside `races.json`; `--eye-tolerance-mm N` makes a larger difference exit 3.
- The test `CharacterModelsTest.EveryInstalledPackIsAFigureForEveryRoleAndHidesItsHead`
  generates player and visitor figures for Lowhead, Dipsnout, Sen and Ilo. It also checks
  any of those packs installed under `LUMINUMBRA_GAME_ROOT` or the working folder.

#### Checking the clothes of a delivered model

`python3 -I -B tools/assets/character_look_check.py --processor <asset_processor> <figure>.glb`
plays every clip at 60 frames a second and fails when a coat or cape corner jumps. The limit comes
from the limb under the cloth and from its free swing, never from the cloth's own movement. Joints
that begin with `skirt_` or `hem_` are a coat and those that begin with `cape_` a cape. Each group
needs vertices with at least half their weight on its joints and clips to sample. Without either
group, the command needs explicit checks.

The tool does not imitate the importer. It runs the real `asset_processor` (`--processor`) on a
copy of the GLB in a temporary folder with `--skinned-morph`, reads the compiled `.lmesh` and
`.lanim` files and samples them with the runtime's own float32 rules, kept in one module,
`tools/assets/character_runtime.py`. Weights are therefore the importer's 255 units, morph weights
the importer's bytes, and rotation keys are normalised and take the shorter arc as the runtime
does. A file the importer refuses is an error of the tool. The copy keeps a sibling
`<figure>.body_rig_source.json` from changing the result. It uses the mesh tagged `body_lod` 0 or a
single standalone untagged mesh. The compiled geometry, the sampled matrices and the morph weights
are counted against one array budget, clips are read without expanding their keys and sampled one
at a time, and the measurements run in bounded batches.

With `--parts <figure>.parts.json --checks tools/assets/character_looks/<race>.json` it also runs
the limits kept for that figure: feet on the floor, limbs passing through the coat, spots showing
through it, a crest in one piece, and so on. The head of the tool lists the kinds and the layout of
the parts file, which is made with the GLB and, like it, is not committed. Give a new figure its
own limits file. A kind that no existing limits file uses is worth a fault of its own in
`tools/assets/test_character_look_check.py`, which shows that each check turns red on a bad figure.

### Animals

- **File set**, in `game-assets/creatures/<species>/`: the mesh `.lmesh`, `idle` and `walk`
  clips, albedo and normal textures and an optional `orm`, a `<species>.gait.json` (schema
  `luminumbra.creature_visual.v1`, with the species under `species`), and an `own` entry for
  `presentation.json` that names them. The GLB and the review pictures are not
  part of the delivery.
- **Clips**: `idle` and `walk` always. A flyer adds `unfold`, `take_off`, `fly`, `glide`, `land`
  and `fold`, named in the `own.clips` object; any of them can be left out (see above).
- **Facing**: +Z forward, +Y up, feet at y = 0. The species' size comes from the model; the
  `own` entry's `scale` only adjusts it (0.05 to 10).
- **Sockets**: none are read. A creature carries nothing the game draws.
- **Limits**: textures 256 x 256 RGBA `.ltex` (a 2048 x 2048 texture is refused and the
  species keeps the shared model); file names are plain names without folders.

## Choosing the starting character

A new player may begin as a race whose entry in `data/common/game/races.json` has
`"selectable": true` (today Lowhead and Dipsnout); every other race is locked.
The choice is kept with the player on this machine, in `player_character.json` next
to the user settings (schema `luminumbra.player_character.v1`, one `race` field), not in
any world save. A choice that names a locked or unknown race is reported and ignored.

The new-world page (`data/ui/world_creation.rml`) has a **Character** group that shows one
character at a time, with an arrow to the previous and the next one; only the races a new
player may begin as are listed, so a locked race is not shown. Arrows wrap. A click on an arrow,
the Left and Right keys and the controller's pad (which the game turns into arrow keys) all move
it, and the arrows are reachable with Tab, so the page works with a mouse, a keyboard and a
controller. The arrows of the world name field stay with that field. With one race the arrows
are hidden, and with none the group is.

Nothing is kept until the world is made: **Create world** calls
`PlayerRace::Pick(id, file, error)` for the shown race, which chooses and stores in one step and
changes nothing when the race is locked or the file cannot be written (the run then still begins
as the choice). The next world begins as the choice. Dipsnout shows with its stand-in until its
model is installed. The large figure is a frame that a style rule can fill per race
(`.character-figure[data-race=lowhead]`); no portrait is shipped yet.

**Live figure.** When the shown race has an installed model, the frame shows that character
standing at rest in the real renderer (the model other players are seen as, with its head),
turning slowly; a drag across it with the mouse turns it by hand and holds the slow turn off for
two seconds. It is drawn only while this page is open: `CharacterPreview` (`game/CharacterPreview.*`)
keeps a one-figure scene, `MenuScreens.cpp` draws it into the back buffer just before the
diorama (which then draws over it), reads a 384 x 512 picture from the middle of the frame, and
the page shows it under the name `live_character` (`.character-figure.live` in
`data/ui/game_theme.rcss`). The picture is cut from the full-frame render, not drawn into an
offscreen target of its own, because redirecting and resizing the shared pipeline every refresh
is costly; the frame must be at least 384 x 512 pixels. A race without a model, a renderer that
cannot swap the texture's pixels (a non-OpenGL device) or a frame that is too small leaves the
frame as it was. A locked race is never listed, so it is never shown.

### The race of players in a joined world

A joining player sends the race it chose with its join request (an id of at most 16 characters,
`a-z`, `0-9` and `_`; a returning player sends none). The host gives it that race when it is
startable and otherwise the first startable race; it never refuses a join for this. The given race
rides in the player's activation event and stays in the session's player roster, so every guest,
a returning player and a saved session show the same body. A guest uses the race the host gave
it, not the one it asked for. Reach and aim start at that race's eye height on the host and on
every guest; capsule, speeds, stride and the spawn anchor are the same for every race.
Saved rosters, checkpoints and activations must name selectable races. Empty entries from older
sessions still use the default body. A host that refuses a saved race leaves the save intact.
