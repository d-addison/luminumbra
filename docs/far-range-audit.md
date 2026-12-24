# Audit: what limits views beyond 16 km {#far-range-audit}

Status: source audit for issue #95, December 23, 2026. It was made by reading the
source. Nothing here was built, captured or measured, and no range beyond 16 km
is implemented. The [distant world contract](distant-world.md) still sets 16 km.
Line numbers refer to the tree this audit was written against.

## What draws today

- The far-world Ladder is the default request. It has five tiers, V1 to V5, with
  4 m to 64 m sampling and outer radii of 1,024 m to 16,384 m
  (`src/luminumbra_common/world/FarTierTable.h`).
- When the Ladder cannot bind, the client draws Legacy heightfields to about
  3,000 m with a 3,200 m far plane (`FarLodSystem.h:108`,
  `FarHorizon.h:15`, `FarWorldSelection.h:44-50`; see
  [Known Limitations](known-limitations.md)).
- Native qualification of the 16 km Ladder itself is not complete.
  [The implementation status page](distant-world-implementation-status.md) is
  dated December 13 and predates the saved-world binding described in the
  v0.3.3-rc.1 notes; it needs a refresh before being used as a baseline.

## What breaks or stops at 16 km

| # | Limit | Evidence | What a longer view needs |
|---|---|---|---|
| 1 | The tier table is exactly five tiers; the outer radius is its last entry and is asserted to be 16,384 m | `FarTierTable.h:39,86` | Decide the new tiers, then change the table and assertion |
| 2 | Per-tier memory pools are constructed one by one, guarded by `static_assert(kFarTierCount == 5)`; admission has per-tier budgets and a horizon budget taken from the last tier | `FarVolumeTierMemory.cpp:25-31`, `FarWantedSet.h:156`, `FarWantedSet.cpp:405` | New pools and budgets, and a measured total |
| 3 | The far plane is outer radius plus 1,024 m, asserted to be 17,408 m | `FarHorizon.h:18-26` | Follows limit 1; frustum, capture and diagnostic expectations must follow too (`FarWorldDiagnostics.cpp:498`) |
| 4 | The fog shader hard-codes `16384.0` for the outer fade | `res/shaders/volumetric_lighting.frag:128-147` | Pass the radius from the tier table, then retune aerial perspective, which the contract ties to the outer radius |
| 5 | The overlay store accepts only tiers 1 to 5, and file names encode the tier | `FarAuthorityOverlay.cpp:124,498`, `FarAuthorityOverlay.h:105-109` | A format decision: whether older builds must refuse or ignore new tier files |
| 6 | Shadow cascades end at 250 m; far tiles neither cast nor receive them | `RenderPipeline.cpp:134-141`, [contract](distant-world.md) "Depth, fog, shadows, horizon" | A separate far shadow or occlusion method (for example a horizon map); longer cascades alone would spread the same texels over far more ground |
| 7 | World positions are 32-bit floats with no floating origin or camera-relative geometry. Spacing between adjacent floats is about 2 mm from 16 km, 4 mm from 32 km and 1.6 cm from 131 km from the world origin | [contract](distant-world.md) "Scope", `Camera.h:49`, `CoreComponents.h:16` | Camera-relative rendering first; simulation precision is a separate, hash-affecting question |
| 8 | The G-buffer position is RGB16F. The Ladder path rebuilds positions beyond 2,000 m from float depth; other consumers of the stored position need checking at longer range | `GBufferDraw.cpp:57,68`, `res/shaders/far_world_position.glsl:4,34` | Audit every reader of the position attachment |
| 9 | Cloud deck shading fades with a fixed 6,500 m distance constant | `res/shaders/skybox.frag:383-393` | Visual review of cloud, fog and water continuity at the new horizon |
| 10 | The far authority overlay is local to the world host; no network or server code sends it | no `FarAuthorityOverlay` or `FarWorld` use in `src/luminumbra_common/net` or `src/luminumbra_server` | A replication protocol and budget. It also needs a client that can join at all |
| 11 | Other backends: the reversed-Z, 32-bit float depth convention is implemented in the OpenGL path (the shadow pass switches clip depth). Diligent is not a shipping backend | `rhi/gl/FrameStages.cpp:41`, `rhi/gl/ShadowDraw.cpp:367`, [Known Limitations](known-limitations.md) | State and test the depth contract in the backend before #93 ships it |

The world itself does not end at 16 km: chunk identity covers about ±16,777 km
horizontally (`Chunk.h:71-74`). The 16 km figure is a view limit.

## Memory expectation (not measured)

Each tier keeps sample spacing over outer radius constant, so one more tier
(128 m sampling to about 32 km) should cost roughly as much as one existing outer
tier rather than four times as much. This is arithmetic from the table, not a
measurement, and it ignores terrain relief, caves, water and upload bandwidth.

## Proposed order of work

1. Finish qualifying 16 km and record per-tier CPU memory, GPU memory, build time
   and frame cost. Without that baseline no extension can be judged.
2. Decide the target radius, supported hardware tiers and whether distant caves
   are required beyond 16 km (owner decision, part of #72).
3. Remove duplicated constants: feed limit 4 from the tier table and make pool
   construction follow the tier count. No behaviour change.
4. Camera-relative rendering (limit 7) and the position-attachment audit (limit 8).
5. Add the next tier behind an off-by-default setting: table, budgets, far plane,
   overlay format (limits 1, 2, 3, 5). Capture mountaintop, cave and edited-world
   views.
6. Fog, cloud and water continuity at the new horizon (limits 4 and 9).
7. Far shadows and occlusion (limit 6).
8. Overlay replication, after remote clients can join (limit 10).
9. Depth and capture parity on other backends, with #93 (limit 11).

Acceptance for #95 also needs approved limits per tier, captures and resource
measurements. None of those exist yet.
