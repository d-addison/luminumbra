# This file lists all source files for the 'luminumbra_client' targets.
# Paths are anchored to this file so the list is safe to include from any
# CMakeLists.txt in the tree.

# The client and standalone tests share the same GL-free implementation.
if(NOT TARGET luminumbra_look_model)
    add_library(luminumbra_look_model OBJECT
        ${CMAKE_CURRENT_LIST_DIR}/rendering/LookFollower.cpp
        ${CMAKE_CURRENT_LIST_DIR}/rendering/LookModel.cpp)
    target_include_directories(luminumbra_look_model PUBLIC ${CMAKE_CURRENT_LIST_DIR}/..)
    target_link_libraries(luminumbra_look_model PUBLIC nlohmann_json::nlohmann_json)
    luminumbra_configure_first_party_target(luminumbra_look_model)
endif()

if(NOT TARGET luminumbra_cloth)
    add_library(luminumbra_cloth OBJECT
        ${CMAKE_CURRENT_LIST_DIR}/rendering/cloth/ClothAsset.cpp
        ${CMAKE_CURRENT_LIST_DIR}/rendering/cloth/ClothSolver.cpp
        ${CMAKE_CURRENT_LIST_DIR}/rendering/cloth/ClothPresentation.cpp)
    target_include_directories(luminumbra_cloth PUBLIC ${CMAKE_CURRENT_LIST_DIR}/..)
    target_link_libraries(luminumbra_cloth PUBLIC glm::glm
        PRIVATE nlohmann_json::nlohmann_json luminumbra_profiler luminumbra_engine)
    luminumbra_configure_first_party_target(luminumbra_cloth)
    luminumbra_pin_fp_determinism(luminumbra_cloth)
endif()

if(NOT TARGET luminumbra_hybrid_rt_gi)
    add_library(luminumbra_hybrid_rt_gi OBJECT ${CMAKE_CURRENT_LIST_DIR}/rendering/HybridRtGi.cpp)
    target_include_directories(luminumbra_hybrid_rt_gi PUBLIC ${CMAKE_CURRENT_LIST_DIR})
    target_link_libraries(luminumbra_hybrid_rt_gi PUBLIC glm::glm nlohmann_json::nlohmann_json)
    luminumbra_configure_first_party_target(luminumbra_hybrid_rt_gi)
    luminumbra_pin_fp_determinism(luminumbra_hybrid_rt_gi)
endif()

# Shared by the audio object library and the complete legacy source manifest.
set(CLIENT_AUDIO_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/audio/AcousticGrid.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/AcousticMaterialTable.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/AcousticOcclusion.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/AcousticPaths.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/AcousticSpatializer.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/AcousticTerrain.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/AudioDeviceRecovery.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/AudioManagerFactory.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/AudioOutput.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/AudioSpatialCluster.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/MiniaudioManager.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/MiniaudioOutputDevice.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/SoundClips.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/SoundEvents.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/SoundFileDecoder.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/SoundMixer.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/SpeechClock.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/SpeechPlayback.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/SpeechSound.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/SteamAudioBackend.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/ThunderPropagation.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/VoiceMaskFilter.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/VoicePackStore.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/VoicePerformance.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/VoiceTakeChooser.cpp
)

# Rendering, audio, input and UI that need no game code. The boundary check refuses
# a game include here; such a file belongs in CLIENT_GAME_SOURCES.
set(CLIENT_ENGINE_SOURCES
    # App (pre-main() helpers + frame-loop regions peeled out of main_client.cpp)
    ${CMAKE_CURRENT_LIST_DIR}/app/FrameAttribution.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/BackendRestart.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/CaveContent.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/CaveDressing.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/CaveLive.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/BackgroundWorldScanState.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/CrashHandler.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/HangWatchdog.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/AuthoringTools.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/WeatherPreview.h
    ${CMAKE_CURRENT_LIST_DIR}/app/PlaceMotes.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/HeldDraws.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/PlaceNotice.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/BodyKit.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/BodyTuning.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/WorldContentKit.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/WorldKits.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/KitBrowser.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/KitBrowserPanel.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/EcotopePreviewPanel.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/ClusterLod.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/ClusterProxy.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/static_scene/StaticScene.cpp
    ${CMAKE_CURRENT_LIST_DIR}/../luminumbra_common/authoring/PrefabScene.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/UiInputService.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/UiInputRouter.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/RuntimeRoot.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/WildlifeLibrary.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/WindowModeControls.cpp

    # Core
    ${CMAKE_CURRENT_LIST_DIR}/core/HardwareInfo.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/StbImage.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/RuntimeScenarioConfig.cpp

    # Audio (the shared mixer, manager and acoustics live in luminumbra_audio)
    ${CMAKE_CURRENT_LIST_DIR}/audio/AcousticEnvironmentEstimator.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/AudioPropagationSystem.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/HrtfSpatializer.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/Soundscape.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/WorldSounds.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/WildSounds.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/PropIslandSounds.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/BodyActionSounds.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/PropAudio.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/PropAudioDrive.cpp

    # Debug
    ${CMAKE_CURRENT_LIST_DIR}/app/RegisterDeveloperWidgets.cpp
    ${CMAKE_CURRENT_LIST_DIR}/debug/widgets/DeveloperWidgetUi.cpp
    ${CMAKE_CURRENT_LIST_DIR}/debug/widgets/PassiveDeveloperWidgets.cpp
    ${CMAKE_CURRENT_LIST_DIR}/debug/widgets/RenderControlWidgets.cpp
    ${CMAKE_CURRENT_LIST_DIR}/debug/DeveloperWidgetRegistry.cpp
    ${CMAKE_CURRENT_LIST_DIR}/debug/DeveloperCommandRegistry.cpp
    ${CMAKE_CURRENT_LIST_DIR}/debug/DeveloperConsole.cpp
    ${CMAKE_CURRENT_LIST_DIR}/debug/LocalCapture.cpp
    ${CMAKE_CURRENT_LIST_DIR}/debug/DeveloperConsoleUi.cpp
    ${CMAKE_CURRENT_LIST_DIR}/debug/DeveloperLogSink.cpp
    ${CMAKE_CURRENT_LIST_DIR}/debug/DeveloperLogAttachment.cpp
    ${CMAKE_CURRENT_LIST_DIR}/debug/RuntimeOverlaySchema.cpp
    ${CMAKE_CURRENT_LIST_DIR}/debug/WorldGenViewer.cpp
    ${CMAKE_CURRENT_LIST_DIR}/debug/DebugCamera.cpp

    # Input devices (backend-neutral gamepad seam + GLFW backend)
    ${CMAKE_CURRENT_LIST_DIR}/input/GamepadInput.cpp
    ${CMAKE_CURRENT_LIST_DIR}/input/GlfwGamepadBackend.cpp

    # Player
    ${CMAKE_CURRENT_LIST_DIR}/player/BodyBindings.cpp
    ${CMAKE_CURRENT_LIST_DIR}/player/BodyCapture.cpp
    ${CMAKE_CURRENT_LIST_DIR}/player/BodyPredictionHost.cpp
    ${CMAKE_CURRENT_LIST_DIR}/player/BodyView.cpp
    ${CMAKE_CURRENT_LIST_DIR}/player/CameraClearance.cpp
    ${CMAKE_CURRENT_LIST_DIR}/player/BodyFeedback.cpp
    ${CMAKE_CURRENT_LIST_DIR}/player/FreeCamera.cpp
    ${CMAKE_CURRENT_LIST_DIR}/player/BodySounds.cpp
    ${CMAKE_CURRENT_LIST_DIR}/player/RemoteBodySounds.cpp
    ${CMAKE_CURRENT_LIST_DIR}/player/LocalBodyHost.cpp
    ${CMAKE_CURRENT_LIST_DIR}/player/PlayerCommands.cpp

    # Rendering
    ${CMAKE_CURRENT_LIST_DIR}/rendering/ClusteredLights.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/GpuFrameArena.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/Timestamps.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/GpuFrameArena.h
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/AsyncReadbackRing.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/GpuProfiling.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/GpuProfiling.h
    ${CMAKE_CURRENT_LIST_DIR}/rendering/CaptureHooks.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/DiagnosticCapture.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/CaptureManifest.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/FarLodSystem.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/FarWorldWaterMesh.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/FarVolumeRenderMesh.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/NearTerrainRefinement.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/FarVolumeBuildQueue.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/FarVolumeUpload.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/FarVolumeGpuBackend.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/FarUpload.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/FarDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/FarWorldReplay.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/FarWorldDiagnostics.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/FarWorldSessionController.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/FarWorldRenderer.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/FarVolumeHandoff.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/FarWorldHandoffRenderer.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/FarWorldHandoffDiagnostics.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/FarWorldOwnership.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/FarWorldDepthBias.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/FarWorldPassUniforms.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/FarVolumeResidency.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/FoliageSurface.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/WorldKitDraws.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/DecalStampInstances.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/TraceStamps.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/FrameScan.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/CaptureVerdict.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/FrameHealth.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/DebugOutput.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/DebugGroups.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/Canopy.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/CanopySurface.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/CoverSurface.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/Ktx2Pin.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/GeneratedTrees.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/ImpostorBake.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/PixelIo.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/LightningBolt.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/Mesh.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/TerrainCoverageCapture.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/RenderPipeline.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/RenderResourceRegistry.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/ResourceStorage.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/AdapterIdentity.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/AssetTexture.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/GraphicsDevice.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/SceneDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/GBufferDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/RasterState.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/ShadowDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/StaticDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/GlassDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/AtlasBake.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/Atmosphere.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/TerrainPool.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/PlantDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/FoliageDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/DecalBoxDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/DecalDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/LoadingDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/CallGuard.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/ImGuiOverlay.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/ImGuiBackend.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/WindowHost.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/InspectorImage.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/PreviewImage.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/Compute.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/Ui.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/UiPrograms.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/DrawResources.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/ReadPixels.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/CoverageCapture.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/DebugView.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/ParityTargets.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/FrameStages.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/SceneStorage.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/SceneTextures.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/SkinnedPageStore.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/SkinnedTextures.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/DiagnosticStorage.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/DiagnosticTargets.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/WaterDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/ParticleDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/WaterfallDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/WaterfallDetect.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/RenderSystem.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/Shader.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/Program.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/ProgramInspection.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/ProgramBinaryCache.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/ProgramBinaryCache.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/ShaderSource.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/GBufferTargets.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/static_preview/RenderView.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/ShaderReflection.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/gl/ShaderReflection.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/PassShaderLayouts.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/SkyIrradiance.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/WorldLoadingVisualizer.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/AerialPass.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/ChunkGeometryPool.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/GBufferPass.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/StaticDrawPass.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/HierarchicalCuller.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/HizPyramidPass.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/InstanceCullPass.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/LightingPass.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/LocalShadowPass.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/LuminanceMeterPass.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/ShadowAtlasBudget.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/ShadowPass.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/SkyboxPass.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/EffectAnchors.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/EffectHost.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/ParticlePass.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/ParticleAnchors.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/GroundCover.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/FoliagePass.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/FroxelPass.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/GlassOitPass.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/PlantProcgenPass.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/DecalBoxPass.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/GroundDecalPass.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/GodRaysPass.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/DebugViewPass.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/SsaoPass.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/TaauPass.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/WaterPass.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/passes/WaterfallPass.cpp

    # World (client-side)
    ${CMAKE_CURRENT_LIST_DIR}/world/WorldgenOverride.cpp
    ${CMAKE_CURRENT_LIST_DIR}/world/WorldgenPreview.cpp
    # ambient-wildlife placement, and the streamed tree/rock/bush scatter
    ${CMAKE_CURRENT_LIST_DIR}/GroundDressing.cpp
    ${CMAKE_CURRENT_LIST_DIR}/WorldScatter.cpp
    ${CMAKE_CURRENT_LIST_DIR}/WorldScatterContent.cpp
    ${CMAKE_CURRENT_LIST_DIR}/WorldScatterStreamer.cpp

    # UI
    ${CMAKE_CURRENT_LIST_DIR}/ui/CollectUiLayout.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ui/UiLayout.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ui/RmlInterfaces.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ui/RmlHudLayout.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ui/CharacterPicker.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ui/CharacterPickerPage.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ui/Rml_UIManager.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ui/ScreenText.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ui/components/common/Button.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ui/components/common/Input.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ui/components/common/Panel.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ui/core/UIComponent.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ui/core/UIDataStream.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ui/core/UIHotReload.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ui/core/UIStateManager.cpp
    # RmlUi callback glue. The GL implementation and embedded shaders live in the RHI.
    ${CMAKE_CURRENT_LIST_DIR}/ui/gl3/RmlUi_Renderer_GL3.cpp
)

# Sources that present the game or read a game session.
set(CLIENT_GAME_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/app/CaveFlourishes.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/DebugOverlays.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/EffectFrame.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/ComponentPresentation.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/ContainerDraws.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/ContainerUse.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/FrameAudio.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/GameAssets.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/BodyShot.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/HearthCapture.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/HearthDraws.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/HearthLook.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/HearthSounds.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/HearthUse.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/WildfireLook.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/InputCallbacks.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/HandsPresentation.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/NeedsPanel.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/NeedsUse.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/PropUse.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/StandInShapes.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/PlayerChoices.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/PlayerVerbs.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/LocalBodySession.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/BoxFigure.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/PlayerStandIns.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/MenuScreens.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/PlantUse.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/PlantVisuals.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/ProcgenPalettes.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/PropDraws.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/PropSounds.cpp
    ${CMAKE_CURRENT_LIST_DIR}/app/RuntimeStateRecorder.cpp
    ${CMAKE_CURRENT_LIST_DIR}/audio/EnvironmentalAudioSystem.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/AntColony.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/CharacterActions.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/CharacterModels.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/CharacterMotion.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/CharacterPack.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/CharacterPreview.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/CharacterPreviewDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/OwnBody.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/OwnBodyDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/PlayerRace.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/VisitedWildlife.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/WildlifeCapture.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/WildlifeFlight.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/WildlifeViewfinder.cpp
    ${CMAKE_CURRENT_LIST_DIR}/game/WildlifePresentation.cpp
    ${CMAKE_CURRENT_LIST_DIR}/session/PlayerKey.cpp
    ${CMAKE_CURRENT_LIST_DIR}/session/SessionVisit.cpp
    ${CMAKE_CURRENT_LIST_DIR}/session/PlayTogether.cpp
    ${CMAKE_CURRENT_LIST_DIR}/session/HostedSave.cpp
    ${CMAKE_CURRENT_LIST_DIR}/session/PlayTogetherMenu.cpp
    ${CMAKE_CURRENT_LIST_DIR}/session/VisitActions.cpp
    ${CMAKE_CURRENT_LIST_DIR}/session/VisitClient.cpp
    ${CMAKE_CURRENT_LIST_DIR}/session/VisitScreen.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/CaptureManifestLive.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/SceneSurvey.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ui/ContainerPage.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ui/PlayTogetherPage.cpp
    ${CMAKE_CURRENT_LIST_DIR}/ui/components/game/WorldList.cpp
    ${CMAKE_CURRENT_LIST_DIR}/WorldDressing.cpp
)

# QA scenario-harness sources (the luminumbra_client_qa static library).
# ScenarioRunner{Drive,Capture}.cpp carry the scenario driving/capture hook
# bodies moved out of main_client.cpp's frame loop (core/ScenarioRunner.h is
# the seam main() talks to).
set(CLIENT_QA_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/core/ScenarioRunnerFactoryQa.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/RuntimeScenarioHarness.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/AtmosphereAudio.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/BodyViewStage.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/CloudShadow.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/CreatureSliceSmoke.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/FarHorizonStations.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/FarLodHorizonSmoke.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/FoliageInstancing.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/LightningStrike.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/LodGround.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/MaterialLodAnalysis.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/MaterialVisual.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/NetworkedSessionDriver.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/ParticleEmitterDeterminism.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/PerfLeverTiming.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/PersistenceRoundtrip.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/PlayerViewSmoke.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/Precipitation.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/SkinnedMeshTestAssets.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/SkinnedMeshVisualSmoke.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/SkyboxVisual.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/StormReloadEvidence.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/StreamingLodBoundary.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/TimeOfDaySeasonSweep.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/WaterfallVisual.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/WaterVisual.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/WeatherVisual.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/WindowModeStressSmoke.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/scenarios/WorldVisualSweep.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/ScenarioRunnerBodyViews.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/ScenarioRunnerCapture.cpp
    ${CMAKE_CURRENT_LIST_DIR}/core/ScenarioRunnerDrive.cpp
)

# Third-party implementation sources are owned by their dependency targets.
set(CLIENT_VENDOR_SOURCES)

# Graphics-independent attempt coordinator shared with the backend tests.
set(CLIENT_RHI_STARTUP_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/RhiBackend.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/Startup.cpp
)

# Adapter rules and the GLSL rewrite of the Vulkan backend. Neither needs Diligent or a
# GPU, so every configuration builds and tests them.
set(CLIENT_RHI_VULKAN_RULES_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/DeviceProbe.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/VulkanGlsl.cpp
)

# The Vulkan backend. Built only with LUMINUMBRA_ENABLE_DILIGENT.
set(CLIENT_RHI_VULKAN_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/AtlasBake.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/ComputeStore.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/DecalBoxDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/DeviceFeatures.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/DeviceLoss.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/DeviceVk.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/FarDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/FoliageDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/FrameProfiler.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/FullscreenDevice.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/GBufferDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/GlassDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/GlslShader.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/GpuTimestamps.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/Ground.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/ImageStore.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/NativeWindow.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/ParticleDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/PassStorage.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/PixelRead.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/Readback.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/RegionDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/SceneDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/SceneMesh.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/StaticImages.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/ShaderModules.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/ShadowDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/StaticDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/TerrainDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/TerrainOcclusion.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/TriangleCounts.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/UiDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/VulkanClient.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/WaterDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/WaterfallDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/LineDraw.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/diligent/Window.cpp
)

# Shared client main body.
set(CLIENT_APP_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/app/ListeningTour.h
    ${CMAKE_CURRENT_LIST_DIR}/main_client.cpp
)

# Baseline startup wrapper compiled for each executable.
set(CLIENT_ENTRY_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/../startup/RuntimeEntry.cpp
)

set(CLIENT_SHIPPING_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/core/ScenarioRunnerFactoryShipping.cpp
)

# Preserve the implementation TU's ISA while routing both client binaries
# through the baseline startup wrapper before constructing engine state.
set_source_files_properties(${CMAKE_CURRENT_LIST_DIR}/main_client.cpp PROPERTIES
    COMPILE_DEFINITIONS "main=LuminumbraApplicationMain")

# The shared main body needs room for its COFF sections on MSVC.
if(MSVC)
    set_source_files_properties(${CMAKE_CURRENT_LIST_DIR}/main_client.cpp PROPERTIES
        COMPILE_OPTIONS "/bigobj")
endif()

# GL-free temporal plan admission (shared by both client source sets).
list(APPEND CLIENT_ENGINE_SOURCES ${CMAKE_CURRENT_LIST_DIR}/rendering/TemporalAudit.cpp)

# Share the GL-free lighting implementation with the standalone rendering tests.
if(NOT TARGET luminumbra_hybrid_lighting)
    add_library(luminumbra_hybrid_lighting OBJECT
        ${CMAKE_CURRENT_LIST_DIR}/rendering/LightingCapabilities.cpp
        ${CMAKE_CURRENT_LIST_DIR}/rendering/DlssRayReconstruction.cpp
        ${CMAKE_CURRENT_LIST_DIR}/rendering/rhi/AccelerationStructure.cpp
        ${CMAKE_CURRENT_LIST_DIR}/rendering/HybridRtShadows.cpp
        ${CMAKE_CURRENT_LIST_DIR}/rendering/RasterReflections.cpp
        ${CMAKE_CURRENT_LIST_DIR}/rendering/HybridRtReflections.cpp
        ${CMAKE_CURRENT_LIST_DIR}/rendering/NrdDenoiser.cpp)
    target_include_directories(luminumbra_hybrid_lighting PUBLIC
        ${CMAKE_CURRENT_LIST_DIR} ${CMAKE_CURRENT_LIST_DIR}/.. ${CMAKE_SOURCE_DIR}/include)
    target_link_libraries(luminumbra_hybrid_lighting PUBLIC glm::glm entt)
    luminumbra_configure_first_party_target(luminumbra_hybrid_lighting)
    luminumbra_pin_fp_determinism(luminumbra_hybrid_lighting)
endif()
list(APPEND CLIENT_ENGINE_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/rendering/LightingSettings.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/LightingReport.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/LightingRuntime.cpp
    ${CMAKE_CURRENT_LIST_DIR}/rendering/LocalShadows.cpp)

# Objects of the shared GL-free libraries above. An OBJECT library does not pass on
# the objects of another one, so each archive or executable takes them directly.
set(CLIENT_ENGINE_OBJECTS
    $<TARGET_OBJECTS:luminumbra_cloth>
    $<TARGET_OBJECTS:luminumbra_look_model>
    $<TARGET_OBJECTS:luminumbra_hybrid_rt_gi>
    $<TARGET_OBJECTS:luminumbra_hybrid_lighting>
)

# Complete executable source set for legacy consumers that include this file
# directly.
set(CLIENT_SOURCES
    ${CLIENT_AUDIO_SOURCES}
    ${CLIENT_ENGINE_SOURCES}
    ${CLIENT_ENGINE_OBJECTS}
    ${CLIENT_GAME_SOURCES}
    ${CLIENT_RHI_STARTUP_SOURCES}
    ${CLIENT_QA_SOURCES}
    ${CLIENT_VENDOR_SOURCES}
    ${CLIENT_APP_SOURCES}
    ${CLIENT_ENTRY_SOURCES}
)

# RuntimeScenarioHarness.cpp instantiates enough EnTT storage
# templates (debug, no inlining) to overflow the default COFF section limit
# on MinGW; -mbig-obj lifts it (same pattern googletest/nlohmann use).
# main_client.cpp used to need the same treatment, and the flag was held there
# pending a UCRT64 run to prove the debug object fits without it. This pull
# request is that run: main_client.cpp is now 4,645 lines (down from 13,005) with
# the harness, runner and scenario bodies moved out, so the entry is removed and
# the Windows UCRT64 lane decides. If that lane goes red with a relocation
# truncated to fit IMAGE_REL_AMD64_ADDR32NB, the answer is that the flag is still
# required and the entry comes back with this comment updated to say so.
if(MINGW)
    set_source_files_properties(${CMAKE_CURRENT_LIST_DIR}/core/RuntimeScenarioHarness.cpp
        PROPERTIES COMPILE_OPTIONS "-Wa,-mbig-obj")
    # The ScenarioRunner TUs inherit the exact EnTT emplace/view instantiations
    # (skinned-mesh/wildlife/creature-slice scenario code) whose debug template
    # footprint pushed main_client.cpp over the default COFF section limit, so
    # they need the same headroom.
    set_source_files_properties(${CMAKE_CURRENT_LIST_DIR}/core/ScenarioRunnerCapture.cpp
        PROPERTIES COMPILE_OPTIONS "-Wa,-mbig-obj")
    set_source_files_properties(${CMAKE_CURRENT_LIST_DIR}/core/ScenarioRunnerDrive.cpp
        PROPERTIES COMPILE_OPTIONS "-Wa,-mbig-obj")
endif()

# GL-free capture feature resolution and capability serialization.
list(APPEND CLIENT_ENGINE_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/rendering/CaptureFeatureProfile.cpp)
list(APPEND CLIENT_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/rendering/CaptureFeatureProfile.cpp)
