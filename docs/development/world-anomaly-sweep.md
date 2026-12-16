# Headless world anomaly sweep

Run the CPU checks from the repository root after configuring the Release preset.

```sh
cmake --build --preset release --parallel 2 --target luminumbra_world_anomaly_sweep world_anomaly_sweep_test
ctest --preset release -R '^WorldAnomalySweep' --no-tests=error --output-on-failure
build/release/bin/luminumbra_world_anomaly_sweep --preset worlds/atlas/presets/default.json --seed 424242 --out build/world-anomaly.json
```

Omit `--out` to write JSON to stdout. The console preview goes to stderr.
Add `--fail-on-findings` to return 1 after writing a report with findings.
Errors also return 1 and invalid arguments return 2.

## Reading a report

The world seed selects terrain and a stable diagnostic pool. The default offset
preserves the original review locations across builds. To replay a different
pool, pass its recorded `options.sampling_seed` as `--sampling-seed N`.
The world seed still controls generation and dressing. Compare coordinates
using the recorded `build`, `preset_content_hash` and `options`. Every finding refers to its class and
zero-based sample index. The JSON stores coordinates, measurements and limits
in millimetres. A seam sample is a camera position, so the measured gap may
be well outside the camera search extent.

The defaults select up to four points per class within 4096 m of the origin
on each horizontal axis. Use `--samples-per-class` and `--extent-m` to change
that budget. River and lake edges share the inland water class. Each location
checks up to 64 nearest tree, rock and bush placements within 48 m against
generated voxel surfaces. The allowed base displacement after intended settling
is 0.5 m up and 0.75 m down. A missing ground hit gives a lower bound on the gap.

The default roof limit is two one-metre voxels. Set `--thin-roof-voxels` to
an integer from 1 to 8. The sweep checks both refined density crossings at
sample columns and solid voxel counts above cave air in the surrounding chunk.
A shared chunk face or LOD height gap above 0.25 m warrants review.

### How to interpret a seam

The legacy probe compares the quantized F1 vertex with the interpolated F2
edge. Only the higher tile's downward skirt can cover the difference. The
reported gap is the remaining exposure after that skirt (4 m for F1, 8 m
for F2). The full-resolution handover gets no skirt allowance.

The volume ladder uses overlapping coverage. At each original probe X/Z,
both tiers sample the pristine band-limited density field using the exact
terrain height. The proxy finds the highest air-to-solid crossing by linear
interpolation between each tier's vertically aligned nodes. A missing
crossing fails the check. The coarse field is evaluated off its horizontal
grid here. This measures agreement between the two fields at one column.
Only native capture can establish what the rendered triangles cover.

## Original default seed review

The Release build identified itself as `0.3.3-dev+c7aa0ab70fa7` with the sweep
changes in the working tree. The default Atlas preset hash was
`a6df0880180bfc87` and seed `424242` produced sampling seed
`1057593446`. Two runs took 17.40 s and 13.80 s and produced identical JSON.
The sweep checked 954 placements at 20 locations. The cave catalogue scan
reached its 4096-cell budget.

| Sample class | Locations | Findings |
| --- | ---: | ---: |
| `steep_slope` | 4 | 0 |
| `cave_mouth` | 4 | 8 |
| `water_edge` | 4 | 0 |
| `biome_border` | 4 | 0 |
| `lod_seam` | 4 | 21 |

All eight cave-mouth findings appear first. No buried props or shared chunk
face gaps exceeded their limits. Of the 21 LOD findings, 14 compare F1/F2 edge
heights and seven use height proxies for volumetric tiers. These measurements
flag potential cracks for review. The sweep does not inspect rendered meshes.

| Check | World X, Y, Z (m) | Measurement (m) | Threshold (m) |
| --- | --- | ---: | ---: |
| Roof thickness | -3592.200, -14.949, 3940.174 | 1.601 | 2.000 |
| Floating tree | -1375.052, 13.657, 1305.191 | 11.952 | 0.500 |
| Floating tree | -1351.742, 18.111, 1305.867 | 0.819 | 0.500 |
| Floating rock | 370.730, 0.389, 367.929 | 10.583 | 0.500 |
| Floating rock | 361.179, 3.366, 375.719 | 4.303 | 0.500 |
| Floating tree | 369.624, 4.129, 375.524 | 4.126 | 0.500 |
| Floating tree | 357.780, 4.625, 376.008 | 1.879 | 0.500 |
| Floating tree | -3596.187, 5.513, 3940.221 | At least 64.000 | 0.500 |
| Z edge F1/F2 | -2564.000, 4.563, -4096.000 | 1.594 | 0.250 |
| Z edge F1/F2 | -2564.000, -0.688, -3072.000 | 1.406 | 0.250 |
| X edge F1/F2 | -2560.000, 1.625, -3068.000 | 1.094 | 0.250 |
| Z edge F1/F2 | -1796.000, 5.500, -2560.000 | 0.281 | 0.250 |
| X edge F1/F2 | -1024.000, 10.688, -3580.000 | 1.219 | 0.250 |
| X edge F1/F2 | -1024.000, 9.125, -3068.000 | 1.625 | 0.250 |
| V1/V2 proxy | -776.000, 0.750, -3588.000 | 0.500 | 0.250 |
| V3/V4 proxy | 2272.000, -3.500, -3600.000 | 2.219 | 0.250 |
| X edge F1/F2 | -3584.000, 7.750, 2052.000 | 0.344 | 0.250 |
| X edge F1/F2 | -2048.000, 10.125, 1532.000 | 0.938 | 0.250 |
| V4/V5 proxy | 5184.000, 9.875, 1568.000 | 2.375 | 0.250 |
| X edge F1/F2 | 512.000, 12.563, 1532.000 | 0.313 | 0.250 |
| X edge F1/F2 | 512.000, 2.563, 1860.000 | 0.469 | 0.250 |
| X edge F1/F2 | 512.000, 11.125, 2052.000 | 0.656 | 0.250 |
| Z edge F1/F2 | 1284.000, 8.438, 1024.000 | 0.281 | 0.250 |
| V3/V4 proxy | 5376.000, -1.875, 1872.000 | 8.781 | 0.250 |
| V4/V5 proxy | 9472.000, 5.000, 1888.000 | 1.313 | 0.250 |
| Z edge F1/F2 | 1532.000, 12.438, 0.000 | 0.313 | 0.250 |
| X edge F1/F2 | 2560.000, 8.000, 1540.000 | 0.281 | 0.250 |
| V3/V4 proxy | 5696.000, 10.375, 880.000 | 0.688 | 0.250 |
| V4/V5 proxy | 9792.000, 4.250, 864.000 | 0.375 | 0.250 |

## Second baseline

The original tool mixed the build string into sampling. On build
`0.3.3-dev+fb923a45b8d8`, seed 424242 selected pool `1481357114`.
This pass checked 849 props and reported 26 findings. The same seven floating
props recur at the positions above. The other 19 findings follow.

| Check | World X, Y, Z (m) | Measurement (m) | Threshold (m) |
| --- | --- | ---: | ---: |
| Roof thickness | -3595.688, -15.735, 3941.576 | 1.549 | 2.000 |
| Buried tree | 4072.304, 4.998, 3958.313 | -0.941 | 0.750 |
| X edge F1/F2 | -1024.000, 5.063, 84.000 | 0.281 | 0.250 |
| Z edge F1/F2 | 84.000, 6.313, -1024.000 | 0.281 | 0.250 |
| Z edge F1/F2 | 516.000, 6.125, 1024.000 | 0.344 | 0.250 |
| V2/V3 proxy | 2128.000, 6.813, 88.000 | 0.813 | 0.250 |
| V3/V4 proxy | 4160.000, 7.625, 80.000 | 1.000 | 0.250 |
| Z edge F1/F2 | 508.000, 14.125, -1024.000 | 0.594 | 0.250 |
| Z edge F1/F2 | 564.000, 0.500, 1024.000 | 0.344 | 0.250 |
| X edge F1/F2 | 1536.000, 8.250, -84.000 | 0.438 | 0.250 |
| X edge F1/F2 | 1536.000, 14.000, 4.000 | 0.344 | 0.250 |
| V2/V3 proxy | 2608.000, 6.313, -88.000 | 0.625 | 0.250 |
| V4/V5 proxy | 8704.000, 18.188, -96.000 | 4.719 | 0.250 |
| Z edge F1/F2 | 1532.000, 19.125, 1024.000 | 0.688 | 0.250 |
| Z edge F1/F2 | 2564.000, 11.688, 512.000 | 0.313 | 0.250 |
| Z edge F1/F2 | -516.000, 7.875, 1536.000 | 0.594 | 0.250 |
| Z edge F1/F2 | 516.000, 11.375, 2048.000 | 0.531 | 0.250 |
| X edge F1/F2 | 1024.000, 6.188, 2292.000 | 0.844 | 0.250 |
| V3/V4 proxy | 3840.000, 8.563, 2288.000 | 0.438 | 0.250 |

## Results after correction

The regression `WorldAnomalySweepWorld.Atlas424242HasNoFindings` runs the
headless entry point with the original sample pool and `--fail-on-findings`.
It checks all five classes, 20 anchors and at least 900 supported props.
The cave catalogue still stops at its original 4096-cell bound.

With preset content hash `0b15fa5d2076b56a`, the original pool checked
949 props and the second pool checked 840. Both returned zero findings
in every class at the same locations as their respective baselines.

- Dressing previously used the heightmap above carved hollows. The scatter
  now checks the four voxel corners on successive one-metre planes, settles
  on a nearby crossing and rejects unsupported sites. The offset for each
  kind of prop is preserved. A structure stamped at (4072, 3958) accounted
  for the buried tree in the second pool. Scatter excludes stamped cells.
- Noise could reach the floor of a carved shaft because its cap used depth
  below the uncut surface. Atlas default now selects surface sampling
  revision 4, protecting two metres of rock from the signed opening surface.
  Replaying the old preset with the corrected sweep leaves just the 1.601 m
  roof. A separate diagnostic run with `--thin-roof-voxels 8` makes the new
  thickness visible in the report. It measures 2.527 m under the same
  −14.949 m shaft floor. The regression still uses the 2 m threshold.
  Explicit revision 3 saves keep the previous field. The selector already
  contributes to the preset, terrain and far-world identities.
- The original 14 legacy comparisons ignored skirts already in the mesh.
  The largest step was 1.625 m. No legacy mesh bytes needed to change.
- The original seven volume proxies compared legacy heightmap samples at
  different locations. Terrain curvature and the legacy river filter affected
  those comparisons. At (5376, 1872) the old gap was 8.781 m. The V3 and V4
  density crossings are about −3.647 m and −3.458 m. Their 0.189 m difference
  is the largest of the 16 original probes. The threshold remains 0.25 m.

## Native capture poses

For each row capture the original and corrected builds from the same pose
on freshly generated Atlas default, seed 424242. Confirm effective Ladder,
band-limited caves and settled coverage. Keep the capture size and field of
view fixed. The sampled camera anchors supply X/Z. The suggested elevation
is 160 m and the target is the original finding position. Angles are degrees
with yaw from +X toward +Z and positive pitch up. Inspect for exposed sky or
missing terrain at the overlap. These are capture instructions only.

### Original pool

| Tiers | Target X, Y, Z (m) | Camera X, Y, Z (m) | Yaw, pitch (°) |
| --- | --- | --- | --- |
| V1/V2 | -776.000, 0.750, -3588.000 | -1800, 160, -3592 | 0.224, -8.840 |
| V3/V4 | 2272.000, -3.500, -3600.000 | -1800, 160, -3592 | -0.113, -2.299 |
| V4/V5 | 5184.000, 9.875, 1568.000 | -2949, 160, 1549 | 0.134, -1.057 |
| V3/V4 | 5376.000, -1.875, 1872.000 | 1280, 160, 1857 | 0.210, -2.263 |
| V4/V5 | 9472.000, 5.000, 1888.000 | 1280, 160, 1857 | 0.217, -1.084 |
| V3/V4 | 5696.000, 10.375, 880.000 | 1631, 160, 894 | -0.197, -2.108 |
| V4/V5 | 9792.000, 4.250, 864.000 | 1631, 160, 894 | -0.211, -1.093 |

Also inspect (5696, 896) in the (5696, 880) view. A separate probe at that
neighboring shared vertex found a 0.413 m difference between the two fields.
It lies outside the original probe set. The headless check cannot determine
whether the overlap hides it.

### Second pool

| Tiers | Target X, Y, Z (m) | Camera X, Y, Z (m) | Yaw, pitch (°) |
| --- | --- | --- | --- |
| V2/V3 | 2128.000, 6.813, 88.000 | 86, 160, 85 | 0.084, -4.290 |
| V3/V4 | 4160.000, 7.625, 80.000 | 86, 160, 85 | -0.070, -2.142 |
| V2/V3 | 2608.000, 6.313, -88.000 | 562, 160, -88 | 0.000, -4.296 |
| V4/V5 | 8704.000, 18.188, -96.000 | 562, 160, -88 | -0.056, -0.998 |
| V3/V4 | 3840.000, 8.563, 2288.000 | -232, 160, 2292 | -0.056, -2.130 |

## Follow-up work

- Shard additional seeds in CI and archive the JSON with the build and preset identities.
- Map findings by class and severity on an X/Z heatmap, showing sample coverage alongside the counts.
