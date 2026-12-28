# Source files of the engine library and of the composed game library built on it.
# Paths are anchored to this file so the lists are safe to include from any
# CMakeLists.txt in the tree.

# Engine: no file here may reach a game-owned header, directly or through other
# headers. tools/ci/test_engine_game_boundary.py holds the ownership list and
# checks this with no exceptions.
set(COMMON_ENGINE_SOURCES
    # AI
    ${CMAKE_CURRENT_LIST_DIR}/ai/InstinctPlanner.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ai/InstinctSystem.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ai/InstinctLocomotionSystem.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ai/StimulusChannels.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ai/DistantPolicy.cpp

    # Prop containers (opt-in; zero instances do zero work)
    ${CMAKE_CURRENT_LIST_DIR}/containers/ContainerTypes.cpp
    ${CMAKE_CURRENT_LIST_DIR}/containers/ContainerOps.cpp
    ${CMAKE_CURRENT_LIST_DIR}/containers/ContainerPersistence.cpp
    ${CMAKE_CURRENT_LIST_DIR}/containers/ContainerReplication.cpp

    # Destruction
    ${CMAKE_CURRENT_LIST_DIR}/destruction/FractureSet.cpp
    ${CMAKE_CURRENT_LIST_DIR}/destruction/DebrisWorld.cpp
    ${CMAKE_CURRENT_LIST_DIR}/systems/DestructionSystem.cpp
    ${CMAKE_CURRENT_LIST_DIR}/persistence/DestructionPersistence.cpp

    # Game items

    # Fields
    ${CMAKE_CURRENT_LIST_DIR}/fields/ScalarFieldDiffusion.cpp
    ${CMAKE_CURRENT_LIST_DIR}/fields/EnergyFieldState.cpp
    ${CMAKE_CURRENT_LIST_DIR}/fields/FieldPageState.cpp
    ${CMAKE_CURRENT_LIST_DIR}/fields/FoliageFieldPages.cpp
    ${CMAKE_CURRENT_LIST_DIR}/fields/SimulatedTraceField.cpp
    ${CMAKE_CURRENT_LIST_DIR}/fields/TraceFieldReplication.cpp

    # Physical materials (one ID per surface)
    ${CMAKE_CURRENT_LIST_DIR}/materials/DecalStamps.cpp
    ${CMAKE_CURRENT_LIST_DIR}/materials/PhysicalMaterial.cpp

    # Animation
    ${CMAKE_CURRENT_LIST_DIR}/animation/ActionSet.cpp
    ${CMAKE_CURRENT_LIST_DIR}/animation/AnimationRuntime.cpp
    ${CMAKE_CURRENT_LIST_DIR}/animation/BodyPalette.cpp
    ${CMAKE_CURRENT_LIST_DIR}/animation/BodyRootPath.cpp
    ${CMAKE_CURRENT_LIST_DIR}/animation/MorphMesh.cpp
    ${CMAKE_CURRENT_LIST_DIR}/animation/RigCompanion.cpp
    ${CMAKE_CURRENT_LIST_DIR}/animation/BodyPose.cpp
    ${CMAKE_CURRENT_LIST_DIR}/animation/BodyConstraints.cpp

    # Core
    ${CMAKE_CURRENT_LIST_DIR}/authoring/PrefabAsset.cpp
    ${CMAKE_CURRENT_LIST_DIR}/authoring/VariationSet.cpp
    ${CMAKE_CURRENT_LIST_DIR}/mods/NativePluginLoader.cpp
    ${CMAKE_CURRENT_LIST_DIR}/mods/NativePluginLoader.h
    ${CMAKE_CURRENT_LIST_DIR}/../../include/luminumbra/abi/luminumbra_abi.h
    ${CMAKE_CURRENT_LIST_DIR}/core/CrashReport.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/EngineContracts.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/EngineVersion.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/EventBus.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/GraphicsCapabilitySettings.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/GraphicsPresetClassifier.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/InstalledPacks.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/JobSystem.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/IoExecutor.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/Log.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/PaletteTable.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/BoundedConsoleSink.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/ComponentRegistry.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/DeclaredComponent.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/SystemConfig.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/GraphicsPresets.cpp

    # Body state and intent ledger
    ${CMAKE_CURRENT_LIST_DIR}/body/BodyCodec.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/BodyContinuation.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/BodyOwners.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/IntentLedger.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/BodyProfile.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/ProfileEpoch.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/FeatureRegistry.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/BodySweep.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/BodyMotion.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/BodySoundEvents.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/BodyStep.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/BipedMotion.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/BodyResources.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/BodyPosture.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ai/BodyWish.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/BodyNavigation.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/TraversalAdmission.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/TraversalAction.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/BodyHands.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/BodyCustody.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/HeldMotion.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/GroundActions.cpp
    ${CMAKE_CURRENT_LIST_DIR}/animation/ActionPose.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/Buoyancy.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/FallRecovery.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/BodyAim.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/AimAssist.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/MeleeClock.cpp
    ${CMAKE_CURRENT_LIST_DIR}/body/RoleContacts.cpp

    # Read-only content overlays
    ${CMAKE_CURRENT_LIST_DIR}/vfs/ContentVfs.cpp

    # Mods
    ${CMAKE_CURRENT_LIST_DIR}/mods/ModManifest.cpp
    ${CMAKE_CURRENT_LIST_DIR}/mods/ModDependencySolver.cpp
    ${CMAKE_CURRENT_LIST_DIR}/mods/PackageIdentity.cpp
    ${CMAKE_CURRENT_LIST_DIR}/mods/ModArchive.cpp
    ${CMAKE_CURRENT_LIST_DIR}/mods/ModSignature.cpp
    ${CMAKE_CURRENT_LIST_DIR}/mods/PropMods.cpp

    # Net
    # delay-based lockstep transport (engine-generic; LoopbackTransport
    # for gates/tests, _WIN32-guarded TcpTransport for loopback+LAN).
    ${CMAKE_CURRENT_LIST_DIR}/net/LockstepResume.cpp
    ${CMAKE_CURRENT_LIST_DIR}/net/LockstepSession.cpp
    ${CMAKE_CURRENT_LIST_DIR}/net/ProtocolNegotiation.cpp
    #  authoritative-server state-replication wire protocol.
    ${CMAKE_CURRENT_LIST_DIR}/net/ComponentReplication.cpp
    ${CMAKE_CURRENT_LIST_DIR}/net/ReplicationProtocol.cpp
    ${CMAKE_CURRENT_LIST_DIR}/net/ReplicationAdmission.cpp
    ${CMAKE_CURRENT_LIST_DIR}/net/SessionJoinProtocol.cpp
    ${CMAKE_CURRENT_LIST_DIR}/net/SessionLink.cpp
    ${CMAKE_CURRENT_LIST_DIR}/net/SessionProof.cpp
    ${CMAKE_CURRENT_LIST_DIR}/net/SessionJoin.cpp
    ${CMAKE_CURRENT_LIST_DIR}/net/SessionWorldQuery.cpp
    ${CMAKE_CURRENT_LIST_DIR}/net/BodyCommands.cpp
    ${CMAKE_CURRENT_LIST_DIR}/net/BodyPrediction.cpp
    ${CMAKE_CURRENT_LIST_DIR}/replay/BodyTickRecord.cpp
    ${CMAKE_CURRENT_LIST_DIR}/replay/BodyTrace.cpp
    #  server/client replication endpoints over ILockstepTransport.
    ${CMAKE_CURRENT_LIST_DIR}/net/ReplicationEndpoint.cpp
    # Steamworks ISteamNetworkingSockets transport (body guarded by
    # LUMINUMBRA_ENABLE_STEAM; compiles to nothing when the SDK is not wired in).
    ${CMAKE_CURRENT_LIST_DIR}/net/NetSocketsTransport.cpp
    ${CMAKE_CURRENT_LIST_DIR}/net/SteamNetworkingTransport.cpp
    # standalone GameNetworkingSockets transport (body guarded by
    # LUMINUMBRA_ENABLE_GNS; compiles to nothing when GNS is not wired in).
    ${CMAKE_CURRENT_LIST_DIR}/net/GnsTransport.cpp

    # Network
    ${CMAKE_CURRENT_LIST_DIR}/network/NetworkLoopbackAuthority.cpp
    ${CMAKE_CURRENT_LIST_DIR}/network/NetworkStateHash.cpp

    # Persistence
    ${CMAKE_CURRENT_LIST_DIR}/persistence/PropState.cpp
    ${CMAKE_CURRENT_LIST_DIR}/props/Vignette.cpp
    ${CMAKE_CURRENT_LIST_DIR}/persistence/WorldPersistenceRoundtrip.cpp
    ${CMAKE_CURRENT_LIST_DIR}/persistence/SaveFormatRegistry.cpp
    ${CMAKE_CURRENT_LIST_DIR}/persistence/SaveTransaction.cpp
    ${CMAKE_CURRENT_LIST_DIR}/persistence/SimulationPendingState.cpp
    ${CMAKE_CURRENT_LIST_DIR}/persistence/TraceFieldPersistence.cpp
    ${CMAKE_CURRENT_LIST_DIR}/persistence/ExploredAreaPersistence.cpp
    ${CMAKE_CURRENT_LIST_DIR}/persistence/DiscoveredPlacesPersistence.cpp
    ${CMAKE_CURRENT_LIST_DIR}/persistence/ComponentMember.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/ExploredAreaRecord.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/DiscoveredPlaces.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/PlaceDiscovery.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/PlaceData.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/PlaceArranger.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/PlaceSettings.cpp
    ${CMAKE_CURRENT_LIST_DIR}/persistence/FarOverlaySave.cpp
    ${CMAKE_CURRENT_LIST_DIR}/persistence/WorldClockAuthorityAdapter.cpp
    ${CMAKE_CURRENT_LIST_DIR}/persistence/WorldSaveService.cpp
    ${CMAKE_CURRENT_LIST_DIR}/persistence/SavedWorldCatalog.cpp
    ${CMAKE_CURRENT_LIST_DIR}/persistence/AsyncSavedWorldCatalog.cpp

    # Replay (: LREC1 session replay stream; engine-generic)
    ${CMAKE_CURRENT_LIST_DIR}/replay/ReplayStream.cpp

    # Scripting
    ${CMAKE_CURRENT_LIST_DIR}/core/DeterministicScriptMath.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/DeterministicScriptMath.h
    ${CMAKE_CURRENT_LIST_DIR}/scripting/BoundedScript.cpp
    ${CMAKE_CURRENT_LIST_DIR}/scripting/BoundedScript.h
    ${CMAKE_CURRENT_LIST_DIR}/scripting/SimCommandBuffer.h
    ${CMAKE_CURRENT_LIST_DIR}/scripting/SimScriptHost.h
    ${CMAKE_CURRENT_LIST_DIR}/scripting/StagedComponents.cpp
    ${CMAKE_CURRENT_LIST_DIR}/scripting/StagedComponents.h
    ${CMAKE_CURRENT_LIST_DIR}/scripting/LuaApiManifest.cpp
    ${CMAKE_CURRENT_LIST_DIR}/scripting/LuaState.cpp

    # Simulation
    ${CMAKE_CURRENT_LIST_DIR}/simulation/SimulationEventBus.cpp
    ${CMAKE_CURRENT_LIST_DIR}/simulation/DeterministicUniformGrid.cpp
    ${CMAKE_CURRENT_LIST_DIR}/simulation/SimBudgetProfile.cpp

    # Shield

    # Systems
    ${CMAKE_CURRENT_LIST_DIR}/systems/PhysicsSystem.cpp
    ${CMAKE_CURRENT_LIST_DIR}/systems/PropIsland.cpp
    ${CMAKE_CURRENT_LIST_DIR}/systems/PropSolverCodec.cpp
    ${CMAKE_CURRENT_LIST_DIR}/systems/FarDensityJobs.cpp
    ${CMAKE_CURRENT_LIST_DIR}/systems/SHIELD_WorldSystem.cpp
    ${CMAKE_CURRENT_LIST_DIR}/systems/WaterSystem.cpp
    ${CMAKE_CURRENT_LIST_DIR}/systems/RegionalWater.cpp
    # deterministic wind grid (sim-authoritative; world_hash wind slot).
    ${CMAKE_CURRENT_LIST_DIR}/systems/WindFieldSystem.cpp
    # deterministic weather core (sim-authoritative; world_hash weather slot).
    ${CMAKE_CURRENT_LIST_DIR}/systems/WeatherSystem.cpp
    # deterministic Aether scalar field (sim-authoritative; world_hash aether slot).
    ${CMAKE_CURRENT_LIST_DIR}/systems/AetherFieldSystem.cpp
    # deterministic thermal+hydraulic erosion kernel (worldgen primitive).
    ${CMAKE_CURRENT_LIST_DIR}/world/HydraulicErosion.cpp

    # World
    ${CMAKE_CURRENT_LIST_DIR}/world/BiomeTable.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/LakeField.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/CultureTable.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/Ecotope.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/EcotopeGraph.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/EcotopeLuau.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/EcotopePlacement.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/EcotopePreview.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/MaterialRegistry.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/Chunk.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/FarLodStore.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/FarDensityQuantization.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/FarVolumeTile.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/FarVolumeMesher.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/FarVolume.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/FarVolumeWorld.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/FarVolumeRuntime.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/FarVolumeTierMemory.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/FarWantedSet.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/FarAuthorityOverlay.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/FarEditedBake.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/FarWorldAuthorityProducer.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/FarWorldCapturePlan.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/FarFrozenObservation.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/ActiveRegionLedger.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/GroundObjectStore.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/SimulationTerrain.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/WaterShare.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/WaterfallSites.cpp
    ${CMAKE_CURRENT_LIST_DIR}/replay/RegionScheduleTrace.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/WorldClock.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/AuthorityHashState.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/WorldMetadata.cpp
    #  semantic-knob -> generation_params response table + persisted layer.
    ${CMAKE_CURRENT_LIST_DIR}/world/KnobLayer.cpp
    #  constrained fixed-topology layer graph (compiles bit-exact to params).
    ${CMAKE_CURRENT_LIST_DIR}/world/LayerGraph.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/MarchingCubes.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/TerrainCollision.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/LandmarkSight.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/LandmarkStart.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/CaveRoute.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/CaveSurvey.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/CaveManifest.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/PhysicsOwnerState.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/RockField.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/PlantSites.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/PropKinds.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/PropSites.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/RockSites.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/SceneSolids.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/TreeTrunks.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/StructurePlacement.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/TerrainPresetLoader.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/StationDiscovery.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/WorldAnomalySweep.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/WorldStreamingState.cpp
)

# Game policy compiled into luminumbra_common on top of the engine.
set(COMMON_GAME_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/ai/CreatureBodyCodec.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ai/CreatureBodyMirror.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ai/CreatureFlight.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ai/CreatureWounds.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ai/CreaturePersistence.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ai/CreatureTierTransfer.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/ComposedPackage.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/CellCharge.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/ItemCatalogue.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/ItemDrop.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/HarvestItems.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/PlaceItems.cpp
    game/ItemContainers.cpp
    game/CookingTable.cpp
    game/MakingTable.cpp
    game/PackMaking.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/BodyItemProfile.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/BipedRoster.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/RaceBodies.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/SettledEye.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/BodyEffects.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/LiveCombat.cpp
    ${CMAKE_CURRENT_LIST_DIR}/persistence/SessionAuthority.cpp
    ${CMAKE_CURRENT_LIST_DIR}/replay/SessionReplay.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/RuntimeCheckpoint.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/LivingDanger.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/SessionActions.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/ThrownHits.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/ThrownItems.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/SessionRecord.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/SessionAction.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/SessionInput.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/SessionWorld.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/GameSession.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/GameSessionSweep.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/GameSessionOwners.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/GameSessionPhysics.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/GameSessionCombat.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/GameSessionPlay.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/GameSessionReturn.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/Hearths.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/HearthSites.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/GrownTrunks.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/WorldContainers.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/LooseProps.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/LoosePropsStep.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/BodyHealth.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/HunterAttacks.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/BodyNeeds.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/BodyPacks.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/ScriptModule.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/ScriptPackages.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/CreatureRegions.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/DrinkingPlaces.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/RegionPopulator.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/WildlifeGround.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/TraceWalkers.cpp
    ${CMAKE_CURRENT_LIST_DIR}/systems/WildTrees.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/PlayerAvatar.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/SessionSpecies.cpp
)

# Stands in for the game half of world/SessionContent.h and
# persistence/SessionAuthority.h in hosts that carry no game.
set(COMMON_ENGINE_ONLY_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/persistence/EngineOnlyAuthority.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/EngineOnlySession.cpp
)

# The numeric project version comes from VERSION, without build metadata.
set_property(SOURCE "${CMAKE_CURRENT_LIST_DIR}/net/ProtocolNegotiation.cpp"
    APPEND PROPERTY COMPILE_DEFINITIONS
    "LUMINUMBRA_NET_MAJOR=${PROJECT_VERSION_MAJOR}"
    "LUMINUMBRA_NET_MINOR=${PROJECT_VERSION_MINOR}"
    "LUMINUMBRA_NET_PATCH=${PROJECT_VERSION_PATCH}")

# Animation pose determinism is covered by the target-wide floating-point
# contract in the root build. Keeping the policy at target scope also prevents
# compiler-specific switches from leaking onto MSVC source invocations.
