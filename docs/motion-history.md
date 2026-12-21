# Motion and render history {#motion-history}

The v0.6.0 headless contract defines what a reconstruction wrapper receives.
It supersedes previous-world-position varyings as the interface between passes.
The shipping passes are unchanged. The implementation lives under
`src/luminumbra_client/rendering/`.

## Draw history

`DrawHistory.h` maps each `HistoryClass` to its stable name and motion path
with `HistoryRouteFor`. Fixed commands declare a static `history_class`.
Shared scene and far-region commands carry the class supplied by the producer.
For fullscreen draws, instances and mixed far tiles, call `history_class()`
on the command, passing the tile-local index offset for a mixed tile.

Rigid surfaces use the previous model and camera transforms. Skinned meshes
also need the previous palette, and wind-driven instances need the previous
deformation. Water tracks surface motion and flow. Particles track their
previous positions. Sky uses camera rotation. Transparent layers, including
glass, retain the underlying vector and use reactive and composition masks.
The `other` path preserves scene motion for operations such as postprocessing,
diagnostics and UI. A tag describes responsibility for motion. Only a completed
write published by `RenderHistory` makes a history plane readable.

When adding a draw, update the pass, command and submission inventories in
`test/rendering/test_draw_history_inventory.py`. The `DrawHistoryInventory`
CTest compares them with the pipeline, RHI and client raster calls, including
indirect draws and calls outside the scheduled frame.

## Render ownership

Keep one `RenderHistory` per stable history set id. Only the renderer advances
its clock. A repeated simulation snapshot can produce multiple rendered frames,
and several simulation ticks can pass with no rendered frame.

1. Apply any reset before sampling. First visibility, id reuse, a mesh or
   skeleton change and teleport reset the affected set. Camera cut, resize,
   render-scale change, window-mode change and device reset invalidate all
   affected sets in the view or device.
2. Acquire the previous key with `read` for each required plane. Color, depth,
   motion, ambient occlusion, volumetrics and exposure have independent validity
   bits. A missing key forbids sampling. Discard retained keys on reset.
3. Use `next_write` for the pending frame. On completion, `publish` its key
   and exactly the planes written. Omitted planes expire. A reset advances the
   generation and clears all planes without advancing the frame number. A stale
   completion cannot publish into a new generation.

## Reconstruction inputs

The JSON Schema in `docs/schemas/motion-vectors.v1.schema.json` uses a single
object `const` as the complete v1 format descriptor. A wrapper can read that
object directly and validate a producer descriptor by structural equality.
The schema describes conventions shared by frames. Actual sizes, sample
offsets, exposure and validity travel with each frame.

- Store RG16F at render resolution. Red is horizontal displacement to the
  right and green is vertical displacement down. Pixel centers start at
  (0.5, 0.5) from the top left. Use the current visible surface, including
  its deformation, to locate the same point in the previous frame.
- Subtract each projection's own jitter in render pixels before computing
  `previous - current`. A point moving four pixels right stores (-4, 0).
  With positive render size (W, H), a right/up NDC delta scales by
  (W/2, -H/2). Reproject an unjittered UV by adding `motion / (W, H)`.
  Reject samples outside the half-open unit square. A wrapper can convert
  to output pixels by multiplying by output size divided by render size.
- Supply current and previous jitter separately. `MotionVectors.h` uses
  Halton bases 2 and 3 at index `1 + (rendered_index % 16)`, starting with
  rendered index zero. Subtract 0.5 on each axis. Disabled jitter is (0, 0).
- Device depth is finite reversed Z in [0, 1], near 1, far and clear 0.
  Larger values win. Supply the projection's near and far distances.
- Supply positive finite exposure as a 1 by 1 R32F multiplier on linear HDR.
  Neutral exposure is 1. Apply it once. When history is already exposed,
  rescale it by current exposure divided by previous exposure before blending.
- Supply separate render-sized R8 UNORM masks. Reactive ranges from stable
  (0) to full history rejection (1). Transparency/composition ranges from
  opaque (0) to fully composited (1). Disocclusion is 1 where correspondence
  is missing and 0 otherwise. Invalid history always takes the current sample,
  even for zero motion. The glass fixture keeps the underlying motion.

DLSS, FSR and XeSS adapters can map units, signs, masks and jitter at the
wrapper boundary. This contract makes no claim of SDK or device qualification.

## Shared fixtures and CPU reference

`MotionFixtures.h` lists the scenarios. `MakeScript` produces seven ordered
frames per scenario. Layer index identifies a surface across frames. To drive
a future software capture, replay the script with the same render and output
sizes, layer transforms, depth, material, jitter index and reset events.
`Rasterize` follows each local texel through the two transforms, removes
jitter, rounds the vector through RG16F and checks visibility against previous
depth. It produces an instantaneous linear grayscale image for comparison
independent of the temporal blend.

The quads combine acceleration and fractional translation. Run cycle and
gait use a known two-bone palette at different cadences. A moving occluder
casts a shadow on a stationary receiver. Separate scenes exercise rooted
foliage sway, scrolling water, a four-particle burst and a glass pane over
a striped object. Each reset script interrupts history at zero-based frame 3.
Resize changes both sizes. A scale change holds output size fixed.

`test/rendering/fixtures/motion_reference.json` records a hash and both limits
for every sequence. The fingerprint is 64-bit FNV-1a over little-endian 32-bit
words in frame order. Each frame contributes render and output width and
height, then reset ordinal plus one (zero for none). Each top-down pixel
contributes luma, depth, packed half motion (X low), reactive, composition
and disocclusion (0 or 1). Analytic tests require exact zero for stationary
samples and at most 1/16 pixel error per component for moving samples.

## Ghosting gate

`GhostingMetrics.h` accepts a sequence of render-sized linear grayscale planes
in byte levels. The CPU resolve samples the last resolved image at the nearest
reprojected pixel. It rejects invalid, disoccluded or out-of-bounds history,
clamps accepted history to the current 3 by 3 range intersected with the
center value plus or minus 16, then blends with history weight
`(1 - reactive) / 2`. A capture can replace the resolved planes directly.

For each pixel let `e(t) = resolved(t) - instantaneous(t)`.

- `max_error` is the largest absolute value of `e(t)` over all pixels and frames.
- `trail_px` is the longest contiguous horizontal or vertical run in one frame
  where `abs(e(t) - e(t-1)) > 8`. This measures the difference between the
  resolved and reference temporal changes. Use zero prior error on the first
  frame and at every reset. The eight-level cutoff equals the maximum single
  clamped half-weight contribution.

Both values must be at or below the fixture limits. Initial calibration allows
zero trail everywhere. Peak error is capped at 8 levels for the shadow, 2 for
glass and 0 elsewhere. These limits qualify the synthetic CPU sequences only.
The owner retains a veto on captures even when both numeric checks pass.

Record each limit edit in the manifest's append-only `threshold_changes`
array with `fixture`, `metric`, `from` and `to`. An increase also needs a
nonempty `reason` for review. Keep the initial calibration fixed. The ratchet
replays the changes and checks the effective values, so an earlier explanation
cannot authorize a later increase.

Build `motion_history_test` and run CTest with the filter
`^(RenderHistory|MotionVectors|MotionFixtures|GhostingMetrics|MotionThresholdRatchet)`.
The ratchet also runs with `python3 -B test/rendering/test_motion_thresholds.py`.
