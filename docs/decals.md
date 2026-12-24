# Deferred decals and prop stamps {#decals}

This page is the contract for oriented-box deferred decals and for the prop stamps that use
them: maker marks, trade glyphs, cracks, repairs, scorch and splatter. It covers the manifest
and its schema, the receiver mask, placement, the per-frame budget, the quality setting and
the byte-identity guarantee. The prop kit side (parts, materials, persistence) is in the
[prop kit contract](@ref prop-kit-contract).

## Overview {#decals-overview}

A decal is an oriented box in world space. The box is drawn after the G-buffer is complete
and before SSAO and lighting, and for every pixel inside it the pass reads the stored
view-space position, projects into box space, and writes three things back into the
G-buffer:

- albedo colour (attachment 2 RGB), blended by coverage;
- a reoriented surface normal (attachment 1 octahedral XY), blended by coverage;
- a signed roughness delta (attachment 2 alpha), added or subtracted.

Lighting then consumes the G-buffer unchanged, so a decal is shadowed, ambient-occluded and
lit like the surface under it. The pass runs inside the existing `ground_decals` frame
stage, next to the scent decal, so the frame graph has no new node.

The shaders are `res/shaders/decal_box.vert` and `res/shaders/decal_box.frag`. The GL calls
live in `src/luminumbra_client/rendering/rhi/gl/DecalBoxDraw.cpp`
(class `Rhi::DecalBoxDraw`); the pass is `DecalBoxPass`.

## Manifest and schema {#decals-manifest}

`data/common/decal_stamps.json` (`luminumbra.decal_stamps.v1`, schema in
`docs/schemas/decal-stamps.v1.schema.json`) lists:

| Section | Content |
| --- | --- |
| `classes` | The declared receiver classes, sorted and unique. A stamp names the classes it may land on. The shipped set mirrors the `decal_class` values of the physical material registry. |
| `atlas` | `cell_px` (a power of two, 16 to 256) and `columns` (1 to 8); the atlas is `columns` by `columns` cells of `cell_px` pixels. |
| `stamps` | One entry per stamp, sorted by `id`: `kind`, `layer`, `receivers`, `size_m`, `depth_m`, `tint`, `opacity`, `normal_strength`, `roughness_delta`, `angle_fade_deg` (start below end) and `edge_fade`. A stamp's atlas cell is its index. |
| `rules` | Per part role, sorted by `role`: placement slots (below). |

`Luminumbra::Materials::DecalManifest::Parse` is strict and total. Unknown or missing keys,
duplicate keys (including inside nested objects), unsorted ids, undeclared classes, values
outside the documented ranges, too many stamps for the atlas, an oversized file or a
too-deep document are all refused with a message of the form
`decal stamps: /path: what`, and no partial manifest is ever observable.
`test/materials/decal_stamps_test.cpp` holds the good and bad cases and checks that the
numeric limits in the schema file match the C++ constants.

The atlas is baked procedurally, with integer arithmetic only, from each stamp's `kind`
and id (`BakeProceduralAtlas`). It is deterministic, and a stamp's pixels do not change
when stamps are added after it. Authored atlas art can replace the bake later without
changing the manifest.

## Receiver mask {#decals-receivers}

A receiver opts in through its physical material's decal class. The per-pixel test is
`(receiver class bit) & (stamp receiver mask) != 0`:

- terrain pixels carry a material id in the normal attachment alpha; ids 1 to 5 map to the
  `earth` class through a 256-entry table uploaded with the atlas. Water, far water and
  everything else map to zero and receive nothing;
- authored kit pixels carry no per-part material id yet, so they use one pass-level mask
  (`DecalBoxPass::set_authored_receiver_mask`), zero by default.

`UndeclaredReceiverClasses` reports any physical material whose decal class the manifest
does not declare, so a class cannot silently stay unaddressable.

## Angle fade, edge fade and normal reorientation {#decals-shading}

Angle fade runs between the angle at which a decal is fully applied and the angle at which
it is gone, measured between the receiver normal and the decal axis. A surface turned away
from the stamp receives nothing. Edge fade softens the stamp towards the box faces.

The normal is reoriented by tilting the receiver's own normal in its tangent plane by the
stamp's height slope times `normal_strength`. The decal axis never replaces the receiver
normal, so a stamp on a slanted receiver keeps that receiver's shading on the stamp
plateau and only gains relief at its rim.

The signed roughness delta is applied as two passes, because one blend equation cannot add
and subtract. Each is skipped when no decal in the batch needs it.

## Stamp placement {#decals-placement}

`PlaceStamps(manifest, role, seed, active_states, story)` returns the stamps for one part.
A SplitMix64 mix of the seed and the slot identity drives
the chance roll, the choice among a slot's stamps, the jitter and the roll, with a separate
salt per field. The random draws are integer-only and use no clock or global state.
Retained keys enable matching slots. Burn also enables and weights worn scorch marks.
Damage weights cracks and other damage, and the repaired flag enables repair patches
at the same weight. With no story, the original state keys and opacities apply.
The result is capped at 8 stamps per part and ordered by layer, stamp ID and slot.

Positions are in part-local space; `StampBoxToWorld` and `AppendPartDecals`
(`DecalStampInstances.h`) turn them into world boxes with the part transform.

### Ground tracks {#decals-tracks}

`TraceStamps` (`TraceStamps.h`) turns the shared trace field into stamps each time the field,
the viewer's cell or the fade step changes. A cell last walked by a player gets two boot
prints, one walked by an animal two paw prints, both along the recorded direction of travel
and weaker with age; a burnt cell gets a soot stamp. Only cells within 20 m are read, and the
quality caps apply as usual. The stamps are derived and never saved: the trace field is what
the world saves and what every player shares.

### Persistence and replication {#decals-persistence}

A prop root retains its base story alongside its part state. Cosmetic placements derive
their base story from the placement seed. Peers with the same inputs derive the same
stamps after reload. Placed stamps, `DecalWorldInstance` and the GPU instance block stay
out of save data, replication and the authority hash.

A future change that stored placed stamps (for example player-painted marks) would be new
save data and would need its own format revision and an owner decision.

## Budget and quality {#decals-budget}

Every frame the pass culls and caps its input with `SelectDecals`, using counts and
distances only (no timing):

| Quality | Decals per frame | Maximum distance |
| --- | --- | --- |
| `Off` | 0 | none |
| `Low` | 32 | 24 m |
| `Medium` | 96 | 48 m |
| `High` | 256 | 96 m |

Decals beyond the distance or outside the view frustum are culled first; if more than the
cap remain, the nearest are kept, with the instance id as a stable tie-break, so the result
does not depend on submission order. `DecalBoxPass::stats()` reports submitted, drawn and
the three culled counts. Decals draw in batches of 64 per uniform block.

The setting is `RenderPipeline::SetDecalQuality` (default `Medium`). It is not part of the
graphics presets yet; adding it there changes the preset revision and needs an owner
decision.

## Byte identity without decals {#decals-identity}

With no instances, a quality of `Off`, no manifest, no valid shader, or every instance
culled, `DecalBoxPass::execute` returns before issuing any GL call, and
`RenderPipeline` does not enter the decal block unless `active()` holds. A scene without
decals therefore renders exactly as it did before the pass existed. Where a decal volume
is drawn but a receiver is masked out, the shader discards the fragment before any write.
`test/rendering/decal_box_gl_test.cpp` proves both by reading back the G-buffer before and
after and requiring identical bytes, together with `draw_calls == 0` for the no-draw cases.

## Tests {#decals-tests}

- `decal_stamps_test`: manifest parsing and refusal, deterministic placement, state keys,
  cap and culling, atlas determinism, receiver classes.
- `decal_box_gl_test` (hidden GL 4.5 context, real shaders): decal on a receiver versus a
  masked-out receiver, angle fade, normal reorientation, roughness delta, byte identity
  and the per-frame cap.

## Limits and follow-ups {#decals-limits}

- Authored kit parts share one pass-level receiver mask. Per-part classes need the
  physical material id carried through the static draw path and the G-buffer, which is a
  change to the shared kit shaders and belongs with the finish classes work.
- Nothing calls `AppendPartDecals` for live parts yet: no shipped kit uses the two roles the
  manifest covers. The caller that walks placed kit parts and supplies role, seed and state
  keys arrives with the prop placement runtime.
- The quality setting is not in the graphics presets (see above).
- The atlas is procedural; authored atlas art is a content follow-up.
