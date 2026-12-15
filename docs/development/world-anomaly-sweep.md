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

The world seed selects terrain. The build identifier and seed select the
diagnostic sample pool. Compare coordinates using the recorded `build`,
`preset_content_hash` and `options`. Every finding refers to its class and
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

## Default seed review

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

## Follow-up work

- Place one review camera per finding. For LOD checks, restore the sampled camera position and aim it at the measured seam.
- Shard additional seeds in CI and archive the JSON with the build and preset identities.
- Map findings by class and severity on an X/Z heatmap, showing sample coverage alongside the counts.
