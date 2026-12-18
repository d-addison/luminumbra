# Issue 131 · Pristine terrain pages and the 16 km ladder {#far-pristine-pages}

The [distant-world contract](distant-world.md) calls for coverage below the
initial 256 m terrain band when a camera or sightline enters a deep cave.
A V5 tile covering Y from −256 m to 256 m requires 2,048 candidate bricks.
With a 1,024-brick allowance, the synchronous compiler refuses that span.
`FarPristinePages` can build it in two calls, each visiting one 256 m page.
The first page stays private until the second is complete.

## Integration boundary

The five tiers already have sparse generation, Marching Cubes, both
[cave policies](@ref far-cave-measurement), wanted sets, tier pools, session
capture, edit baking and terrain/water draws. The [horizon stations](@ref far-horizon-discovered-stations)
and [drift route](@ref far-world-drift) also exist. Keep those paths and their
independent oracles. The new owner handles one pristine CPU tile and has no
client binding. It cannot certify an edited world or indicate GPU readiness.

1. Resolve a brick-aligned request with the desired vertical extensions.
   Use `WorldFarVolumeIdentity` with the chosen cave mode, numeric profile
   and water resolution. The water resolution participates in the field
   identity even though these pages contain terrain only.
2. Give `FarPristinePages` a shared `FarVolumeMemoryPool`. Call `Start` with
   the request, policies, page stride, page count cap and single-page work
   limits. The [page planner](far-volume-memory.md) checks the largest
   window before allocation. The limits cover candidate bricks, combined
   height and density calls, contiguous buffer bytes and cache entries.
3. Call `Pump` on the owner thread with the world and a page allowance.
   A zero allowance does nothing. Reuse consumes one visit and no samples.
   The per-call sample ceiling is the page allowance multiplied by the
   per-page sample limit. Every nonzero call checks the field identity and
   samples under the same world-generation lock. The owner never keeps the
   world pointer or sampling callbacks between calls.
4. Read `resident_request()` and `resident_page(i)` only for the last complete
   image. Pages run from low to high Y. A solid or air page with no triangles
   still covers its interval. Every mesh uses its own local origin.
   A successful publication invalidates previous borrows. `Cancel` releases
   only the replacement. Use `Reset` for eviction or a world change.

A deeper request can shift every page index. Exact key, field identity and
both vertical endpoints must match for reuse. Extending a clipped page
therefore rebuilds it. The same owner refuses a different tile or a shrinking
span until reset. Both images, their page handles, scratch and retained
buffers share the pool. A shared page keeps a single charge. If the pool
refuses an allocation or the world changes during a build, the old image
remains available. Check its identity and extent before use.

The declarations are in `src/luminumbra_common/world/FarPristinePages.h`.
The implementation shares the terrain adapter in
`src/luminumbra_common/world/FarVolumeWorld.cpp`. Build `far_pristine_field_test`
and select `^FarPristinePagesTest[.]` in CTest. The tests include a live-router
comparison on the shared face at Y = −320 m, clipped V4 growth, V5 empty and
mixed pages, cold rebuild equality, count limits, cancellation and refusal.
The test allowances are fixtures. Shipping budgets remain unchanged.

## Next steps for v0.3.4 {#far-pristine-next}

1. **Route depth requests.** Feed camera, anchor and sightline extents into
   `FarWorldCapturePlan` alongside the existing durable terrain and wet bounds.
   Carry the accepted union and span generation through session updates.
   Test descending, ascending, leaving and revisiting a tile. A depth change
   with unchanged XZ keys must still trigger work. Keep simulation activation
   independent of camera movement.
2. **Page frozen authority.** Adapt the same planner and completion rule to
   the committed and session observations used by workers. Capture the normal
   halo under one source serial. Include the epoch, edit generation, water and
   policy in reuse decisions. Exercise #132 tombstones, eviction and reload.
   Reject stale and incomplete inputs without substituting pristine pages.
3. **Hand off complete tiles.** After the RHI migration, connect page results
   to the existing queues and residency owner. Charge staging and serving to
   the same tier pool. Publish complete terrain and water together and retain
   the coarser fallback until then. Test refusal on the last page, normalized
   eviction order and exact shared normals on walls, ceilings and arches.
4. **Qualify the candidate.** Extend the [headless count matrix](@ref far-headless-counts)
   with per-tier distributions for page builds, reuse, samples, retained
   bricks and bytes. Run the 20 km drift route and the v2 stations on default,
   mountains, archipelago and cave_dense. Compare expected tile keys
   independently and inspect the interior, mouth, arch, edited ground and
   16,384 m horizon captures. Include mouths beyond the 4 km noise cutoff,
   where the selected filter can lose openings. Keep the 17,408 m plane,
   water, aerial and shadow checks. Native timing belongs to v0.8.0.

Keep implementation, native verification, merge and release separate in the
issue record. The CPU tests alone leave visual acceptance open.
