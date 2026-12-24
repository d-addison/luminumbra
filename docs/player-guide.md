# Player Guide {#player-guide}

This guide describes what the current source does. Anything marked **Planned**
does not exist yet. Luminumbra is before 1.0, and a released package can be older
than the source: check the release notes for the version you run.

## Get and start the game

- Packaged builds, where a release publishes them, are on the repository's
  releases page. Read that release's notes and known issues first.
- From source, follow the repository `README.md`: build, fetch the game assets
  with `tools/assets/acquire.py`, then run `luminumbra_client_app`.
- The renderer uses OpenGL. AMD and Intel GPUs are **untested**.
- No full Windows qualification is run before 1.0, so expect rougher edges on
  Windows than the version number alone would suggest.

## Play

Choose **New World** in the main menu, name it and pick a world type (Hills,
Lake, Mountains or Forest, plus any presets you saved). Play is single-player:
the client has no way to host or join a game. **Planned:** multiplayer in the
client.

## Controls

Default keyboard bindings. The settings screen lists and rebinds them.

| Keys | Action |
|---|---|
| W A S D | Move |
| Space / Left Ctrl | Jump / crouch |
| Left Shift | Sprint |
| R / T | Dig / fill terrain |
| F G H J | Plant / water / fertilize / harvest |
| V | Cycle the species to plant |
| P | Free camera on or off |
| Enter | Save a screenshot while the free camera is on |
| Esc | Back or pause |
| F11 or Alt+Enter | Window / fullscreen |

Gamepads are supported and their buttons can be rebound.

The free camera detaches the view and hides the HUD. The world keeps running.

Settings include text scale, contrast and motion controls.

## Saves and settings

Packaged builds keep worlds and settings in your user directories:

| What | Windows | Linux |
|---|---|---|
| Worlds | `%LOCALAPPDATA%\Luminumbra\worlds\saves` | `$XDG_DATA_HOME/luminumbra/worlds/saves` or `~/.local/share/luminumbra/worlds/saves` |
| Settings | `%APPDATA%\Luminumbra\settings.json` | `$XDG_CONFIG_HOME/luminumbra/settings.json` or `~/.config/luminumbra/settings.json` |

The client accepts `--save-root <absolute path>` to keep worlds elsewhere. A
source build keeps worlds under the runtime root by default.

`--packages <folder>` loads [script packages](scripting.md#script-packages). To join a server
that has packages, start the client with the same ones.

The game autosaves periodically and saves when you leave through the menu. Back
up a world by copying its folder while the game is closed.

Worlds are not migrated between incompatible formats. A newer build can refuse a
world made by an older one, so keep the old build if you want to keep playing
that world. See [Known Limitations](known-limitations.md).

## Problems

Crash reports stay on your machine; nothing is uploaded and there is no
telemetry. [Support and crash reporting](support-and-crash-reporting.md) explains
where they are and what to remove before attaching one to an issue. Report
security problems privately as described in `SECURITY.md`.
