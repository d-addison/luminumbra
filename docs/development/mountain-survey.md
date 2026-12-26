# Mountain survey

## Recommendation

Try the existing controls first. `SHIELD_WorldSystem::reinitialize_noise` already builds a
two-octave ridged field. In `CombineShapedHeightSample`, the continental spline can lift
a broad upland, the ridged field can put crests on it and the erosion field can interrupt
those crests. Climate also changes the ridge height. The island mask blends the whole
result back toward the 10 m offset. The shipped mask varies at 0.006, faster than the
0.0025 ridge field, so it can break up a ridge before it reads as a range.

That is evidence for trying longer wavelengths and less masking. Whether a particular
seed actually has long ranges separated by dry valleys needs the survey. No candidate
measurements or timings were taken during the source review. Look for
`ranges.separated_by_inland_valley` across seeds, then inspect the map for continuous
crests and the profile for broad floors. Check `crossing` alongside them. A high maximum
alone can come from a spike, and low ground can be too steep or wet to cross.

If the results show isolated peaks or broad plateaus without spines, a possible extra
term is a long, warped ridge belt. For horizontal position p in metres, use

```text
q = p + 120 W(p / 2200)
b = max(0, 1 - abs(N(q / 1800)) / 0.30)
delta_h = A * b² * (3 - 2b) * smoothstep(0.05, 0.45, continentalness) * (1 - erosion_01)
```

Here W is a two-component smooth noise field, N is independent signed smooth noise
in [-1, 1] and A is the maximum uplift in metres. This follows long zero contours,
tapers the shoulders and leaves intervening floors unraised. It would precede cliffs,
water carving and erosion. This is a fallback design only.

## Candidates

The three files in `test/fixtures/worldgen/mountains/` are comparison inputs. They use
the shipped mountain preset's schema, sampling revision, hydro, biomes and features.
Frequencies are in inverse metres. Spline outputs and amplitudes are in metres.

| File | Base | Continental | Erosion | Peaks | Peak amplitude | Top continental knot | Mask |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| cautious.json | .006 | .00065 | .0012 | .0016 | 105 | 120 | .0004 |
| balanced.json | .005 | .0005 | .0009 | .0012 | 130 | 165 | off |
| bold.json | .004 | .0004 | .0007 | .001 | 150 | 200 | off |

Source review found no value outside `world/TerrainSettings.h`. The loader's
`ValidateSettings` rejects peak amplitudes above 150, continental outputs outside
[-200, 200], peak outputs outside [0, 1] and non-increasing spline inputs. The bold
candidate reaches two inclusive ceilings. The other shaping terms also affect the
final elevation. The probe and loader test supply the repository data root
explicitly so biome and structure dependencies resolve outside the preset catalogue.
The loader test checks all three inputs and rejects any warning. Actual acceptance
still needs execution.

## Capture recipe

From the repository root with the diagnostic executable on the search path, run

```sh
mountain_probe --out survey --seed 424242 --size-m 8000 --step-m 16 \
    worlds/atlas/presets/mountains.json \
    test/fixtures/worldgen/mountains/cautious.json \
    test/fixtures/worldgen/mountains/balanced.json \
    test/fixtures/worldgen/mountains/bold.json
python3 tools/ppm_to_png.py survey/4-bold-424242-map.ppm
python3 tools/ppm_to_png.py survey/4-bold-424242-profile.ppm
```

Each input produces indexed JSON and two binary P6 pictures. The map runs west to east
and negative to positive Z down the page. Water is blue. All maps share the same
elevation colours from 0 to 290 m and light from the upper left. The west-east profile
marks the highest summit in red. Horizontal guides are 50 m apart. At the default
pitch, one horizontal pixel covers 8 m and one vertical pixel covers 1 m. Aim from
`camera_m` at `position_m` for each peak. These suggestions check the sampled terrain
and water along the view, and may still need adjustment for trees or unsampled cliffs.
Connected level summits count once. A flat map can have fewer than three peaks.

The defaults above include both edges of a square centred on the origin, giving
501 × 501 = 251,001 height and water pairs. The probe uses four workers, batches
shaped heights with hydro enabled and queries `GeneratedWaterAt` within each tile.
It accepts sides up to 64 km, caps the grid at 500 intervals per axis and rounds
interval counts down to keep the whole square. JSON records requested and effective
pitch. The cap is deterministic.
Elapsed seconds go to the console. Compare release timings against a minute per input.
Larger areas can cost more cold hydro and lake work even at a coarser pitch.

## Reading the numbers

- Percentiles select sorted index floor((count − 1) × fraction). Relief is maximum
  minus minimum inside each complete 1 km square from the map origin at its upper
  left. Shared boundary points count on both sides. A smaller map gets one window.
  Windows with fewer than two samples on either axis are skipped.
- The slope uses the largest adjoining rise on each axis over one sample step.
  `src/luminumbra_common/body/BodyMotion.h` specifies “Layered terrain uses the standing
  controller's inclusive 50 degree limit.” The probe calls `NormalQ15` and
  `BodyMotion.cpp::WalkableTerrain` on the resulting millimetre normal. The 45° rule
  applies to other contacts. Slope shares cover the full map. The dry walkable share
  excludes sea, lake and river samples. A coarse grid cannot certify body clearance.
- A range is a cardinally connected dry component at or above 80 m, reaching 110 m
  and spanning at least 500 m on X or Z. These are comparison thresholds. Two such
  components connected on dry land require an intervening dip below 80 m, at least
  30 m below both summits. A water gap alone fails this check.
- The crossing is the largest shortest-path distance between walkable pairs on
  opposite edges, using cardinal steps. It includes detours but excludes loops.
  The 8 × 8 evenly spaced starts count as reachable only in the winning component.
  Smaller grids use at most one start per cell. No crossing gives zero reachable.

## Vertical chunk cost

Read `activation.centre` and `activation.peaks` for the bold input. Each position is
a separate surface player. Compare against the shipped preset at the centre for
the same location. Peaks can move between presets. No observed cost is available yet.

The probe uses the centre and four shared corners of each 16 m chunk footprint,
reusing grid heights and batching missing samples even beyond the picture. For
historical sampling revision one it uses the engine's initial lists instead.
`SHIELD_WorldSystem::world_to_chunk_coords` floors heights, including negatives.
`World::AddSurfaceColumnChunks` counts the inclusive span plus both margins.
A 200 m summit on a flat shelf costs no more vertical chunks than a flat lowland.

- The initial radius-12 square has 625 columns and 1,875 chunks on flat ground.
- `SHIELD_WorldSystem::update_chunk_activation` requests every surface layer in
  a circular footprint. Only Chebyshev rings through 12 also receive a chunk
  above and below. `streaming_radius_for_pressure` can choose 20, 24 or the full
  32 chunks for a single player. The full disc has 3,209 columns and 1,250 margin
  chunks. Flat demand is 4,459, leaving 3,733 for extra vertical layers.
- For each disc, `extra_vertical_vs_flat` sums the highest minus lowest chunk Y in
  each footprint. `wanted` includes the baseline and margins. Negative `headroom`
  means demand exceeds `World::kStreamingMaxActiveChunks` (8,192) before trimming.
  These are local surface demands. Multiple players, cave interiors, edits and
  temporary retained chunks can change live occupancy.
