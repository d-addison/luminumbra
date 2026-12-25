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
Lake, Mountains, Forest, Plains, Towering peaks, Caverns, Dense caverns or Smooth
mountains, plus any presets you saved). **Wildfire** is off unless you turn it on
here: with it on, lightning can set plants on fire, wind spreads the fire and rain
puts it out. Play is single-player:
the client has no way to host or join a game. **Planned:** multiplayer in the
client.

## Controls

The main default keyboard bindings:

| Keys | Action |
|---|---|
| W A S D | Move |
| Space / Left Ctrl | Jump / crouch |
| Left Shift | Sprint |
| R / T | Dig / fill terrain |
| F / L | Use what is in reach / its other use, such as putting a fire out |
| Q / E | Lean left / right |
| K G H J | Plant / water / fertilize / harvest |
| V | Cycle the species to plant |
| P | Free camera on or off |
| Enter | Save a screenshot while the free camera is on |
| Esc | Back or pause |
| F11 or Alt+Enter | Window / fullscreen |

The settings screen lists every action with its keyboard key, mouse button and
controller button, and rebinds each of them. A key or button another action already
holds is refused, and the screen names that action. Delete removes a mouse or
controller button.

The free camera detaches the view and hides the HUD. The world keeps running.

Settings include text scale, contrast, motion, language, colours for colour vision
deficiency, inverted look, and for each held action such as aim or sprint whether one
press keeps it on. Every choice applies at once and is saved.

## Saves and settings

Packaged builds keep worlds and settings in your user directories:

| What | Windows | Linux |
|---|---|---|
| Worlds | `%LOCALAPPDATA%\Luminumbra\worlds\saves` | `$XDG_DATA_HOME/luminumbra/worlds/saves` or `~/.local/share/luminumbra/worlds/saves` |
| Settings | `%APPDATA%\Luminumbra\settings.json` | `$XDG_CONFIG_HOME/luminumbra/settings.json` or `~/.config/luminumbra/settings.json` |

The client accepts `--save-root <absolute path>` to keep worlds elsewhere. A
source build keeps worlds under the runtime root by default.

`--packages <folder>` loads [script packages](scripting.md). To join a server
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
