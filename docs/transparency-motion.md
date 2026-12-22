# Transparency and glass motion {#transparency-motion}

This decision record defines how transparent surfaces, Weighted Blended
Order-Independent Transparency (WBOIT) glass, and screen-space translucent
overlays participate in temporal reconstruction under the v0.6.0 motion
contract in [motion and render history](@ref motion-history).

The machine-readable summary lives in
`docs/schemas/transparency-motion-plan.v1.json`, and
`test/rendering/test_transparency_motion_plan.py` validates that summary against
the live draw-history inventory, reconstruction schema, and synthetic reference
thresholds.

## Decision

Luminumbra serves OIT accumulation, glass meshes, and pre-resolve transparent
overlays with **retained underlying opaque motion vectors paired with separate
render-resolution reactive and transparency/composition masks**
(`HistoryRouteFor(HistoryClass::Transparent)` ->
`underlying_motion_with_reactive_and_composition_masks`).

- **Opaque velocity stays authoritative:** `glass_oit_accum` (`glass_oit.frag`)
  runs depth-tested with depth writes disabled (`glDepthMask(GL_FALSE)`) and
  does not write to the G-buffer velocity attachment. `glass_oit_resolve`
  (`glass_oit_resolve.frag`), `god_rays` (`god_rays.frag`), `weather_overlay`
  (`weather_system.frag`), and `aerial` (`volumetric_lighting.frag`) blend onto
  the lit scene before `taau_resolve` (`taau_resolve.frag`) while leaving the
  underlying opaque velocity and reversed-Z depth intact.
- **Mask separation guides temporal blending:** Instead of overwriting the
  velocity buffer with a glass surface vector, transparent passes drive
  separate render-sized `R8_UNORM` `transparency_composition` and `reactive`
  masks alongside the `disocclusion` mask.
- **Post-resolve transients stay outside history:** `lightning_overlay`
  (`lightning_overlay.frag`) executes after `taau_resolve` and before
  `final_blit`, so single-frame lightning bolts and strike flashes never enter
  the temporal history ring.
- **Light-space glass tint shadows stay in lighting:** `ShadowDraw` and
  `GlassPaneItem` in the `shadow` stage write light-space `RGBA8` tint cascades
  (`shadow_tint.frag`) sampled during `lighting`. They do not emit screen-space
  motion vectors; moving tinted shadows on stationary receivers rely on
  neighborhood clamping and reactive escalation, matching the `occluder`
  shadow contract.

### Rejected alternatives

1. **Per-layer motion vectors (K-buffer / multi-layer velocity):**
   WBOIT collapses an unbounded stack of glass fragments into one weighted
   color accumulation buffer (`accum`) and one transmittance product (`reveal`)
   without per-layer sorting. Storing per-layer velocities and depths would
   require K-buffer allocation that breaks the `HistoryStorageBound` memory
   budget in [motion and render history](@ref motion-history) and still could not
   linearly reproject refractive UV offsets.
2. **Overwriting opaque velocity with frontmost glass motion:**
   Replacing the G-buffer vector at glass pixels with the glass pane's own
   velocity destroys correspondence for moving opaque geometry seen through
   stationary or slowly moving glass, producing immediate smearing on the
   `glass` reference fixture.

## Reconstruction wrapper inputs

Every pre-resolve transparent pixel supplies the reconstruction wrapper with
the exact `luminumbra.motion_vectors.v1` descriptor in
`docs/schemas/motion-vectors.v1.schema.json`:

| Input | Format and extent | Transparent-surface rule |
| --- | --- | --- |
| Motion vectors | `RG16F`, render extent, pixels, top-left origin, axes `["right", "down"]`, pixel center `[0.5, 0.5]`, `previous_minus_current`, `jitter.in_vectors = false` | Retain the underlying opaque surface motion vector. Do not overwrite with glass or overlay motion. |
| Device depth | Reversed Z in `[0, 1]`, `near = 1`, `far = 0`, `clear = 0` | Retain underlying opaque depth (`glDepthMask(GL_FALSE)` during glass and overlay passes). |
| Exposure | `R32F`, `[1, 1]`, `multiply_linear_hdr`, `neutral = 1` | Shared per-frame linear HDR exposure multiplier. |
| `transparency_composition` mask | `R8_UNORM`, render extent, `["opaque", "fully_composited"]` | `0` on uncovered opaque pixels; WBOIT effective coverage `1 - reveal` on resolved glass; overlay opacity / optical depth `1 - transmittance` on pre-resolve overlays. |
| `reactive` mask | `R8_UNORM`, render extent, `["stable", "reject_history"]` | Non-zero wherever `transparency_composition > 0`; scales down history weight according to `(1 - reactive) / 2` in the CPU reference and adapter curves in DLSS/FSR/XeSS wrappers; `1.0` (`255`) triggers full history rejection. |
| `disocclusion` mask | `R8_UNORM`, render extent, `["correspondence", "reject_history"]` | `1` where underlying opaque depth correspondence fails, reprojection leaves `[0, 1)^2`, or `RenderHistory` resets/lacks a valid plane; `0` otherwise. |

## Depth discontinuities behind glass

Because transparent surfaces do not write scene depth, the depth buffer under a
glass pixel stores the depth of the opaque surface visible behind the pane:

1. **Underlying opaque edge detection:** When a moving opaque foreground object
   passes behind glass across a static background (or disoccludes background
   behind glass), reprojecting pixel `(x, y)` with the retained underlying
   opaque motion vector and comparing current opaque depth against previous
   opaque depth detects the mismatch (`last.depth != current.depth`) and marks
   `disocclusion = 1`.
2. **Immediate edge rejection:** Any pixel with `disocclusion = 1` or an
   out-of-bounds reprojection rejects temporal history (`history_weight = 0`)
   and outputs the current frame sample directly, preventing background color
   through glass from bleeding across a newly exposed foreground silhouette.
3. **Refractive tap crossing an opaque edge:** `glass_oit.frag` offsets the
   `u_opaqueScene` lookup by view-space normal refraction (`u_refractionStrength`
   or slab thickness and IOR). Whenever the refractive screen-space offset
   exceeds `1.0` render pixel or samples across an opaque depth discontinuity
   behind glass, the underlying pixel's velocity no longer tracks the refracted
   radiance; the pixel escalates to the reject-history fallback (`reactive = 255`
   in `R8_UNORM`).
4. **Cleared sky depth behind glass (`depth == 0`):** Reversed-Z clear depth has
   no opaque geometry motion in the G-buffer. Consistent with
   `taau_resolve.frag`, glass over cleared sky depth rejects stale zero-motion
   history via the fallback path (`reactive = 255` / `disocclusion = 1`).

## Reject-history fallback

Whenever the underlying-motion + masks contract cannot guarantee accurate
temporal correspondence, the producer escalates to **`reject_history`**:
`reactive = 255` (`1.0` normalized in `R8_UNORM`) and/or `disocclusion = 1`,
forcing `history_weight = 0.0` so the reconstruction pass takes the current
sample cleanly with zero temporal carry-over.

Fallback triggers:

- **History invalidation or reset:** Any `RenderHistory` reset
  (`FirstVisibility`, `Reuse`, `MeshChange`, `SkeletonChange`, `Teleport`,
  `CameraCut`, `Resize`, `RenderScaleChange`, `WindowModeChange`,
  `DeviceReset`) or missing validity bit for `Color`, `Depth`, or `Motion`.
- **Opaque depth disocclusion behind glass:** Reprojected opaque depth does not
  match the current opaque depth behind the glass pixel.
- **Out-of-bounds reprojection:** Reprojected UV falls outside `[0, 1)^2`.
- **Cleared sky depth behind glass:** Underlying reversed-Z depth is `0`.
- **Refraction beyond tolerance or across depth edges:** Screen-space
  refractive offset exceeds `1.0` render pixel or crosses an opaque depth
  boundary.
- **Moving glass velocity divergence:** A moving glass pane or authored/runtime
  glass mesh diverges from the underlying opaque velocity by more than `1.0`
  render pixel, where Fresnel highlights, tint edges, or emissive trim would
  smear along the background vector.
- **Multi-layer overlapping OIT stack:** Overlapping refractive or high-opacity
  OIT layers whose weighted average cannot be tracked by a single underlying
  vector.
- **Rapid untracked pre-resolve overlays:** Fast rain/snow streaks in
  `weather_overlay`, sudden occlusion shifts in `god_rays`, or invalid
  volumetric history (`HistoryResource::Volumetrics` invalid) in `aerial`.
- **Post-TAAU transient overlays:** `lightning_overlay` runs after
  `taau_resolve` and is excluded from temporal history (`post_resolve_excluded`);
  if ever scheduled before `taau_resolve`, it must assert `reject_history`
  (`reactive = 255`).

## Fixture requirements and numeric thresholds

The deterministic CPU reference in `MotionFixtures.h`, `MotionFixtures.cpp`,
`GhostingMetrics.h`, and `GhostingMetrics.cpp` defines the baseline acceptance
gate recorded in `test/rendering/fixtures/motion_reference.json`.

### Required fixture (`glass`)

- **Sequence:** `kFrameCount = 7` frames at `40 × 24` render and output
  resolution with a `FirstVisibility` reset on frame `0`.
- **Geometry:** A moving striped opaque quad (`10 × 6`, `depth = 128`,
  `luma = 224` with `1/3` stripe modulation, horizontal travel
  `{0, 2, 5, 9, 12, 14, 15}` px) passing behind a stationary translucent glass
  pane (`18 × 16` at `(10, 4)`, `luma = 96`, 50% blend).
- **Correspondence and masks:** Glass-covered pixels retain the underlying
  opaque motion vector (tracking the moving striped quad behind the pane and
  exact zero on the stationary background behind the pane) and emit
  `transparency_composition = 128` and `reactive = 128` in `R8_UNORM`.
- **Fingerprint:** Must match the committed 64-bit FNV-1a digest
  `2fc5f5c8201e6a24` in `test/rendering/fixtures/motion_reference.json`.
- **Shadow tint analog:** Moving stained-glass shadow tint over a stationary
  opaque receiver follows the `occluder` fixture's lighting-change bounds.

### Numeric acceptance thresholds

| Metric | Limit | Reference source |
| --- | --- | --- |
| `glass` `max_error` | `<= 2` linear grayscale levels (`0..255`) | `test/rendering/fixtures/motion_reference.json` |
| `glass` `trail_px` | `<= 0` contiguous pixels (temporal diff cutoff `8` levels) | `test/rendering/fixtures/motion_reference.json`, `GhostingMetrics.cpp` |
| Shadow tint (`occluder`) `max_error` | `<= 8` linear grayscale levels | `test/rendering/fixtures/motion_reference.json` |
| Shadow tint (`occluder`) `trail_px` | `<= 0` contiguous pixels | `test/rendering/fixtures/motion_reference.json` |
| Stationary vector error behind glass | Exact `0.0` px per component | `test/rendering/motion_fixtures_test.cpp` |
| Moving vector error behind glass | `<= 1/16` (`0.0625`) px per component after `RG16F` rounding | `test/rendering/motion_fixtures_test.cpp` |
| History clamp box | `3 × 3` neighborhood intersected with `center ± 16` luma levels | `GhostingMetrics.cpp` |
| Reference history weight | `(1 - reactive) / 2` | `GhostingMetrics.cpp` |
| Mask invariants (`R8_UNORM`) | Opaque `composition == 0`; translucent `composition > 0` requires `reactive >= 1`; fallback `reactive == 255` | `docs/schemas/motion-vectors.v1.schema.json` |

Any increase to `max_error` or `trail_px` requires an append-only reviewed
entry in `test/rendering/fixtures/motion_reference.json` enforced by
`test/rendering/test_motion_thresholds.py`, and the owner retains a visual veto
on GPU captures even when numeric checks pass.

## Transparent draw-inventory mapping

Every transparent stage, command class, producer, and raster submission listed
in `test/rendering/test_draw_history_inventory.py` is mapped in
`docs/schemas/transparency-motion-plan.v1.json`:

| Stage | Draw classes | Relative to `taau_resolve` | Motion and mask contract | Fallback |
| --- | --- | --- | --- | --- |
| `shadow` | `ShadowDraw`, `GlassPaneItem` | Light-space pre-lighting | Writes light-space `RGBA8` glass tint cascades; no screen-space velocity or depth write. | `reject_history` (receiver clamp + reactive boost on moving tint shadows) |
| `glass_oit_accum` | `GlassAccum`, `GlassPaneItem`, `StaticGlass`, `RuntimeGlassBatch` | Pre-resolve | Retains underlying opaque velocity and depth; accumulates WBOIT color, `reveal`, and divergence signals. | `reject_history` (`reactive = 255`) |
| `glass_oit_resolve` | `GlassResolve` | Pre-resolve | Retains underlying opaque velocity; emits `transparency_composition = 1 - reveal` and `reactive` masks. | `reject_history` (`reactive = 255`) |
| `god_rays` | `Blend` | Pre-resolve | Retains underlying opaque velocity; additive ray contribution drives composition and intensity-scaled reactivity. | `reject_history` (`reactive = 255`) |
| `weather_overlay` | `Overlay` | Pre-resolve | Retains underlying opaque velocity; precipitation/fog opacity drives composition and reactivity. | `reject_history` (`reactive = 255`) |
| `aerial` | `Blend` | Pre-resolve | Retains underlying opaque velocity; optical depth `1 - transmittance` drives composition and reactivity. | `reject_history` (`reactive = 255`) |
| `lightning_overlay` | `Overlay` | Post-resolve | Runs after `taau_resolve`; transient strikes never enter temporal history. | `post_resolve_excluded` (`reactive = 255` if ever moved pre-resolve) |

Run the detector test with
`python3 -B test/rendering/test_transparency_motion_plan.py` or via CTest
(`TransparencyMotionPlan`).
