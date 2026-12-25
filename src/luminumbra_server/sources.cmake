# Source manifest for the headless server executable.
# The server links luminumbra_common ONLY: no OpenGL, GLFW, miniaudio, imgui,
# or RmlUi anywhere under src/luminumbra_server/ (enforced by the
# ServerHeadlessHygiene ctest and the HeadlessServerTick validator mode).
# Modes and connection handling that need no game session.
set(SERVER_ENGINE_SOURCES
    "${CMAKE_CURRENT_LIST_DIR}/modes/AetherBench.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/modes/RuntimeTcpSlot.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/modes/ServerDiscovery.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/modes/ServerModes.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/modes/WeatherBench.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/modes/WindBench.cpp"
)

# A running world, hosted or joined. The server program and the client's own multiplayer
# worlds share it.
set(SESSION_WORLD_SOURCES
    "${CMAKE_CURRENT_LIST_DIR}/BalancedBodies.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/ServerWorldRunner.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/HostSecret.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/PrivateKeyFile.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/ServerWorldSession.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/GuestForecast.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/SessionGuest.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/SessionHost.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/TerrainEditRoster.cpp"
)

set(SERVER_APP_SOURCES
    "${CMAKE_CURRENT_LIST_DIR}/../startup/RuntimeEntry.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/main_server.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/modes/NetSession.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/modes/Gns.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/modes/Heavy.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/modes/Lockstep.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/modes/ModeHelpers.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/modes/MovingResidency.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/modes/NetRuntime.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/modes/NetSoak.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/modes/NetTcp.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/modes/Replay.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/modes/Replicate.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/modes/Server.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/modes/PopulatedContinuation.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/modes/SessionModes.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/modes/Smoke.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/modes/SmokeArtifact.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/modes/Steam.cpp"
)

# The implementation retains Jolt's ISA; only RuntimeEntry.cpp owns main.
set_source_files_properties("${CMAKE_CURRENT_LIST_DIR}/main_server.cpp" PROPERTIES
    COMPILE_DEFINITIONS "main=LuminumbraApplicationMain")
