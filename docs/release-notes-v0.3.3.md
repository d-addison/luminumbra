# Luminumbra v0.3.3 release notes

This release follows v0.3.2 and collects
far-world, rendering, simulation, content and tooling work, including work planned
for later milestones that has already landed. It is too large to list change by
change. See the
[full comparison with v0.3.2](https://github.com/d-addison/luminumbra/compare/v0.3.2...v0.3.3)
for the complete list.

**Worlds saved by v0.3.2 or earlier cannot be opened. Create a new world; there is
no migration.** See [Compatibility](#v033-compatibility).

## Highlights {#v033-highlights}

- The distant-terrain Ladder now binds to saved worlds, and saving publishes
  terrain edits into the far tiers.
- A new scene-linear HDR path adds bloom and specular anti-aliasing, alongside
  fixes for night, dusk, sky, water and waterfall rendering.
- Caves now collide on floors, walls and roofs, including after edits.
- Kits gain destructible props, refractive glass, authored emission, new material
  finishes, compressed textures and level-of-detail chains.
- The client has a new default interface theme with text scale, contrast and
  motion controls.
- Periodic server autosaves are written off the simulation thread.

## Changes since v0.3.3-rc.1 {#v033-since-rc1}

- The engine now makes every forest tree itself, in three shapes, with bark and
  leaf textures of its own. The third-party small tree is gone from the game and
  its asset packs.
- Terrain and pooled far draws are culled against what is already visible, and
  distant ladder terrain casts shadows.
- Temporal effects track each moving object's previous pose and reject samples
  that were hidden in the last frame.
- Wind and rain play through smoothed ambient beds, and reverb is a diffuse tail
  instead of a delay.
- The SDK exports engine targets for hosts without game code. Modules can join
  the fixed-tick session schedule, and the console can run session commands.

## Rendering {#v033-rendering}

- Lighting writes scene-linear radiance, and the post pass is the single display
  transform. Bloom is a graphics setting. Settings saved under older graphics
  revisions keep it off until changed.
- Night moonlight is darker again, the night sky is lit, daytime sky tint on bare
  soil is limited, and warm dust no longer reads as white specks.
- Waterfall sheets, pools and spray follow live water, and river cascades are
  graded at waterfall sites.
- Storm lightning lights the scene. Water, particles and foliage write motion
  vectors. Distant trees use tiered impostors.
- Deferred decals and prop stamps are data driven.
- More of the renderer now goes through the rendering hardware interface. The
  Diligent backend remains an opt-in build pilot
  (`LUMINUMBRA_ENABLE_DILIGENT`, off by default); OpenGL is the shipping path.

## World and simulation {#v033-world}

- Layered terrain collision is shared by the player controller and physics.
  Cavities below the collision band described in the engine guide are not covered.
- Destructible props crack and break along authored fragments, and their state is
  saved and replicated. Props without fracture data are unaffected.
- Distant creatures advance in coarse deterministic steps, with controller state
  carried across unload and reload. Qualification of promotion and demotion is
  still open ([#137](https://github.com/d-addison/luminumbra/issues/137)).
- Plants are saved as indexed entities. Biome ground cover follows groundwater,
  and biomes gain their own climate and soundscape settings.
- The bundled foliage palette is now a synthetic annual and perennial; other
  foliage profiles are supplied by the game or an optional pack.
- Atlas world generation has bounded relief under a new sampling revision, and
  cave noise is identical between GCC and Clang builds.

## Persistence and saves {#v033-persistence}

- The simulation tick is restored on reload for worlds with active regions off,
  so wind, weather and aether continue where they stopped.
- Fresh water settling is bounded for worlds with perpetual river springs.
- A failed save at server shutdown now exits nonzero.
- Windows save folders on ReFS volumes, including Dev Drive, are refused because
  they cannot provide the required save journal guarantees. Use an NTFS volume.

## Audio {#v033-audio}

- Positional sources are occluded and muffled by world geometry, and reverb
  follows an estimate of the surrounding space.

## Tools and SDK {#v033-tools}

- The installed SDK can host headless game sessions and register simulation
  services from a relocated install, without game code.
- The client has a developer console, including an active-region panel, and a kit
  browser with live previews and captures.
- The asset processor produces level-of-detail chains and KTX2 textures. BC7,
  BC5, BC4 and BC6H are the default, with Basis Universal selectable per kit.
- Blender authoring is pinned to 5.2.5 LTS.
- CI compares the public API and native ABI for compatibility breaks.
- Some modules have landed with tests but are not yet connected to the client:
  the HRTF spatializer, voice mix policy, audio device recovery, clustered light
  assignment, tiered raster reflections, the local-light shadow budget, lighting
  capability tiers and the localization catalog. Do not expect them in this
  release.

## Windows, build and CI {#v033-build}

- Water initialization and waterfall lip ordering no longer depend on the C++
  standard library, so MSVC and GCC builds select the same results.
- Save rollback on Windows now cleans up when another process is reading an
  untouched plant file.
- Region enumeration during far-world authority reads avoids many redundant file
  opens on Windows.
- GameInput gamepad support is an opt-in Windows build option.
- CI can install dependencies from cached package lists and staged pinned sources,
  and required checks run in merge queues.
- An unknown `--scenario` name is refused at startup.

## Compatibility {#v033-compatibility}

- **Saves:** every world needs `terrainGenerationRevision` 1 and
  `authorityRulesRevision` 25. v0.3.2 wrote neither value, so its worlds are
  refused without being modified.
- **Multiplayer and replays:** the authority rules revision is 25 with active
  regions and 20 without (v0.3.2 used 14). Use matching builds on every peer and
  record new replays.
- **Settings:** the settings schema is now version 2. Existing settings move to
  the new theme.
- **Terrain presets:** new presets use `schema_rev` 9.
- **Content authors:** older rig manifests are refused; rig manifest v2 is
  required. Static kit admission is stricter, including class-based finishes, so
  re-run the kit checks on existing content.

See the [engine guide](engine-guide.md) for the format contracts.

## Release provenance {#v033-provenance}

- Every release asset has a build provenance attestation from the tag's Release
  workflow. The source archive and both platform packages carry SPDX SBOMs and
  SHA256SUMS.

## Known issues {#v033-known-issues}

- The full Windows release run was not performed for this release; it returns with
  v1.0.0. The Windows package has not been through the full Windows tests or
  picture checks.
- Generated bushes look blocky, and rivers can show dark streaks, torn banks and
  pale water at dusk
  ([#2960](https://github.com/d-addison/luminumbra/issues/2960),
  [#2959](https://github.com/d-addison/luminumbra/issues/2959)).
- No animals appear in normal play; the creature mesh is missing from the packages
  ([#2941](https://github.com/d-addison/luminumbra/issues/2941)).
- Six plant models are missing from the packages
  ([#2942](https://github.com/d-addison/luminumbra/issues/2942)).
- Native qualification of the far world, including horizon coverage and distant
  caves, is not complete
  ([#131](https://github.com/d-addison/luminumbra/issues/131),
  [#2227](https://github.com/d-addison/luminumbra/issues/2227)). The renderer
  falls back to Legacy distant terrain when it cannot admit a Ladder target.
- Night sky: a hard dark horizon band, no moon disc, faint stars and blocky aurora
  have been reported ([#2640](https://github.com/d-addison/luminumbra/issues/2640)).
- Canopy shadows can look orange-brown and blotchy, with a harsh wedge at dusk in
  fog ([#873](https://github.com/d-addison/luminumbra/issues/873)). Purple shadows
  and white ground patches are still under investigation
  ([#66](https://github.com/d-addison/luminumbra/issues/66),
  [#65](https://github.com/d-addison/luminumbra/issues/65)).
- An intermittent server-load crash seen in earlier builds has no confirmed cause
  ([#69](https://github.com/d-addison/luminumbra/issues/69)).
- Work on recovery durability and regional admission contracts remains open
  ([#508](https://github.com/d-addison/luminumbra/issues/508)).

Other open follow-ups are tracked on the
[v0.4.0 milestone](https://github.com/d-addison/luminumbra/milestone/3).
