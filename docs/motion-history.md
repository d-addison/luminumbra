# Motion and render history {#motion-history}

The v0.6.0 headless contract defines what a reconstruction wrapper receives.
It supersedes previous-world-position varyings as the interface between passes.
The implementation lives under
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
glass, retain the underlying vector and use reactive and composition masks; see
[transparency and glass motion](@ref transparency-motion) for the decision record,
depth-discontinuity rules, reject-history fallback and transparent inventory
mapping.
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
   skeleton change reset the affected set. A camera cut, teleport, world swap
   or device reset invalidates every plane in the affected view. The renderer
   uses the shadow scheduler's jump and snap thresholds for camera discontinuities.
   Resize, render-scale and window-mode changes reset color, depth, motion,
   ambient occlusion and volumetrics. Scalar exposure survives those three
   events. A resolve toggle resets only color and depth.
2. Acquire the previous key with `read` for each required plane. Color, depth,
   motion, ambient occlusion, volumetrics and exposure have independent
   publication keys. A missing key forbids sampling. Discard cached keys on reset.
3. Use `next_write` for the pending frame. On completion, `publish` its key
   and exactly the planes written. Omitted planes expire. A reset advances the
   generation without advancing the frame number. Each unaffected plane retains
   its publication key and last reset reason. A stale completion cannot publish
   into a new generation. Meter readbacks carry the exposure generation so a
   late result from an earlier view cannot change adaptation.

The temporal resolve requires color and depth from the same completed frame.
It binds current inputs in both history slots if either key is absent. Each
normal resolve writes raw reversed depth and resolved color together. Replay
uses the original inputs and writes only scratch color. Motion locates the
previous pixel. The shader transforms current depth into the previous camera
and samples the nearest previous depth before fetching color. It allows
a relative difference of 1/1024 of the larger depth. This distinguishes
clear from distant geometry and resolves to exact equality for the fixture's
byte levels. The CPU resolve checks depth independently of the fixture mask.

## History storage bound

For one view with positive output dimensions `W × H`, let `s` be the finite
render scale clamped to [0.5, 1]. Compute each scaled dimension separately
with a single-precision product and round to nearest, ties up. Let `C` be the
configured cap on retained skinned instances.

```text
R = round(W × s) × round(H × s)    render pixels
O = W × H                          output pixels
B = 4 × R + 24 × O + 32,768 × C   bytes
```

| Storage | Size | Maximum bytes |
| --- | --- | ---: |
| One RG16F G-buffer velocity image | 2 half floats per render pixel | 4 × R |
| Two RGBA16F TAAU images | 4 half floats per output pixel in each image | 16 × O |
| Two R32F depth images | 1 float per output pixel in each image | 8 × O |
| Two banks per skinned instance | 2 × 256 joints × 16 floats × 4 bytes | 32,768 × C |

The image cost per render pixel is `4 + 24 × O / R` bytes. That is 28 bytes at
native resolution and 100 bytes at half scale with even output dimensions.
For example, 1920 × 1080 at half scale with 64 slots uses at most 53,937,152
bytes. Both color and depth pairs remain allocated when TAAU is disabled.

`HistoryStorageBound` computes the logical payload in checked 64-bit arithmetic.
It excludes driver padding, retired storage still referenced by queued commands,
CPU metadata, current-pose upload scratch and ordinary scene attachments.
Publication keys alone allocate no images. A frozen diagnostic replay temporarily
needs another `8 × O` bytes for its separate output. It cannot update history
and releases that scratch on exit.

`RenderPipeline::set_palette_history_cap` selects the reservation before startup.
The default cap of 64 reserves 2 MiB in one GPU buffer. Zero disables palette
retention. Each bank has a preallocated CPU slot list with the versioned EnTT
entity, geometry handle, skeleton identity, joint count, model and morph weights.
The pass also reserves 16 KiB of CPU scratch for reduced joint palettes.
Each successful skinned submission reads the last completed bank and writes
its pose to the other bank. Overflow leaves drawing enabled. Missing or
incompatible poses, including a change of joint remap, use camera motion alone.

The rigid cache preserves the last submitted model by versioned entity and mesh
path across rebuilds. It stores two frame keys and one matrix per prop and
reserves one scratch matrix per prop at cache rebuild. Batches with moving
props use the direct path and split the existing matrix upload buffer between
current and previous models. Stationary GPU candidates need no second upload
or visibility readback.

The pipeline publishes the motion key with the unjittered camera at frame end.
Standalone hosts publish on successful G-buffer completion. Frozen replays
reuse the prior inputs without publishing. A skipped submission expires when
another frame completes. Simulation ticks never advance the banks.

Resize and scale changes invalidate history and keep the five texture names.
Only changes in an image's actual dimensions redefine its storage. Scale changes
leave all four output images untouched. The registry counts every successful history
storage allocation or redefinition, including allocations freed before frame end.
`history_storage()` reports that cumulative count, live target count and separate
image and palette bytes without constructing an allocation ledger. Normal frames
swap the write index and overwrite reserved slots without allocating.

The headless `HistoryStorage` tests measure heap allocations during publication
and slot updates. The software-GL `HistoryStorageGl` tests check the counters,
actual formats and sizes, target reuse and temporary allocation detection.
Frame-time deltas are record-only evidence for v0.8.0. No timing threshold applies.

## Particle motion vectors

`ParticlePass` pairs each 24-byte `Rhi::ParticleInstance` with a 16-byte
`Rhi::ParticleMotionHistory` record (`prev_pos` and validity flag) in a
double-buffered persistent-mapped ring owned by `Rhi::ParticleBuffers`. Both
history rings are reserved once at `init_buffers()` (`2 × 65,536 × 16` bytes)
and reused in place across frames with zero per-frame heap or GPU allocations.
Ring slot reuse and newly spawned particles clear their history flag so
previous positions never leak across generations.

Both the instanced billboard path (`Rhi::ParticleTopology::BillboardStrip`,
`magical_particles.vert` + `magical_particles.frag`) and the geometry-expanded
magical particles path (`Rhi::ParticleTopology::GeometryPoints`,
`magical_particles.vert` + `magical_particles.geom` + `magical_particles.frag`)
compute unjittered current and previous clip positions per corner and write
v1 render-pixel motion vectors (`previous - current`, top-left right/down) to
the render-sized `RG16F` motion attachment with blending disabled on that
attachment. Build `particle_motion_test` and run `^ParticleMotionGl[.]` under
software GL to verify vector accuracy against the `particles` burst reference,
ghosting trail thresholds, Halton jitter invariance, and flat allocation counters.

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

## Water motion vectors and reject-history fallback

`WaterPass` emits render-resolution RG16F motion vectors for live chunk water
directly through `Rhi::WaterMotionDraw` (`res/shaders/water_motion.vert` and
`res/shaders/water_motion.frag`) into the existing `gbuffer_motion` attachment,
adding no extra history texture allocation.

- **Wave displacement and flow.** `water_motion.vert` evaluates the same three
  Gerstner swells as `water.vert` at `u_time` and `u_prev_time` (mirrored in
  `WaterMotion.h`). `water_motion.frag` applies the flow-map advection
  (`u_flow_map`, matching `water.frag`'s `0.35` ripple drift scale) and any
  explicit world-space surface velocity, then projects current and previous
  world points through the unjittered view-projection matrices so Halton jitter
  cancels to exact zero on calm stationary water. Submerged triangles under dry
  terrain execute the same depth discard as `water.frag`, and depth testing
  against the shared reversed-Z depth buffer protects foreground occluders.
- **Documented reject-history rule (never a silent default).** Whenever a water
  surface cannot be served with valid correspondence, it writes the finite
  pixel displacement `(-2 × W, 2 × H)` for the render extent. This is
  `kWaterRejectHistoryNdc = (4.0, 4.0)` converted to the same right/down
  pixels as every other motion writer. The GL history UV moves by
  `(-2, -2)`, forcing unconditional history
  rejection without producing non-finite texels. `EvaluateWaterMotionPolicy`
  triggers reject-history on first visibility or any history reset, invalid or
  zero previous view-projection, non-finite/negative/`> 1.0 s` time steps,
  non-finite transforms or flow parameters, points behind the camera
  (`w <= 1e-5`), and surfaces explicitly marked unservable (such as turbulent
  waterfall veils that have no single-point surface correspondence). Distant
  far-world water sheets remain flat static surfaces handled by G-buffer camera
  reprojection.

## Glass and transparent overlays

With TAAU enabled, the RHI clears the reactive and composition images before
stage selection, including frames without glass. All three masks use separate
render-sized R8 UNORM images. They cost `3 × R` bytes of current-frame scratch
outside the retained history bound. WBOIT keeps opaque depth and motion intact.
During accumulation the disocclusion image temporarily counts layers in
half-unit increments. A refractive tap across a depth edge or beyond one pixel
saturates this count. So does camera-induced pane motion differing from the
underlying vector by more than one pixel. A stationary pane keeps tracking
the moving surface behind it.

Glass resolve writes `1 - reveal` to composition. Reactive tracks that coverage
and rises to one on saturation. This conservatively rejects any overlap and
changes to the ordered pane, authored mesh or runtime mesh transforms. This
avoids assuming stable instance identities for runtime batches.
Weather, god rays and aerial fog combine their coverage with the existing
masks. Untracked precipitation and froxel contributions reject history.
Lightning and particles remain after temporal resolve.

TAAU reads jitter-free previous-minus-current render pixels directly.
Both correspondence and color sampling flip Y to address GL textures.
It overwrites disocclusion at render resolution before resolving color.
A missing history plane, reset, clear depth, off-screen sample, depth mismatch
or transition into or out of composition forces the current sample. Full
reactivity also bypasses temporal blending and sharpening. Otherwise the
resolve applies the neighborhood clamp and reactive weight described below.

After copying the resolved color and current scene alpha back to lighting,
the RHI stores reversed Z in the private RGBA16F history alpha. Its sign
records composition coverage. The correspondence pass compares signed
binary16 metadata after camera reprojection. The color pass also checks
the full R32F history depth before blending. A frozen
replay writes only to scratch and cannot publish history.

## Shared fixtures and CPU reference

`MotionFixtures.h` lists the scenarios. `MakeScript` produces seven ordered
frames per scenario. Layer index identifies a surface across frames. For a
software capture, replay the script with the same render and output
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
glass and 0 elsewhere. The software GL glass capture uses the same limits
as its CPU reference.
The owner retains a veto on captures even when both numeric checks pass.

Record each limit edit in the manifest's append-only `threshold_changes`
array with `fixture`, `metric`, `from` and `to`. An increase also needs a
nonempty `reason` for review. Keep the initial calibration fixed. The ratchet
replays the changes and checks the effective values, so an earlier explanation
cannot authorize a later increase.

## Foliage sway motion

Instanced foliage scatter (`FoliagePass`, `Rhi::FoliageDraw`) consolidates wind
displacement into `foliageSway()` in `res/shaders/foliage.vert` (mirrored by
`FoliageSway.h`). Both current and previous positions are evaluated from the
same undisplaced vertex at `u_time` and `u_prevTime`, subpixel NDC jitter is
removed from the current clip position, and `res/shaders/foliage.frag` emits
the jitter-free screen motion vector at location 1 (`gMotionVector`) into the
shared RG16F `gbuffer_motion` plane without alpha blending. Stationary roots,
non-swaying clutter and calm blades emit exact zero across the Halton jitter
cycle; disabling the sway vector (`sway_motion_enabled = false`) breaks both
the 1/16 pixel reference check and the committed `foliage` ghosting limit.

Build `motion_history_test` and run CTest with the filters `^HistoryStorage[.]`
and `^(RenderHistory|MotionVectors|MotionFixtures|GhostingMetrics|FoliageSway|MotionThresholdRatchet|FoliageMotionWiring|TransparencyMotionPlan)`.
Build `pass_context_test` and select `^(HistoryStorageGl|MotionHistoryGl|FoliageMotionGl)[.]` under
software GL. The same binary includes
`RhiDraw.MovingOccluderMatchesReferenceMaskAndInvalidatedPlanesStayUnbound`
and `RhiCompute.LuminanceGeometricMean` for depth rejection, invalid bindings
and late exposure readbacks. The draw fixtures read back RG16F and reversed depth. They cover
half-scale rigid translation, camera motion, stationary jitter, entity reuse,
reordered two-bone draws and frozen replay. Substituting the current pose for
the previous one loses the right actor's expected two-pixel displacement.
Build `glass_motion_test` and select `^glass-(over-moving-object|history-rejection)$`
under software GL. The first test replays the seven glass frames through WBOIT
and TAAU, checks mask bytes and underlying motion and depth, and requires the
same capture with glass mask writes disabled to exceed at least one limit. The
second probes stable history weight, rejection and clearing between frames.
The ratchet also runs with `python3 -B test/rendering/test_motion_thresholds.py`,
and the transparency detector runs with
`python3 -B test/rendering/test_transparency_motion_plan.py`.
