release. It is pinned with `"required": false` and `"release": true`. The game starts
and plays without it, so ordinary builds, tests, CI and a developer's default install
do not carry or look for it: `acquire.py`, CMake and `tools/release/validate_package.py`
only ask for `"required": true` packs. Only a pack that a build or a world entry cannot
do without is `"required": true`.

A release package does carry it. `"release": true` marks a pack that shipped builds
include although the game can run without it, and the release workflow asks for it
explicitly in three places:

- `python3 -I -B tools/assets/acquire.py --release` installs the required packs and
  the release packs;
- `-DLUMINUMBRA_PACKAGE_RELEASE_PACKS=ON` makes the CMake package step verify every
  file of those packs and install them (it is `OFF` by default, so a build with
  `ENABLE_BINARY_RELEASES=ON` alone is unchanged);
- `python3 tools/release/validate_package.py --release <archive>` fails when any file
  of a release pack is missing from the package.

Recordings are refused in a package everywhere except inside the installed sounds pack
(`game-assets/sounds/<version>/`); `res/audio` and `assets/audio` stay forbidden.

# Game assets

The engine builds, runs its unit tests and starts its menu or headless server
without the game content packs. A world can be entered without them too: the engine
generates its own trees and supplies a small plant palette. The client refuses
damaged or unpinned content before creating or replacing a world.

From the repository or packaged game root, run:

```sh
python3 tools/assets/acquire.py
```

On Windows, use `py -3` instead of `python3`. Restart the client after setup.
This installs every pack that `config/game-asset-packs.json` marks
`"required": true`, each beneath its own `game-assets/` directory. Source releases
contain the manifest and acquisition tool, while art is versioned separately in
[luminumbra-game Releases](https://github.com/d-addison/luminumbra-game/releases).
Game code extraction into that repository is a subsequent change.

`config/game-asset-packs.json` pins each archive's URL, compressed and expanded
sizes, SHA-256 and every file. Each pin must also set `required` to `true` or
`false`; there is no default, and the pack's name has no meaning. Binary packages
contain every required pack. CMake refuses to configure a package when a required
file is missing or differs from its pin, and `tools/release/validate_package.py`
refuses a finished archive that lacks one. To add a pack, add its pin and its
[provenance record](#provenance). The workflows need no change. The cache contains only verified archives.
Downloads have byte limits, a transfer deadline and socket timeouts. Extraction
rejects links, traversal, duplicate or unexpected files and excess expanded data.
Installation verifies all staged files before renaming the complete version
directory into place.

For offline setup, copy the exact archive from another machine and run:

```sh
python3 tools/assets/acquire.py --pack foliage-profiles --offline --archive foliage-profiles-v1.0.0.tar.gz
```

An already verified installation or cached archive can be reused with `--offline`.
Use `--repair` to replace a corrupt installation; the previous directory is
preserved with a `.corrupt-` suffix. A failed transfer or extraction does not
replace installed content. These directories and the cache are excluded from Git.

## Provenance {#provenance}

Every pin records who made the content. `tools/assets/check_provenance.py` runs in CI
and refuses a pin without a complete record:

- our own work: `"provenance": {"origin": "own-work", "made_by": "..."}`;
- anything else: `"origin": "third-party"` with `author`, `license`, an HTTPS `source`
  and `owner_approval` holding `approved_by`, `date` and an HTTPS `record` of the
  decision.

A free licence is not an approval. The project owner decides what ships in the game.

## Plant profiles {#optional-foliage-profiles}

The engine supplies a synthetic annual, a perennial and a matching scatter
palette under `data/common/foliage/`. The required `foliage-profiles` pack
replaces the whole palette and species directory together. The client verifies
the version, member sizes and SHA-256 pins before use. An incomplete or modified
installation blocks world entry. Menu previews fall back to the engine data.

When the pack is absent, the client still runs with the engine data and logs a
warning at startup. Only the synthetic annual and perennial can be planted. A saved
world that contains other species loads without loss: each plant's genome, growth,
lifespan and species ID are stored in the save, so it keeps growing, seeding and
saving. It is drawn with the default plant look and the farming display calls it
"crop". Its name and look return when the pack is installed.

The v1.0.0 archive is published as the `foliage-profiles-v1.0.0` release of the
game repository and pinned in `config/game-asset-packs.json`. Install it with

```sh
python3 -I -B tools/assets/acquire.py --pack foliage-profiles
```

The game repository holds `content/foliage/scatter_set.json`, the six
original profiles in `content/foliage/species/`, the release manifest
`assets/foliage/runtime-manifest.json` and `tools/validators/foliage.py`.
The validator registers the scatter schema and species file pattern and
checks the captured bytes against the release manifest. Archive members
use the runtime prefix `data/common/foliage/` inside the install directory
that the pin names (`game-assets/foliage/1.0.0/` for v1.0.0).

To install a local archive without network access, for example while reviewing a
new pack version, pass `--offline --archive <path-to-archive>`. To rebuild the
archive from an engine checkout containing the pre-split history, run
`python3 -I -B tools/assets/stage_foliage.py <new handoff directory>`, then
install it offline to verify it against the pin.

## Sounds {#optional-sounds}

The optional `sounds` pack holds the recordings for the game's soundscape: 617 files in
the `clips/` folders, 81 source recordings in all, listed in `SOURCES.txt` of the
release. It is pinned with `"required": false`. The game starts and plays without it,
so the minimal and binary packages do not carry it, and CMake and
`tools/release/validate_package.py` do not look for it. Only a pack that a build or
a world entry cannot do without is `"required": true`.

The v1.0.0 archive is published as the `sounds-v1.0.0` release of the game repository
under CC0-1.0 and United States public domain terms. Its provenance record names the
owner's approval. Install it with

```sh
python3 -I -B tools/assets/acquire.py --pack sounds
```

The archive was written with `tar` on a folder, so it holds plain directory entries
next to the files. `acquire.py` accepts a directory entry only when it is a parent
folder of a pinned file, with no extra headers; every other entry is still refused.

## Tree materials

The engine generates its forest trees when the client starts
(`src/luminumbra_client/rendering/GeneratedTrees.cpp`). Three broadleaf shapes,
rounded, spreading and upright, come from fixed recipes, together with one bark
texture for trunks, one for branches and one leaf texture. No model, photograph or
other asset file is involved. Trees are decoration only: they never enter the
simulation or the world hash, and a site always shows the same tree.

`data/models/trees/tree_textures.json` binds the three parts to their textures. An
entry names a generated texture (`"generated": "leaf_spray"`) or gives `.ltex` files
for albedo, normal and surface. Albedo is sRGB, normal and surface maps are linear,
and leaf mips keep the coverage of the cutout. At startup the renderer checks each
mesh level against the full-detail tree from every atlas direction and bakes a
full-sphere atlas per shape for distant trees.

A kit can replace the generated trees; see
[Canopy qualification](@ref parts-canopy). The QA launcher uses the same content as the game. Generic
renderer unit tests may use explicit synthetic inputs.

Steam payloads and private recordings are not included in public packs; the public
recordings are in the optional [sounds pack](#optional-sounds).

For the standalone mesh compiler's scene, transform and primitive-selection
contract, see [Static mesh import](static-mesh-import.md).
Material filtering and inline cutout options are documented in
[Texture import](texture-import.md).
