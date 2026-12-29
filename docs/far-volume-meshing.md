# Bounded far-volume meshing

`MeshFarVolumeTile` in `src/luminumbra_common/world/FarVolumeMesher.h` and
`FarVolumeMesher.cpp` is the CPU production entry point for the first meshing
part of DW03. It consumes the sparse 5×5×5 bricks produced by
[bounded volume generation](far-volume-generation.md), reads all five accepted
spacings from `FarTierTable`, and is compiled into `luminumbra_common`.

This is a source kernel. The [distant-world contract](distant-world.md) still
requires terrain/cave authority integration, requested-span discovery, runtime
scheduling, arrival ownership, upload/draw integration, water, persistence and
measured budgets. The client retains its existing F1/F2 path and formats. This
addition does not qualify the 16,384 m horizon or any native performance target.
There is also a [representation integration blocker](far-volume-reconciliation.md)
with the separately developed volume foundation and its prepared asynchronous
consumer; the duplicate APIs require one reviewed composition before runtime use.

## Geometry and identity

Each resident brick owns its 4×4×4 cells. Cells use the existing production
Marching Cubes topology tables, corner/edge layout, negative-solid sign test,
solid-endpoint material and table-defined orientation. Material bytes
remain opaque, including 255; there is no legacy background-material lookup.
The existing tables' ambiguous-cell topology is unchanged. This kernel supplies
neither transition stitching nor a new topology guarantee for ambiguous fields.
The legacy cell-wide gradient winding override is deliberately omitted: it can
reverse one of two disconnected components in case 65 and its cavity complement.
An independent continuous trilinear oracle checks both components' directions.

Input bricks may arrive in any order. The mesher sorts them by `(z,x,y)` origin,
visits cells in `(z,y,x)` order, and keys vertices by the lower integer world
endpoint and axis of each lattice edge. Opposite classifications interpolate
in double precision, without the older mesher's small-density epsilon snap.
Exact-zero endpoints and subnormal finite densities therefore keep their sample
phase. Exactly collapsed triangles emit no vertices or indices.

Output stores the integer world origin and double positions in metres relative
to that origin. There is no conversion to float world coordinates or heightfield
ceiling. Optional geometric bounds come from the vertices actually referenced
by triangles. Empty geometry has no geometric bounds; request, sampled span,
content and work counts remain valid. This includes homogeneous air/solid and
mixed bricks whose zero-measure surface collapses to a point.

This arithmetic representation does not extend packed chunk addressing or the
accepted 32 km rendering qualification extent. A renderer must separately select
its coordinate conversion. Double local coordinates also have finite precision;
arbitrarily large vertical spans do not imply arbitrarily precise geometry.

## Compact ladder render meshes

The client converts the mesh to `FarTileVertex` after meshing. The 12-byte
record contains three unsigned 16-bit local coordinates, two signed normalised
bytes for an octahedral normal with Y as the pole, and the 32-bit material.
The vertex attributes and the fragment shader's three-word buffer reads use
the same layout. Each attribute starts on a 32-bit word: position is fetched as
four 16-bit values and the normal as the last two of four signed bytes, because
drivers layered on D3D12 otherwise convert the whole pool on the CPU for every
draw. The source mesh, live chunks, legacy F1/F2 meshes, simulation,
save data and authority hashes retain their existing representations.

For sample spacing S, X and Z use steps of S/256 and Y uses S/64. Rounding
the source double to the nearest step gives these maximum **per-axis**
errors in metres, before the camera transform.

| Tier | X or Z (S/512) | Y (S/128) |
|---|---:|---:|
| V1 | 1/128 | 1/32 |
| V2 | 1/64 | 1/16 |
| V3 | 1/32 | 1/8 |
| V4 | 1/16 | 1/4 |
| V5 | 1/8 | 1/2 |

An edge is exactly 32,768 horizontal steps. The vertical origin is a whole
brick and may differ between neighbours. Every origin shift adds an integer
number of steps, and half-step ties round toward the higher coordinate.
The mesher uses the same ordered density samples on either side. Spans
exceeding 65,535 vertical steps are refused. The draw and its CPU coverage
check use a common camera grid so the shader's float addition reconstructs
shared vertices bit-identically within each tier. This adds at most 1/1024 m
per horizontal axis and 1/256 m vertically. Tier transitions retain the
existing overlap and ownership rules.

Each wet cell references four sample points, sharing them with adjacent
cells. Terrain and water use `meshopt_optimizeVertexCache` on separate
triangle ranges to preserve winding and the terrain/water split. Temporary
storage is charged to the builder's pool. Each retained or uploaded mesh
costs 12 bytes per vertex and 4 bytes per index for its geometry buffers.
The five-tier fixture in `test/rendering/FarVolumeUpload_test.cpp` builds
one terrain plane and one fully wet sheet per tier. Sharing water corners
reduces both retained geometry and upload bytes from 8,862,780 to 5,929,080
for those five tiles at the same 12-byte stride.

## Authority and border normals

The caller supplies the immutable field identity and the same bounded, pure
density/material sampler used for generation. The identity must match the tile,
and every resident sample is compared against the sampler: density bits
(including signed zero) and material must match exactly. Duplicate coordinates
share a cache entry, so disagreements between resident bricks are also refused.
Metadata, aligned bounds, generation counts, crossing bricks and duplicate brick
origins are validated. The kernel cannot prove that an omitted brick should have
been present; the caller still owns generation provenance and field purity.

For each used edge endpoint, central differences sample one tier spacing in
both directions along each axis. These are same-authority halo samples, including
outside the tile/span. Endpoint gradients interpolate along the canonical edge
and are normalized; exact endpoint crossings use that endpoint's gradient.
Adjacent tiles therefore use the same coordinates and samples for both positions
and normals, including curved boundaries, without accumulating unrelated faces.
All unique resident and halo sample calls are cached and counted once.

Normals are render-only data and are not part of any hash or cross-host identity.
They are reproducible on one build (the tests compare bit patterns within a
process), and the normalization uses a correctly rounded square root, but
interpolation may still differ in the last bit between compilers or ISAs that
contract multiply-adds differently. Vertex positions and densities are exact.

A required halo coordinate outside signed 64-bit range refuses the operation.
A zero interpolated gradient also refuses it; substituting a local face normal
would not satisfy the shared-normal contract. These are concrete kernel limits,
not an adopted physical cave filter or new runtime world boundary.

## Budgets and refusal

The caller supplies maximum cells, sample evaluations, vertices and indices.
Zero-initialized limits authorize no work or output. The cell count is checked
before any sampler call and accounts for 64 cells plus the 125 resident-sample
validations per supplied brick. Sample limits bound unique callback calls and
sample-cache entries. Edge and gradient caches are bounded by emitted vertices
and their endpoints. Vertex output also respects the 32-bit index representation.
These explicit work/output counts are not measured runtime byte or frame caps.

The complete result accumulates privately and replaces the previous mesh only on
success. Invalid metadata, wrong authority, conflicting samples, non-finite
densities, exhausted budgets, failed/cancelled samplers, coordinate overflow,
zero gradients and allocation failures return typed errors. A sampler can return
`nullopt` to cancel or refuse; exceptions also refuse the operation. The kernel
cannot preempt a callback that blocks or prove it is pure after caching a value.

## Ladder mesh capacities {#far-ladder-mesh-capacities}

Saved sessions inherit the mesh limits in `FarWorldDevelopmentLimits` through
`FarWorldSessionLimits`. Tile generation caps work at 131,072 candidate and
16,384 surface bricks. The mesher allows 1,048,576 cells and 3,000,000 sample
evaluations and grows charged vertex and index buffers on demand. A
`VertexLimit` or `IndexLimit` error refuses the entire build. The queue checks
the same limits again when adding water, which can add four vertices and six
indices per wet cell across a 128 × 128 grid. A rejected tile cannot supply
current coverage. Neither stage splits a tile or publishes a partial mesh.

The table uses the largest **combined terrain and water** counts per tier
from the four headless budget worlds. The original limits of 300,000 vertices
and 1,000,000 indices remain the minimum. Each limit is the larger of that
minimum and `peak + floor(peak / 10)`, matching the count budget's 10% margin.

| Tier | Peak vertices | Peak indices | Vertex limit | Index limit | Maximum packed bytes |
| --- | ---: | ---: | ---: | ---: | ---: |
| V1 | 369,912 | 2,161,590 | 406,903 | 2,377,749 | 14,393,832 |
| V2 | 319,139 | 1,834,884 | 351,052 | 2,018,372 | 12,286,112 |
| V3 | 199,997 | 1,048,278 | 300,000 | 1,153,105 | 8,212,420 |
| V4 | 36,291 | 139,098 | 300,000 | 1,000,000 | 7,600,000 |
| V5 | 40,899 | 148,254 | 300,000 | 1,000,000 | 7,600,000 |

Each packed vertex costs 12 bytes and each index costs four. The largest
per-tile bound rises by 6,793,832 bytes and fits both the 16 MiB conversion
limit and the 16 MiB frame upload allowance. Conversion refuses excess bytes.
An upload that fits a fresh frame can wait for the next frame. A tile larger
than the full allowance is rejected. The backend also checks that buffer
sizes fit `GLsizeiptr` and the draw count fits a signed 32-bit integer.

The fixed GL pools remain 64 MiB for vertices and 32 MiB for indices, with
up to 4,096 paired allocations. The heaviest five-tile sample, mountains,
uses 11,420,640 vertex bytes and 21,174,888 index bytes before alignment.
Even one tile at the limit of each tier totals only 19,895,460 vertex bytes
and 30,196,904 index bytes. When either aligned range is unavailable, the
uploader tries exact-size per-tile buffers. Both routes charge logical
geometry bytes against the same CPU and GPU session budgets of 1,152, 768,
512, 448 and 512 MiB for V1 through V5. These budgets include overlapping
generations. The fixed pool backing is separate. Failed admission or upload
leaves the previous allocation intact.

`BudgetWorlds/FarMeshCapacity.ProductionLimitsPreserveDenseGeometry` in
`common_tests` creates isolated saved worlds from
`tools/perf/qualification/far-budgets.json`, replays their traversal edits
and builds tile (0, 0) in each tier at production limits. The reference run
allowed 524,288 vertices and 4,194,304 indices. The detector checks successful
upload bytes and submitted index counts against those complete meshes. The
headless driver exercises the per-tile fallback. This sample covers the
default, mountains, cave-dense and edited sites at seed 424242. The original
limits rejected V1 and V2 in all four worlds and V3 in mountains. This sample
does not establish a worst case for other tiles or a full moving window.

The separate F1/F2 path in `FarLodSystem` grows terrain and water vectors and
allocates exact-size GL buffers. It refuses unrepresentable sizes and counts.
The six-upload, 4 MiB frame budget defers oversized regions until age or
backlog pressure admits one alone. A 384 MiB residency limit evicts the
farthest regions first.

## Verification

`test/common/FarVolumeMesher_test.cpp` registers fifteen default-CTest cases.
Independent analytic fixtures cover walls and downward-facing ceilings at all
five spacings, negative origins, exact rectangular coverage and winding,
curved shared X/Z borders with exactly equal normals/materials, vertical borders,
crossings at deep and tall origins, independent cold builds and reordered bricks,
homogeneous and collapsed empty results, exact-zero and subnormal crossings,
unique-sample accounting, exact/insufficient budgets and transactional refusals.
Malformed metadata, resident disagreement, signed zero, failed/non-finite halo
samples, integer-limit halo overflow and zero-gradient controls are explicit.
Unequal disconnected components/cavities and mixed shared-face connectivity
across all axes and tiers cover the reproduced winding failure and adjacent cells.

```sh
cmake --build build/release --target far_volume_mesher_test --parallel 2
ctest --test-dir build/release -R '^FarVolumeMesher\.' --no-tests=error --output-on-failure
```

The owned Linux Release and ASan/UBSan runs each pass all fifteen mesher cases
and the ten generation cases. The production common-library translation unit
also compiles with warnings treated as errors. Strict Doxygen generation and
the generated-link check pass. These are CPU correctness results.
They do not exercise live cave filtering,
runtime scheduling, a GPU, transition ownership, water, or native acceptance.
The world-profile requirement remains p99 ≤16.67 ms with the separate 8.33 ms
reported target; no performance result is claimed by this kernel.
