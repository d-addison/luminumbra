# Engine and game split {#engine-split}

This is the slice list for issue #79. The ownership rules are in
[Engine, modules, and game ownership](../engine-game-boundary.md).

`tools/ci/test_engine_game_boundary.py` measures the state. It counts every
include that goes from an engine file to a game file, per CMake target. There were
380 before this work. The common library now has none.

## Done

1. **Game policy leaves the engine sources.** The engine declares neutral functions
   and interfaces, and the game library defines them at link time:
   `world/SessionContent.h` (species content), `persistence/SessionAuthority.h`
   (plants and creature roster), `systems/RegionalFieldSource.h` (regional wind,
   weather and aether) and `ai/TickAdmission.h` (which owners run this tick).
   Replay capture of a game session is in `replay/SessionReplay.cpp`.
2. **Two libraries.** `luminumbra_engine` holds the engine objects.
   `luminumbra_common` adds the game sources and links the engine, so existing
   consumers do not change.
3. **Engine-only headless start.** `luminumbra_engine_headless` links only
   `luminumbra_engine` and starts terrain, wind, weather and physics from
   `src/luminumbra_engine_host/content`. Its species, plant and creature functions
   refuse such data instead of dropping it. A leaked game symbol fails its link.
4. **Direction checks.** The two engine targets have no baseline: a game include,
   source, link or content name fails. The baseline of the other targets can only
   shrink; a removed edge must also be removed from the file.
5. **Photography removed.** Photo mode, scoring, the gallery, the creature codex and
   the photo objectives are deleted, not moved to the game. A free camera stays: it
   hides the HUD, flies, and takes a plain screenshot (`player/FreeCamera.h`).

6. **Installed engine.** The SDK component `EngineHost` is a shared library that holds
   the engine. Its one public header is `include/luminumbra/engine/EngineHost.h`; the
   engine's own headers and dependencies stay private. `InstalledSdkEngine` builds the
   headless host from the installed package.
7. **Server engine part.** `luminumbra_server_engine` holds the server modes that
   start no game session: the wind, weather and aether benches and the TCP slot code.
   It links the engine only, and the check treats it like the engine library.
8. **Client engine part.** `luminumbra_client_engine` holds the renderer, audio, input
   and UI, and links the engine only. `luminumbra_client` adds the 17 files that present
   the game or read a game session.
9. **Renderer start without a game.** `luminumbra_engine_graphical` opens a window and
   draws plain terrain. It links the engine and `luminumbra_client_engine` only, and reads
   its own content, the shaders and two material files. `EngineOnlyGraphicalHost` runs it
   under Xvfb and compares the frame before and after the terrain arrives.

The renderer is not in the installed SDK yet. The graphical host in
`test/sdk/runtime_hosts` uses the installed runtime SDK only.

## Building without the game

`-DLUMINUMBRA_ENGINE_ONLY=ON` defines the engine targets only. It needs no game source,
test or content, and refuses the options that do (packages, tools, networking runtimes).
`tools/ci/test_engine_only_build.py` copies the tree without the game and configures it
(CTest `EngineOnlyConfigure`). With `--build` it also compiles the engine and runs the
headless host.

## Next

1. **Client loop.** `main_client.cpp` still drives the game session, creatures and
   farming directly, and the QA scenarios drive a game session because that is what they
   test. Both are compiled only into the composed client. They keep baseline rows until
   the files move to the game repository. The shared `ClientAppContext.h` no longer names
   the game: the game owns `HudGameState` and the context holds a pointer to it.
2. **Session runner.** The game supplies its server modes as a table (`ServerModes.h`), so
   the engine names none of them. `ServerWorldRunner` itself is still a concrete game
   class, and `ServerCliOptions` still holds the game's flags.

## Last

These wait for the lanes that are editing the same files.

1. Mass moves in client and player, `rendering/rhi`, persistence and replay.
2. Moving the game library and its content to the game repository.
3. The class renames of #1603 and #1604.
