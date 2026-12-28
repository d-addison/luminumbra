# Particle system files

Use the JSON Schema (`docs/schemas/particle-system.v1.schema.json`) and the
texture-free spray example (`docs/schemas/particle-system.v1.example.json`) to author a presentation
effect. The format library and command-line tool have no renderer or game dependency. Loading an
effect does not simulate particles, change world state, play audio or send network messages.

## Checker

The project pins the checker executable. An asset identifies its format with
`"schema": "luminumbra.particle_system.v1"`. Both older and newer formats fail with
`unsupported_version` at `/schema`. A `checker` field is an unknown field.

```sh
lumfx schema --json
lumfx check docs/schemas/particle-system.v1.example.json --json
lumfx fmt spray.json
lumfx refresh spray.json
lumfx bake spray.json spray.lfxb
lumfx verify spray.lfxb
lumfx verify spray.lfxb spray.json
```

The schema is embedded at configure time. The parser reads that same table for each field and
variant. Follow local `$ref` links, then select a `oneOf` branch by the constant fields in
`x-discriminator`. Numeric leaves give inclusive bounds and `x-unit` (`1` means dimensionless).
Optional fields use `default` when present. An omitted ID, curve, texture binding or editor object
has no value. The library applies defaults to the consumer view after capturing the authored
source for formatting and hashing. Cross-references, ordered pairs, budgets and file contents
also need `check`.

Keep each object closed to catch spelling errors. Extend v1 with optional fields whose
omission preserves existing behavior. Record defaults and binding rules in the schema,
retain old examples and compare their canonical sources and bakes. Older checkers reject
unrecognized fields with `unknown_field`, so pin a capable checker before emitting new fields.
Change the format version for new required fields or changed meanings and the binary version
for incompatible table layouts. Editor-only additions belong inside `editor`.

All commands write JSON to stdout. `schema` returns the schema itself. Other commands return
`{"ok":true,"diagnostics":[]}` on success and exit with status 0. Failure exits with status 1.
For example, a negative seed produces the following response.

```json
{
  "ok": false,
  "diagnostics": [
    {
      "file": "spray.json",
      "code": "range",
      "severity": "error",
      "pointer": "/seed",
      "message": "Outside allowed range",
      "allowed": "0..4294967295"
    }
  ]
}
```

Use the stable `code` for decisions. `pointer` is a JSON Pointer with `~0` and `~1` escapes.
An empty pointer denotes the document, including syntax errors and binary framing errors.
A malformed document stops at the parse error. For valid JSON the checker reports independent
errors up to 64, skipping dependent checks on invalid subtrees. An unsupported version
stops validation before the checker applies any other version-specific rules.

| Codes | What to inspect |
|---|---|
| `json`, `size`, `unsupported_version` | Encoding, unique keys, depth, byte limits, version |
| `required`, `type`, `unknown_field`, `unknown_module` | Object shape and operation |
| `invalid_choice`, `invalid_constant`, `invalid_string` | Enumerations and spelling |
| `range`, `range_order`, `capacity`, `direction`, `curve_age` | Numbers, vectors and lists |
| `duplicate_id`, `duplicate_value`, `reference`, `phase`, `look` | Identity and references |
| `parameter`, `parameter_range` | Declaration, type and full parameter interval |
| `module_order`, `event_target`, `cycle`, `depth` | Emitter and child graph |
| `path`, `asset_io`, `checksum`, `texture`, `dimensions`, `channels` | Texture and flipbook pins |
| `bake_header`, `bake_bounds`, `bake_digest`, `bake_tables` | Binary integrity |
| `stale_bake` | Source digest differs from the expected effect |
| `usage`, `source_io`, `io`, `output` | Arguments and file access |

`fmt` validates before replacing the file. It sorts object keys by UTF-8 bytes, keeps list order,
uses the JSON library's round-trip decimal spelling and writes integral doubles in the exact
integer range as integers. Output uses two spaces, LF and a final LF. If that would exceed
1,000,000 bytes it uses compact JSON without a trailing newline. Both forms are idempotent.
`refresh` also fills missing or stale SHA-256 strings from the actual textures. It still checks
paths, headers, dimensions and all other fields before replacing the source. A failed check leaves
the input untouched. Writers create an exclusive temporary sibling before publishing.
Only `fmt` and `refresh` edit the named source. A bake cannot replace the effect or its
textures, including aliases of those files.

Use `verify BAKE` for binary integrity and external texture checks. Use `verify BAKE SOURCE`
to also detect a stale effect after editing. Formatting and editor changes alone leave the
canonical source digest intact. A standalone bake has no implicit companion filename.

## Authoring rules

- Use UTF-8 JSON up to 1,000,000 bytes, finite numbers, unique keys and depth at most 32. The
  optional top-level `editor` object accepts arbitrary JSON within those document limits and
  65,536 bytes in compact form. Notes, node coordinates and curve handles stay in the source.
  The bake and its source digest exclude the entire object.
- Use right-handed coordinates, +Y up, +Z forward, metres, seconds, m/s, m/s² and radians.
  Specify the exact `units` object in the example. RGB values are linear in [0, 1]. Opacity is
  linear coverage. Emission gain multiplies radiance independently of opacity.
- The anchor names the source transform. Bounds are a radius about that source. Priority is
  0 through 255. Choose `ambient` (default), `effect`, `authored`, `weather` or `contact`.
  Fire uses the ambient/effect share. Simulation frequency is fixed at 60 Hz. Author a
  32-bit unsigned seed. Source identity and the changing transform come from the host.
- System, texture, flipbook and emitter IDs are required. Each module, event and attachment can
  have an ID. All IDs share one case-sensitive namespace, so use distinct names such as
  `smoke_map` and `smoke`. Reordering a list preserves the authored IDs. Each identifier has
  1 to 64 ASCII characters, starts with a letter or underscore and may also contain digits
  and hyphens after the first character.
- The sum of emitter capacities must fit the system's 65,536-particle ceiling and declared
  budget. Use 1 to 32 emitters with 2 to 32 ordered modules each. The first module must be the
  only spawn and the last the only render. Local particles follow the anchor. World particles
  keep their world position as it moves.

### Parameters and curves

Declare up to 32 named inputs. A float has an ordered inclusive range containing its default.
A `vec3` supplies a velocity in m/s. An enum has 1 to 16 distinct values and a listed default.
Emitters and attachments may filter on `enabled_phases` and `enabled_looks`. Each nonempty
list must match the corresponding `phase` or `look` enum. Both filters must pass. Empty lists
accept every value. The host supplies these inputs independently of simulation and quality.

A field marked `x-parameter` accepts a literal or a whole-field `"$name"` binding. A direct
float binding must fit its destination over the entire declared range. All float sites also
accept an input curve. The table lists the supported sites.

| Value | Sites |
|---|---|
| Float | Rate `per_second` and `scale`, velocity and force `scale` |
| Float | All renderers' `scale`, `emission_gain` and `opacity` |
| Float | Flame sheet `heat`, `fuel`, `wetness` and `rain` |
| Float | Point light `radius_m`, `intensity` and `scale` |
| Float | Distortion `max_displacement_px` and `scale`, sound `gain` |
| Velocity vector | Bend `wind` and `velocity`, wind `value`, point light and distortion `wind` |
| Linear RGB literal or input curve | All renderers' `tint` and point light `color` |

Fields marked `x-input-curve` accept an object with `input` and `curve`. The input must be a
float binding with a declared range inside [0, 1]. Its value selects a point on the horizontal
axis. The vertical values must fit the destination's literal limits and units. For example,
the following rate produces 3.5 particles/s in dry weather and 10 in full rain at full heat.
At half heat both rates halve.

```json
{
  "op": "spawn",
  "mode": "rate",
  "per_second": {"input": "$rain", "curve": [[0, 3.5], [1, 10]]},
  "scale": "$heat",
  "lifetime_s": [1.5, 3]
}
```

All curves use 2 to 32 literal `[x, value]` pairs. The first x is 0, the last is 1 and x
strictly increases. Interpolate linearly between adjacent points, component by component.
The only supported life `interpolation` is `linear`, also the default. Life curves use
normalized particle age for x. Input curves use the bound value directly. Array components,
intervals, curve arrays and individual keys cannot contain bindings. A vector binding replaces
the whole vector. RGB channels always stay in [0, 1] before emission gain.

### Operations

- **Spawn** maintains a `persistent` count, emits a `burst` once on activation, receives
  `event` bursts or accumulates a `rate`. Multiply `per_second` by `scale`, subject to the
  emitter capacity. `warm_up_s` on a rate emitter allows up to five seconds of prefill
  (300 fixed steps) at first presentation. Prefill uses the current inputs and the same
  budgets. It cannot replay past transitions. A rate emitter can also set `accept_events`
  to receive bursts. Burst counts are 1 through 256. Each count must fit the emitter.
- **Shape** places particles about a local `offset_m`. Choose a point, an XZ disc or ring,
  a sphere, a box with XYZ half-extents `extent_m`, or a cone from its tip at the offset
  to a disc of `radius_m` at `height_m` along +Y.
- **Velocity** normalizes a direction of length at least 0.000001. Scale the sampled speed
  before adding inherited motion. **Force** scales a fixed acceleration, allowing a heat
  input to drive lift. Wind, drag and seeded curl add velocity response, damping and noise.
  Bend limits wind and motion displacement of a sheet while locking its root.
- **Collision** on the ground or water can `die`, `bounce` or `slide`. Bounce retains the
  fraction `restitution` of the reflected normal speed. Slide removes normal speed.
  Both remove the fraction `friction` of tangent speed.
- **Life** requires at least one curve from `size_m`, `opacity`, `color`, `emissive`,
  `rotation_rad`, `angular_velocity_rad_s` and `flipbook_phase`. Integrate angular speed
  and add the rotation curve. Phase is a normalized position in the flipbook. Seeded
  `size_jitter` and `color_jitter` select per-particle multipliers within 1 ± jitter.
  Persistent particles keep their initial age sample.
- **Render** chooses a camera-facing billboard, velocity-aligned streak, root-locked flame
  sheet or surface-aligned grounded mark. Multiply life size, RGB, opacity and emissive
  radiance by the renderer's scale, tint, opacity and emission gain respectively. Use
  `phase_jitter` on sheets, billboards and marks for a seeded starting offset up to that
  fraction of a cycle. Loop or clamp according to the flipbook.
- **Events** on birth, ground impact or death and up to 32 top-level `phase_change` rows
  request bursts from event emitters or opted-in rate emitters. Check the target's filters
  in the destination phase. Each request fits both 256 particles and the target capacity.
  All edges must form an acyclic graph of depth at most two, including disabled branches.
  A phase change consumes the first edge, so its target may spawn one further generation.

### Attachments and quality

Use up to 16 anchored requests. A point light can request shadows with `casts_shadow`
(default false). Its `wind` influences fire flicker and `sway_m` caps displacement. Separate
phase filters can swap the light's color, radius, intensity and shadow policy as a source
cools. Sound groups a named positional event by source. Distortion has a local `offset_m`,
width and height in `size_m`, wind bend capped by `max_offset_m`, strength `scale` and a
screen displacement ceiling of 16 pixels.

Quality increases from `low` to `medium`, `high` and `ultra`. The system, each emitter and
each attachment may specify `minimum_quality`. The default is low except for distortion,
which defaults to high. Below `shadow_minimum_quality` (high by default) a requested light
remains unshadowed. Below `flow_minimum_quality` use linear interpolation. Below
`lighting_minimum_quality` use unlit rendering. Both of the latter thresholds default to low.
The optional four `quality_policy` factors in tier order scale populations down. Round each
positive scaled capacity up, capped at its authored maximum. Zero disables that population.
All capacities and texture sizes count at full cost even for mutually exclusive looks. The
host still enforces category reserves, draw, shadow and global 64 MiB resident resource limits.

### Complete fire examples

The schema's `examples` array contains a camp fire and a torch. To write both as individual
files with their four matching two-frame KTX2 swatches, choose a new directory.

```sh
python3 test/authoring/lumfx_cli.py --examples fire-examples
lumfx check fire-examples/camp_fire.json
lumfx bake fire-examples/torch.json fire-examples/torch.lfxb
lumfx verify fire-examples/torch.lfxb fire-examples/torch.json
```

These one-pixel textures exercise bindings, layers and hashes. Replace them with authored
maps and use `refresh` for production. Select `realistic` for a flowing sheet with an extra
core at high quality or `painted` for a slower additive brush flipbook. The wider fire has
a box origin and a grounded glow. The torch follows a moving wick and passes velocity to
world-space particles.

| Host change | Authored response |
|---|---|
| Wind or motion | Bend the sheet and plume, drift smoke and sparks, sway the light. |
| Rain from 0 through 0.5 to 1 | Reduce flame opacity, light and haze. Increase smoke and steam and suppress sparks. |
| Fuel falls into `starved` | Reduce fuel-driven output and scale lift, radius and intensity with remaining heat. |
| Enter `embers` | Stop sheets and haze, switch to ember-driven coals, smoke and a smaller warm light. |
| Enter `doused` | Send a final burst to the same steam emitter that responds to rain. |
| Enter `out` or return to `burning` | Stop new emission when out. On relight restart sheets and burst sparks. |

### External textures

The effect directory is the content root. An explicit alias for that directory resolves to
the same root as the source. Within it use exact-case forward-slash relative `.ktx2` paths up
to 240 ASCII characters. Absolute paths, dot segments, drive names, links and reparse points
are refused. Reuse texture IDs across flipbooks. Duplicate paths and hard-link aliases are
errors. Keep up to 16 external textures, at most 32 MiB per file and 36 MiB plus 64 KiB
(37,814,272 bytes) for all files combined, allowing 4 KiB of KTX2 headers and metadata per texture.
The checksum is lowercase SHA-256 of the full file.

Use uncompressed linear RGBA8 KTX2 images or arrays, one face, 1 through 2048 pixels per axis,
1 through 256 layers and a complete mip chain down to 1 × 1. A non-array image counts as one
layer. Supply a single basic RGBSDA descriptor with straight alpha, unspecified or BT.709
primaries, linear transfer and four unsigned normalized 8-bit samples. Index, descriptor,
optional key/value records and smallest-to-largest mip data must be contiguous, with zero
padding inside metadata records to four-byte boundaries. The checker validates layout and
lengths without decoding pixels. Use up to 16 flipbooks, one layer per frame. Linear
interpolation uses emission or density in RGB and opacity in alpha. Bidirectional flow adds
a matching image with forward motion in RG and backward motion in BA, scaled in UV units.

## Binary layout

Keep the bake next to the source so both resolve the same relative paths. Integers are
little-endian unsigned 32-bit values. Strings use a byte count followed by UTF-8. The 92-byte
header has the following layout.

| Byte offset | Contents |
|---|---|
| 0 | Four ASCII bytes `LFXB` |
| 4 | Binary version 1 |
| 8 | 64 lowercase hex characters of SHA-256 over the source section |
| 72 | Five offsets for source, modules, curves, assets and exact end of file |

The source section holds compact canonical JSON without `editor`. The module table gives
the emitter count, then each ID, space, capacity and module count. Ordered module rows hold
operation, optional ID (empty if absent), first curve index and count. Curve records store
field name, component count, key count and exact piecewise-linear samples. Module curves
appear in field-name order, with little-endian binary64 for x and each component. The source
section retains input names, attachment curves and the other module fields. Asset rows begin
after the curve section. The asset table starts with a count.
Each entry holds ID, path, checksum, channels, width, height and layers. Textures stay external.

`ReadParticleBake` bounds a file before allocating its buffer. `LoadParticleBake` accepts
an existing byte span. Both enforce 8 MiB overall, 1,000,000 source bytes, 128 KiB of module
rows, 4 MiB of curves and 8 KiB of asset records. They check framing, version, ordered
offsets, section lengths and digest before parsing. Both accept an optional expected digest
from `ParticleSystemData::sourceDigest()`. The loader checks external textures and compares
every rebuilt byte before returning data. Stored counts, indices and string lengths never
drive allocation.
