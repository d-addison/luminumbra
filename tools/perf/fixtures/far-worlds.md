# Far budget world provenance

The matrix fixes seed 424242, preset revision 9 and ordered camera paths for
`default`, `mountains`, `cave_dense` and the edited default world. Traversals
last 60 seconds at 30 ticks/second with speed 8 m/s and cold-cache intent.
`far-mountains.traversal` follows a surface flight at 260 m; the cave traversal
starts at 260 m before descending through its tick-zero prepared opening.
The headless world test checks surface clearance, prepares the cave opening
and checks the nearest live signed-distance node at every underground tick.
The default settled pose is the first surface-flight point. The edited camera
observes the recipe site from 120 m while orbiting, then holds one fixed pose
from the final edit (tick 1360) through the last tick, as the edit workload
contract requires.

Preset identities use FNV-1a over sorted compact JSON without a trailing newline,
matching `preset_checksum` in `tools/test_frozen_terrain_presets.py`. The oracle
reproduces default `94470a731111cfd6`, mountains `ce1316097c816f1c` and
cave-dense `dd8b34e77fc8ee3d`. Matrix input pins instead use SHA-256 of sorted
compact ASCII JSON with a trailing newline. Traversal SHA-256 pins use decoded
UTF-8 with universal newline translation, including the final newline.

The matrix and traversal headers pin the decimal `ComputeTerrainParamsHash`
values checked by `FarBudgetWorldSpec`. Mountains uses `8802216637839332883`,
cave-dense uses `14769766832214642539` and default and edited share the
pre-edit identity `16529643185356425388`. The test also checks repeatability
and compares generated samples with a different seed.

The ordered edited recipe is stored in the matrix. Four overlapping radius-5 m
digs descend from y=16 to y=-8 at (8,8), cutting a pit about 10 m across.
Overlapping radius-8 m fills at x=48,56,64,72 and z=8, from y=8 to y=68,
form a ridge about 40 m long. These coordinates lie within the existing
surface-flight camera range. The script applies that exact recipe in order
at distinct positive ticks while observing the site for the full duration.
The headless test requires a changed chunk at each of the 28 actions and
checks the collision surface before and after, including the pit and ridge
centre signs. Both edited cells replay the script in fresh storage. The
settled cell measures its final 240 frames and keeps the preceding edits
in the settling statistics. Tick 1380 commits the edited snapshot and bakes
V1–V5 from its readback. The cave path finishes the tunnel with a measured
dig at tick 120 and commits and bakes at tick 180. The resulting encoded
tiles are hashed in memory. Native identity confirmation is tracked separately
in `tools/perf/qualification/native-identities.json`.
