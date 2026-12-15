# Canonical far-volume discovery and authority

The source now has one volume request, sample, tile and mesh model.
`world/FarVolume.h` includes the generation and meshing contracts instead of
redeclaring incompatible types. `CompileFarVolume` resolves coverage intent,
generates the sparse tile and meshes it using one copied authority. This is a
bounded synchronous source integration. It does not connect the five tiers to
the client runtime, queue, renderer or persistence.

The reference foundation is `70b899e7b2ed60407a9d42da2089e99192d95b54`; the separate
R0 queue/lifetime reference is `6a13b70e95f0c4a152f09e5df3422931c10dccfa`.
The canonical generator/mesher base is
`09ece871589dfa7666c830fa91a4dd6d62bcc92e`. These identities are separate from
this integration's eventual commit and test executable identities.

## Entry points and preserved contracts

| Boundary | Result and obligation |
|---|---|
| `FarVolumeCoverageIntent` | Integer tier/tile key plus optional unaligned float coverage extension. This is unresolved coverage intent, not a second tile request type. |
| `ResolveFarVolumeCoverage` | Samples the original 129×129 height lattice, retains 256 m below the lowest height, unions the whole optional extension, and resolves an integer brick-aligned interval. An exact top brick plane includes the next air boundary. |
| `FarVolumeAuthority` | One copy holds height and density/material callbacks, numeric/cave choices and caller-owned field identity throughout discovery, generation and the normal halo. Callbacks and their observed data must remain bounded, pure and immutable. |
| `CompileFarVolume` | Produces one canonical tile and local-double mesh, actual geometry bounds, work counts and optional legacy integrity view. Any phase refusal leaves the previous output unchanged. |
| `CompilePristineFarVolume` | Holds one world-generation sampling scope across the synchronous operation and forwards the original terrain height, pristine density and material classification. Callers keep the world alive and must not already hold the nonrecursive scope. |
| `FarVolumeAuthorityLimits` | Required limits on actual height and density callback calls. A 131×131 horizontal height cache covers discovery and one-sample normal halos. Generation's repeated border calls and mesher cache misses count against the density limit. These are work limits, not adopted runtime memory budgets. |

The accepted spacings remain 4/8/16/32/64 m, brick edges 16/32/64/128/256 m,
tile edges 512/1,024/2,048/4,096/8,192 m and outer radii
1,024/2,048/4,096/8,192/16,384 m. The canonical kernels retain signed 64-bit
world origins, explicit aligned spans, finite float samples and double local
vertices. The pristine float-world facade retains the original exact-coordinate
and surface/span guards; it does not expand the qualified rendering domain.

## Coarse cave field review {#far-cave-measurement}

**Keep `BandLimited` (code 0).** Both modes use the live router at 4 and 8 m
and the same eight-midpoint noise filter at 16 m. Above 16 m, `BandLimited`
keeps the analytic openings and drops noise. `BoxFiltered` continues to
sample noise at eight points per density evaluation. The two V3 rows agree,
as expected.

| Tier | Mode | Silhouette | Open columns | Mouth centres | False openings | Interior air | Phase flips |
|---|---|---:|---:|---:|---:|---:|---:|
| V3 | BandLimited | 99.89% | 211/253 | 9/12 | 5 | 377,679 | 20,068 |
| V3 | BoxFiltered | 99.89% | 211/253 | 9/12 | 5 | 377,679 | 20,068 |
| V4 | BandLimited | 99.69% | 98/253 | 4/12 | 146 | 1 | 304 |
| V4 | BoxFiltered | 85.72% | 164/253 | 6/12 | 9,340 | 288,766 | 64,154 |
| V5 | BandLimited | 97.29% | 24/253 | 0/12 | 1,279 | 0 | 1,610 |
| V5 | BoxFiltered | 11.74% | 213/253 | 10/12 | 57,669 | 278,235 | 192,064 |

The V2 reference supplies 65,417 surface tops, 65,283 blocked columns,
392,206 interior air samples and 629,828 phase probes.

| Tier | Mode | Generation samples | Mesh samples | Mixed bricks | Triangles |
|---|---|---:|---:|---:|---:|
| V3 | BandLimited | 384,000 | 155,262 | 2,048 | 107,186 |
| V3 | BoxFiltered | 384,000 | 155,262 | 2,048 | 107,186 |
| V4 | BandLimited | 256,000 | 103,738 | 1,077 | 36,490 |
| V4 | BoxFiltered | 256,000 | 159,468 | 2,048 | 119,502 |
| V5 | BandLimited | 256,000 | 106,161 | 1,101 | 33,244 |
| V5 | BoxFiltered | 256,000 | 164,065 | 2,048 | 126,554 |

`BoxFiltered` retains more interior air and more mouth centres. Its V5
opening rate for blocked columns (88.34%) exceeds its retention of real
openings (84.19%). At V4 it produces 9,340 false openings for a gain of
66 retained columns over `BandLimited`. `BandLimited` preserves the surface profile
with far fewer phase flips and less than a third of the triangles at both
outer tiers. The cost is substantial loss of interior air and, at V5, every
tested mouth centre. Keeping analytic features in the field does not ensure
a coarse lattice captures them. The decision leaves distant-mouth and
interior sightline acceptance open. No far content identity or revision changes.

### Comparison

The headless tool loads the shipping `worlds/atlas/presets/cave_dense.json`
(schema 9, sampling revision 3, loader hash `6a26ccf02310a876` including dependencies)
with seed 1337. Every score uses the same four V2 footprints, X in
`[−8192, −6144)` and Z in `[8192, 10240)` metres. The live router supplies the
reference signs on the 8 m lattice from Y = −64 through 128 m. The tool
samples the two production coarse fields at their own lattice nodes and
uses integer trilinear weights on signed16 densities to reconstruct signs
at the V2 points. Zero is air.

- **Silhouette** counts columns whose highest solid sample is within one
  V2 step of the reference top. A missing top fails where V2 has one.
- **Openings** count reference columns open to the sky from the first
  lattice point at least 8 m below the uncarved surface. The coarse column
  must be open from that same point. **Mouths** apply the same test only at
  the nearest V2 column to each surface break centre, giving small openings
  the same weight as large ones. **False openings** count newly open columns
  among those blocked in V2.
- **Interior air** counts the V2 air samples at least 32 m
  underground that stay air. This count cannot establish connectivity.
- **Phase flips** count sign disagreements at fixed V2 points at least
  8 m underground after moving the coarse lattice half a step in X. This
  tests sensitivity to sampling phase without moving the query point.

Work counts cover one full horizontal tile at each tier with the same
minimum X and Z. The explicit brick-aligned Y spans are `[−64, 128]`,
`[−128, 128]` and `[−256, 256]` m respectively. Compare work **within a tier**.
`BuildFarVolumeTile` counts repeated borders and retains mixed bricks.
`MeshFarVolumeTile` counts its own sampler calls including the normal halo
and emits indexed triangles. The fixture also counts unique density samples
across both passes. The tool uses a constant material for this geometry test.
Reference and phase probes are excluded from build counts.

### Reproduction

Build `luminumbra_far_cave_measurement` with testing enabled. Run the tool
with an optional output file to inspect the JSON. Each fraction is stored
as `[hits, total]`. Running `ctest -R '^FarCaveRegression\.' --output-on-failure`
in the build directory also runs `FarCaveMeasurement.CaveDense` to regenerate
the report. All counts, denominators and input identities must match
`test/fixtures/far_volume/cave-dense.json` exactly. Review any difference
before replacing the fixture.

## Explicit numeric profiles and integrity

`RawFloat` leaves finite density bits unchanged. `LegacySigned16` applies the
existing `QuantizeFarLodSdf` then `DequantizeFarLodSdf` to every generation and
halo sample. Its 256-units/m scale, saturation, invalid sentinel and preservation
of nonzero signs are unchanged. Those two functions have moved mechanically
from `FarLodStore.cpp` into `FarDensityQuantization.cpp`; the store header includes
the declarations, and existing store readers retain the same API and encoding.

`FarVolumeLegacyChecksum` validates the canonical retained bricks, exact encoded
density, aligned coordinates and shared sample identity, then constructs the
original signed-XYZ, little-endian sparse integrity stream. It does not reorder
the canonical tile, hash object padding or introduce a persistence format.
A homogeneous air tile and homogeneous solid tile can have the same old sparse
checksum because neither contains retained bricks; canonical content metadata
keeps those results distinct. The checksum is not a complete authority hash.

FSD2 readers remain supported and unchanged; no FSV1 writer or durable authority
overlay/tombstone implementation is added here. The field token must incorporate
the caller's complete seed/parameter/authority and cave/numeric policy identity.
A token alone cannot prove that a saved world has no edits or is pristine.

## Independent reference and focused verification

The fixture exporter in `test/fixtures/far_volume/` separately compiles the pinned
foundation's original discovery, generation, sparse validator and checksum code.
It omits only the unrelated live-world wrapper/include and links the original
quantization function bodies with a declaration-only store shim. The generated
JSON records original source hashes, compiler and actual reference executable
hash. No canonical generation or checksum code supplies its expected results.

Ten cases span all five tiers, both cave labels, negative tile origins,
nonconstant surface heights, deep and tall coverage extensions, saturation,
near-zero density and varying opaque materials. The canonical facade is compared
against every encoded density/material lattice sample through independent dense
lattice CRCs, height CRCs, resolved spans, retained brick counts and the original
tile CRC. These analytic callbacks exercise transport of the cave choice; they
do not qualify the actual noise-cave policy or a native view.

To reproduce the reference, make the pinned Git objects and the existing GLM,
EnTT and nlohmann-json dependency sources available, then run:

```sh
python3 test/fixtures/far_volume/generate_foundation.py \
  --repo . --dependencies /path/to/dependency-sources \
  --build /path/to/new-reference-build \
  --output /path/to/reference.json
```

The build directory must be new. The script performs no fetch, checkout or
runtime launch. Ordinary regression tests read the committed compact JSON and
do not rebuild historical code.

Focused checks also cover both numeric profiles, every valid legacy encoded
value, invalid coordinates/spans, callback exceptions, nonfinite density,
work/candidate/geometry refusals, missing and changed halo authority, valid empty
results, malformed sparse streams and the original box-filter tap order.
The existing generation and meshing suites retain their independent border,
cold-rebuild, winding/complement, material, gradient and bounds checks.
The facade test includes all three public volume headers together. Production
source-list verification compiles the facade, world adapter, world system,
quantization codec, existing store and existing marching-cubes translation units.

### Lane A regression ports on devel

The regression-only port is based on devel `f15dcde7beca9c5fe931ec2b83e0702e1a9899f0`.
It retains selected independent controls from Lane A #176 at
`9b04e1a6c9f575ab02cca62f829454d5553b93f7`, without importing its tile model,
shared-lattice generator or mesher. References below are to that exact source's
`test/common/FarVolume_test.cpp`, not line numbers in the canonical suites.

| Canonical suite | Ported control | Lane A source line |
|---|---|---:|
| `FarPristineField` | V1/V2 density-bit equality with the existing live router at shared coordinates, for both cave modes | 327 |
| `FarPristineField` | Mouth beyond 8 km: positive coarse air in both V4/V5 modes, negative analytic/cutoff solid below, and the historical composition's negative-sign control with noise suppressed | 350 |
| `FarPristineField` | Disabled caves return terrain subtraction at all five spacings; invalid spacing, mode and coordinates refuse | 535 |
| `FarVolumeFacade` | Analytical eight-midpoint transfer over spacings, frequencies and phases, including residual full-amplitude aliasing | 436 |
| `FarVolumeMesher` | Analytical torus/ground arch with walls, upper faces and undersides, using canonical raw samples and reconstructed world positions | 406 |

The filter expectation is derived from `cos(pi * cycles / 2)`, rather than
another invocation of the filter. It cancels one cycle per spacing but retains
two cycles per spacing. The torus also checks face orientation against its
independent continuous analytic gradient above ground. The opening control
preserves the deliberate coarse signed-CSG difference from historical live
composition; it does not change the live router or guarantee visibility between
lattice positions. BoxFiltered can retain noise cavities below the mouth, so
the below-opening solid control isolates the BandLimited cutoff field.

The new live-field source is registered as `far_pristine_field_test`, linked to
the canonical common library, configured as a first-party target and included
in the shared GoogleTest/CTest discovery roster. The filter and torus controls
remain in the existing facade and mesher targets. This port adds no timing
assertions, runtime selection, production edits or regenerated hash expectations.
No build or test execution is claimed for this regression port.

Historical measurements remain archived at Lane A #176 source
`9b04e1a6c9f575ab02cca62f829454d5553b93f7:docs/far-volume-foundation.md`, in
"Recorded Linux comparison" and "Qualification and reproduction". That source
reports cold-world full-tile timings and 512 phase-pair observations; those
measurements belong to Lane A's generator and mesher. Its measurement tests
(`CavernsAlternativesHaveMeasuredPhaseAndCostControls`, line 471, and
`CavernsPristineTilesRecordAlternativeCostAndSize`, line 554) are not ported to
routine CI. Neither those timings nor their geometry counts qualify Lane B.

The original convergence slice passed 38 focused Linux Release cases and the
same 38 cases under ASan/UBSan. A fresh linked `common_tests` build also passed all 20 existing
`FarLodStoreTest` cases, including malformed FSD2 streams, LMR1 round trips,
interrupted rewrites and retained authoritative edits. Formatting, public-tree
hygiene and strict Doxygen/generated-link checks passed. These CPU receipts are
separate from the foundation reference and all native terrain captures.

## Integration still required

On this port's devel base `f15dcde7`, the FW queue/renderer chain is not present.
The prepared R0 reference above uses the old request and result fields; it is a
historical source, not a second canonical consumer to restore. The separate FW
head `950609d3` already supplies a canonical immutable-authority queue and an
adapter preserving relative positions, shared indices, materials and halo
normals. That later branch does not establish landed integration or qualification
on this devel base. World-to-renderer composition controls belong to the separate
FW-based regression slice. Any live-world producer must respect the synchronous
helper's nonrecursive sampling scope and complete authority/lifetime ownership.

Runtime allocation accounting must cover actual float brick/double vertex sizes,
height and density caches, canonical edges, halo work, output capacity and
simultaneous converted geometry. The prior R0 fixture ceilings are not evidence
that this representation meets them and are not adopted production budgets.
The old flat-normal renderer adapter cannot overwrite the canonical
halo normals while claiming shared curved-normal acceptance.

Discovery still scans the complete surface-plus-extension interval. Deep sparse
cave traversal can therefore exceed the caller's work limits and refuse; paged
vertical discovery, scheduling, arrival fallback, authority edits, water,
residency and upload budgets remain unfinished. Both accepted world profiles
still require p99 ≤16.67 ms, with 8.33 ms reported as the separate target. These
CPU checks supply no Windows, GPU, visual approval or performance acceptance.
