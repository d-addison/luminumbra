# Modder Guide {#modder-guide}

**No shipped build loads mod packages yet.** There is no mods folder, no mod menu
and no stable mod API. This page separates what you can use today from what is
planned, so you do not build against something that is not there.

## Manifests and `lumpack`

The mod manifest format and its checker exist. A manifest names an `id`,
`version`, a tier (client cosmetic, simulation data, simulation script,
simulation native or client native), dependencies, incompatibilities and load
order; `src/luminumbra_common/mods/ModManifest.h` is the reference. The limits are
64 KiB per manifest, 128 relations and 1024 mods.

```sh
lumpack validate path/to/mod-a path/to/mod-b
```

It prints JSON with `valid`, `load_order` and `diagnostics`, and exits 0, 1 or 2.
Passing validation does **not** mean the game will load the mod.

## Data you can change in a source tree

These are inputs to your own build or local runs, not a supported mod interface,
and their formats can change in any release:

- world presets in `worlds/atlas/presets` (the server also takes `--preset-json`);
- the systems configuration (`--systems-config` on the server);
- content under `data/`, including interface documents and themes.

Clients and servers must agree on simulation configuration; see
[System configuration identity](development/system-config-identity.md). Keep
copies of worlds before loading them with changed data.

## Models and kits

See [Authoring recipes](authoring-recipes.md), [Parts library](parts-library.md),
[Prop kit contract](@ref prop-kit-contract) and
[Static mesh import](static-mesh-import.md).

## Scripting and native code

- [Scripting](scripting.md) documents the Lua evaluation seam. The game does not
  load script files from mods.
- The C ABI header `include/luminumbra/abi/luminumbra_abi.h` and the native plugin
  loader are opt-in building blocks; no engine path loads a plugin by default. A
  native plugin is ordinary code with your user's full rights, not sandboxed.

## Planned

Loading mod packages in the game, a supported script API, and compatibility
promises for mod surfaces. The [1.0 compatibility charter](v1-compatibility-charter.md)
describes intended rules for 1.0; they are not in force now.
