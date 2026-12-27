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

Three further inputs switch on the crease relief terms in `terrain.shaping.*`
(`ridge_*`, `gorge_*`, `crease_onset`). The terms are off while `ridge_amplitude` and
`gorge_depth` are 0, so no other preset changes. They need `surface_sampling_revision`
3 or later. A ridge belt follows a zero contour of its own noise field, rises to
`ridge_amplitude` metres on the line and falls to nothing at `ridge_width` of the
field. Saddles along the belt come from `ridge_variation`. A gorge is the same contour
cut down by `gorge_depth`, with fords left by `gorge_variation`. Both are weighted by
continentalness above `crease_onset`, so they appear on uplands only.

| File | Shape | Ridge (m, 1/m, width, saddles) | Gorge (m, 1/m, width, fords) |
| --- | --- | --- | --- |
| ridgeline.json | long sharp ridges with shallow side valleys | 140, .00075, .65, .72 | 9, .0012, .25, .5 |
| massif.json | broad massifs cut by deep gorges | 105, .00075, .78, .78 | 40, .00085, .52, .6 |
| stepped.json | terraced cliffs with hanging valleys | 130, .00075, .64, .72 | 26, .0008, .34, .75 |

Source review found no value outside `world/TerrainSettings.h`. The loader's
`ValidateSettings` rejects peak amplitudes above 150, continental outputs outside
[-200, 200], peak outputs outside [0, 1] and non-increasing spline inputs. The bold
candidate reaches two inclusive ceilings. The other shaping terms also affect the
final elevation. The probe and loader test supply the repository data root
explicitly so biome and structure dependencies resolve outside the preset catalogue.
The loader warns when a crease term is steep enough to make walls
(`size * frequency / width` above 1, see `CreaseSlopeIndex`); the largest term of
the candidates is about 0.16 (ridgeline), 0.10 (massif) and 0.15 (stepped). A world
with a crease term on also samples a 5-by-5 lattice at 4 m per column for the loaded
vertical span, because the crest apex can stand above the 5-point samples.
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

`--seeds N` repeats each input over N consecutive seeds (the pictures come from the
first). `--require-landmarks SHARE` exits with status 3 when any seed's share of starts
with a landmark falls below SHARE, so a script can gate on it. The landmark search
looks at every summit of the map (any local maximum above the relief minimum), not only
the three the pictures use. `--require-walkable SHARE` gates `walkable_share_of_land`
(dry cells under the slope limit, over all dry cells), `--require-passes` gates every
ridge line over 1500 m having two walkable passes, and `--require-spawn` gates the
player start (`TerrainSpawn`) carrying the player a kilometre (in a straight line) over
connected walkable ground, or half the map on a smaller one. A gate that was asked for
but could not measure fails, never passes: `--require-spawn` and `--require-start-landmark`
fail when the spawn lies outside the map (`spawn.measured` is false; enlarge `--size-m`),
and `--require-passes` fails when the map holds no ridge line over 1500 m.
`--require-start-landmark` gates the real start: `spawn.landmark.found` must be true for
every seed. This is the owner's rule (one great landmark in sight of every start). The
`--require-landmarks` share is over the 128 m lattice of starts, a different and broader
population, and does not stand in for it. `spawn.landmark` also lists, for a start without
a landmark, how many tall summits were in range, reached on foot, at a walk within the
window (`on_foot_in_window`), and in sight, so the blocking step shows. The report holds all of these under `walkable_share_of_land`,
`walkable_components`, `passes` and `spawn`. None of the gates is wired into a CTest
until a native run has set the floor; the crease candidates are expected to stay near
0.9 of land walkable with every ridge line passable.

The landmark `examples` run from the shortest walk to the longest, four evenly spread
by walk length; the capture plan takes its valley view from the lower half and its
distant view from the longest.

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

## Slope histogram, passes and landmarks

- `slope_histogram` is the share of samples in each 5° bin (18 bins), same slope as
  above, so bins at 50° and over are not walkable.
- A pass is a saddle: the cell where two separate regions of land above 80 m first
  join when heights are taken from the top down. Its prominence is the lower region's
  top minus the saddle height; only saddles with at least 40 m prominence count. A
  saddle is walkable when a walkable path joins its two sides. `passes` reports all
  saddles, walkable ones, counts per range and how many ranges longer than 1.5 km
  have at least two walkable passes.
- A landmark for a start is a summit at least 100 m above the start, with a walkable
  path to it of 5 to 10 minutes at the walking speed of the body step (4 m/s: 1200 to
  2400 m; the earlier survey used 400 to 900 m, so shares measured then are not
  comparable) and a clear line of sight from eye height (terrain read by
  bilinear interpolation along the line, so a start on a slope is not blocked by the
  rounding of the cell it looks over). Starts are a
  128 m lattice of walkable cells at least 2400 m from the map edge. `landmarks`
  reports the share of starts with one, the share with 100 m of relief within 300 m,
  the path length distribution and the first start that lacks one. No upper height
  limit applies, so taller landmarks later pass the same check. `examples` lists the
  first starts that have one, with the summit and walking distance.

The sight and walking rules live in `src/luminumbra_common/world/LandmarkSight.h`. The
survey and the start search of a preset with `generation_params.start` (see the engine
guide, "Landmark start") call the same functions. With that block the probe reports the
search under `start_search` (time, candidates judged, whether every rule was met, whether
the cap ended it) and judges the start it chose, on its own 16 m grid. The lattice share
and the start are different populations: the lattice counts every walkable cell, the
start is one place per seed.

`python3 tools/mountain_survey_map.py survey/1-ridgeline-424242.json maps/ridgeline.png`
draws the probe's top-down map with the start (ring) and its landmark (triangle).

Add `--passes` to box every range longer than 1.5 km (green when it has two walkable
passes, red when not, numbered as in `passes.ranges`) and to mark each saddle in those
ranges (green walkable, red steep). The report carries what it needs: `bounds_m` per
range and `saddles_listed` (position, prominence, walkable, range index; at most 96).

`python3 tools/mountain_capture_plan.py survey/1-ridgeline-424242.json
test/fixtures/worldgen/mountains/ridgeline.json --out shots/ridgeline` writes six
matched scene files (valley floor, pass, summit, distant, dusk, mist) and a
`commands.txt` of native capture commands for one report. Each camera stands on ground
the survey sampled. It runs nothing. The commands pass `--hidden-window`.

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
