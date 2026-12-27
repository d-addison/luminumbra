get_filename_component(STATIC_PREVIEW_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
foreach(dependency IN ITEMS kit_texture basisu_transcoder basisu_encoder luminumbra_prefab_runtime luminumbra_static_scene glad glfw spdlog)
    set_property(TARGET ${dependency} PROPERTY POSITION_INDEPENDENT_CODE ON)
endforeach()
# This independent image compiles the exact production units below. The game
# image compiles those same files through its existing source manifest; neither
# image links two copies of the units or the full game/client library.
add_library(luminumbra_render_static SHARED
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/static_scene/StaticScene.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/static_preview/RenderView.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/static_preview/StaticRenderer.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/passes/StaticDrawPass.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/passes/LightingPass.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/passes/GlassOitPass.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/GBufferTargets.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/DiagnosticCapture.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/Shader.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/ShaderSource.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/DebugGroups.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/GraphicsDevice.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/SceneDraw.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/GBufferDraw.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/RasterState.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/ShadowDraw.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/StaticDraw.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/StaticPreview.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/WindowHost.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/GlassDraw.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/AtlasBake.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/Atmosphere.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/FoliageDraw.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/AsyncReadbackRing.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/Compute.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/DrawResources.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/ReadPixels.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/DiagnosticStorage.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/DiagnosticTargets.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/WaterDraw.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/ParticleDraw.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/WaterfallDraw.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/Program.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/ProgramBinaryCache.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/ProgramBinaryCache.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/app/FrameAttribution.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/ShaderReflection.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/ShaderReflection.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/PassShaderLayouts.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/RenderResourceRegistry.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/rhi/gl/ResourceStorage.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/core/BoundedConsoleSink.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/core/Log.cpp")
target_compile_features(luminumbra_render_static PUBLIC cxx_std_20)
target_include_directories(luminumbra_render_static PUBLIC
    "$<BUILD_INTERFACE:${STATIC_PREVIEW_ROOT}/include>" "$<INSTALL_INTERFACE:include>"
    PRIVATE "${STATIC_PREVIEW_ROOT}/src/luminumbra_client" "${STATIC_PREVIEW_ROOT}/src"
            "${STATIC_PREVIEW_ROOT}/src/luminumbra_common")
target_link_libraries(luminumbra_render_static PRIVATE luminumbra_prefab_runtime kit_texture
    glad glfw spdlog glm ${CMAKE_DL_LIBS})
set_target_properties(luminumbra_render_static PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON
    EXPORT_NAME StaticPreview)
if(WIN32)
    target_link_libraries(luminumbra_render_static PRIVATE opengl32)
else()
    find_package(OpenGL REQUIRED)
    target_link_libraries(luminumbra_render_static PRIVATE OpenGL::GL)
endif()
install(TARGETS luminumbra_render_static EXPORT LuminumbraStaticPreviewTargets
    LIBRARY DESTINATION lib COMPONENT StaticPreview
    RUNTIME DESTINATION bin COMPONENT StaticPreview
    ARCHIVE DESTINATION lib COMPONENT StaticPreview)
include("${CMAKE_CURRENT_LIST_DIR}/InstallMinGWRuntime.cmake")
luminumbra_install_static_preview_mingw_runtime()
install(EXPORT LuminumbraStaticPreviewTargets NAMESPACE Luminumbra::
    DESTINATION lib/cmake/LuminumbraStaticPreview COMPONENT StaticPreview)
include(CMakePackageConfigHelpers)
configure_package_config_file("${CMAKE_CURRENT_LIST_DIR}/LuminumbraStaticPreviewConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/LuminumbraStaticPreviewConfig.cmake"
    INSTALL_DESTINATION lib/cmake/LuminumbraStaticPreview)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/LuminumbraStaticPreviewConfig.cmake"
    DESTINATION lib/cmake/LuminumbraStaticPreview COMPONENT StaticPreview)
install(FILES "${STATIC_PREVIEW_ROOT}/include/luminumbra/PropStory.h"
    DESTINATION include/luminumbra COMPONENT StaticPreview)
install(FILES "${STATIC_PREVIEW_ROOT}/include/luminumbra/rendering/RenderView.h"
              "${STATIC_PREVIEW_ROOT}/include/luminumbra/rendering/StaticRenderer.h"
              "${STATIC_PREVIEW_ROOT}/include/luminumbra/rendering/PropVariation.h"
              "${STATIC_PREVIEW_ROOT}/include/luminumbra/rendering/StaticScene.h"
    DESTINATION include/luminumbra/rendering COMPONENT StaticPreview)
install(FILES "${STATIC_PREVIEW_ROOT}/res/shaders/static_asset.vert"
              "${STATIC_PREVIEW_ROOT}/res/shaders/static_asset.frag"
              "${STATIC_PREVIEW_ROOT}/res/shaders/prop_variation.glsl"
              "${STATIC_PREVIEW_ROOT}/res/shaders/static_wear.glsl"
              "${STATIC_PREVIEW_ROOT}/res/shaders/glass_oit.vert"
              "${STATIC_PREVIEW_ROOT}/res/shaders/glass_oit.frag"
              "${STATIC_PREVIEW_ROOT}/res/shaders/glass_motion.glsl"
              "${STATIC_PREVIEW_ROOT}/res/shaders/lod_fade.glsl"
              "${STATIC_PREVIEW_ROOT}/res/shaders/glass_oit_resolve.frag"
              "${STATIC_PREVIEW_ROOT}/res/shaders/volumetric_lighting.vert"
              "${STATIC_PREVIEW_ROOT}/res/shaders/lighting_pass.vert"
              "${STATIC_PREVIEW_ROOT}/res/shaders/lighting_pass.frag"
              "${STATIC_PREVIEW_ROOT}/res/shaders/far_world_position.glsl"
              "${STATIC_PREVIEW_ROOT}/res/shaders/surface_weather.glsl"
              "${STATIC_PREVIEW_ROOT}/res/shaders/gbuffer_finish.glsl"
              "${STATIC_PREVIEW_ROOT}/res/shaders/cloud_shadow.glsl"
              "${STATIC_PREVIEW_ROOT}/res/shaders/cloud_shadow.comp"
              "${STATIC_PREVIEW_ROOT}/res/shaders/specular_aa.glsl"
              "${STATIC_PREVIEW_ROOT}/res/shaders/ssao.vert"
              "${STATIC_PREVIEW_ROOT}/res/shaders/post.frag"
              "${STATIC_PREVIEW_ROOT}/res/shaders/config_constants.gen.glsl"
    DESTINATION share/luminumbra-static/res/shaders COMPONENT StaticPreview)
if(BUILD_TESTING AND NOT CMAKE_SOURCE_DIR STREQUAL STATIC_PREVIEW_ROOT)
    add_executable(render_view_test "${STATIC_PREVIEW_ROOT}/test/rendering/render_view_test.cpp")
    target_link_libraries(render_view_test PRIVATE luminumbra_render_static gtest_main glm)
    include(GoogleTest)
    if(NOT CMAKE_SOURCE_DIR STREQUAL STATIC_PREVIEW_ROOT)
        gtest_discover_tests(render_view_test PROPERTIES LABELS "rendering;authoring" TIMEOUT 30)
    endif()
endif()
if(COMMAND luminumbra_configure_first_party_target)
    luminumbra_configure_first_party_target(luminumbra_render_static)
    if(TARGET render_view_test)
        luminumbra_configure_first_party_target(render_view_test)
    endif()
endif()

# Exact source-content identity survives local dirty development builds; the
# separate Git dirty bit prevents presenting that build as its clean parent.
find_package(Git REQUIRED)
set(PREVIEW_GIT "${GIT_EXECUTABLE}" --no-optional-locks -c core.untrackedCache=false)
if(WIN32)
    # Windows cannot preserve POSIX executable bits in a WSL checkout. Continue
    # checking every tracked byte and untracked member, as on a Windows clone.
    list(APPEND PREVIEW_GIT -c core.filemode=false)
endif()
execute_process(COMMAND ${PREVIEW_GIT} rev-parse HEAD WORKING_DIRECTORY "${STATIC_PREVIEW_ROOT}"
    OUTPUT_VARIABLE PREVIEW_COMMIT OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND ${PREVIEW_GIT} status --porcelain --untracked-files=all WORKING_DIRECTORY "${STATIC_PREVIEW_ROOT}"
    OUTPUT_VARIABLE PREVIEW_STATUS OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
set(PREVIEW_DIRTY false)
if(NOT PREVIEW_STATUS STREQUAL "")
    set(PREVIEW_DIRTY true)
endif()
get_target_property(PREVIEW_SOURCES luminumbra_render_static SOURCES)
file(GLOB_RECURSE PREVIEW_IDENTITY_INPUTS CONFIGURE_DEPENDS
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/kit/KitTexture.cpp"
    "${STATIC_PREVIEW_ROOT}/vendor/basisu/basisu-v1_60-source.json"
    "${STATIC_PREVIEW_ROOT}/cmake/patches/basisu-v1_60.patch"
    "${STATIC_PREVIEW_ROOT}/vendor/basisu/CMakeLists.txt"
    "${STATIC_PREVIEW_ROOT}/include/luminumbra/rendering/*.h"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/authoring/*.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/authoring/*.h"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/rendering/*.h")
list(APPEND PREVIEW_IDENTITY_INPUTS ${PREVIEW_SOURCES} "${CMAKE_CURRENT_LIST_FILE}"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/app/FrameAttribution.h"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/app/ProgramFirstUse.h"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_client/core/StrictNumeric.h"
    "${CMAKE_CURRENT_LIST_DIR}/main.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/FailureReport.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/FailureReport.h"
    "${CMAKE_CURRENT_LIST_DIR}/ViewportProtocol.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/ViewportProtocol.h"
    "${CMAKE_CURRENT_LIST_DIR}/ViewportServe.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/ViewportServe.h"
    "${CMAKE_CURRENT_LIST_DIR}/LuminumbraStaticPreviewConfig.cmake.in"
    "${CMAKE_CURRENT_LIST_DIR}/InstallMinGWRuntime.cmake"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/core/BoundedConsoleSink.h"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/core/CaptureContentPaths.h"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/core/FilesystemPath.cpp"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/core/FilesystemPath.h"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/core/FilesystemPathDiagnostics.h"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/core/Log.h"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/core/LogDispatcherSink.h"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/core/NativeFileOwner.h"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/core/Profiler.h"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/core/WaterAttribution.h"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/core/Environment.h"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/components/CoreComponents.h"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/persistence/CreatedWorldArtifacts.h"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/persistence/DurabilityDiagnostics.h"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/persistence/ExclusiveRename.h"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/persistence/PublicationDirectoryScan.h"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/persistence/PublicationFilesystem.h"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/systems/SurfaceWeather.h"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/world/FarHorizon.h"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/world/FarTierTable.h"
    "${STATIC_PREVIEW_ROOT}/src/luminumbra_common/world/FarWantedSet.h"
    "${STATIC_PREVIEW_ROOT}/include/luminumbra/core/Types.h"
    "${STATIC_PREVIEW_ROOT}/include/luminumbra/PropStory.h"
    "${STATIC_PREVIEW_ROOT}/tools/prefab_runtime/CMakeLists.txt"
    "${STATIC_PREVIEW_ROOT}/tools/static_scene/CMakeLists.txt")
foreach(shader IN ITEMS static_asset.vert static_asset.frag prop_variation.glsl static_wear.glsl surface_weather.glsl lighting_pass.vert lighting_pass.frag
                        glass_oit.vert glass_oit.frag glass_motion.glsl lod_fade.glsl glass_oit_resolve.frag
                        volumetric_lighting.vert
                        far_world_position.glsl gbuffer_finish.glsl cloud_shadow.glsl cloud_shadow.comp
                        specular_aa.glsl ssao.vert post.frag config_constants.gen.glsl)
    list(APPEND PREVIEW_IDENTITY_INPUTS "${STATIC_PREVIEW_ROOT}/res/shaders/${shader}")
endforeach()
list(SORT PREVIEW_IDENTITY_INPUTS)
list(REMOVE_DUPLICATES PREVIEW_IDENTITY_INPUTS)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${PREVIEW_IDENTITY_INPUTS})
foreach(git_member IN ITEMS HEAD index logs/HEAD)
    execute_process(COMMAND ${PREVIEW_GIT} rev-parse --git-path "${git_member}"
        WORKING_DIRECTORY "${STATIC_PREVIEW_ROOT}" OUTPUT_VARIABLE git_path
        OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
    get_filename_component(git_path "${git_path}" ABSOLUTE BASE_DIR "${STATIC_PREVIEW_ROOT}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${git_path}")
endforeach()
set(PREVIEW_HASH_INPUT "")
foreach(input IN LISTS PREVIEW_IDENTITY_INPUTS)
    file(SHA256 "${input}" digest)
    file(RELATIVE_PATH relative "${STATIC_PREVIEW_ROOT}" "${input}")
    string(APPEND PREVIEW_HASH_INPUT "${relative}:${digest}\n")
endforeach()
string(SHA256 PREVIEW_SOURCE_DIGEST "${PREVIEW_HASH_INPUT}")
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/source-inputs.txt"
    CONTENT "${PREVIEW_HASH_INPUT}" @ONLY NEWLINE_STYLE LF)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/PreviewBuildIdentity.h"
    "#pragma once\ninline constexpr const char* kPreviewCommit = \"${PREVIEW_COMMIT}\";\ninline constexpr bool kPreviewDirty = ${PREVIEW_DIRTY};\ninline constexpr const char* kPreviewSourceDigest = \"${PREVIEW_SOURCE_DIGEST}\";\n")
add_executable(luminumbra_preview_capture main.cpp FailureReport.cpp ViewportProtocol.cpp ViewportServe.cpp)
target_include_directories(luminumbra_preview_capture PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(luminumbra_preview_capture PRIVATE luminumbra_render_static luminumbra_prefab_runtime)
set_target_properties(luminumbra_preview_capture PROPERTIES INSTALL_RPATH "$ORIGIN/../lib")
install(TARGETS luminumbra_preview_capture RUNTIME DESTINATION bin COMPONENT StaticPreview)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/source-inputs.txt"
    DESTINATION share/luminumbra-static COMPONENT StaticPreview)
if(COMMAND luminumbra_configure_first_party_target)
    luminumbra_configure_first_party_target(luminumbra_preview_capture)
endif()

if(BUILD_TESTING)
    if(NOT CMAKE_SOURCE_DIR STREQUAL STATIC_PREVIEW_ROOT)
        add_executable(viewport_protocol_test
            "${STATIC_PREVIEW_ROOT}/test/static_preview/viewport_protocol_test.cpp" ViewportProtocol.cpp)
        target_include_directories(viewport_protocol_test PRIVATE "${CMAKE_CURRENT_LIST_DIR}")
        target_link_libraries(viewport_protocol_test PRIVATE luminumbra_prefab_runtime gtest_main)
        gtest_discover_tests(viewport_protocol_test PROPERTIES LABELS "authoring;tools" TIMEOUT 30)
        if(COMMAND luminumbra_configure_first_party_target)
            luminumbra_configure_first_party_target(viewport_protocol_test)
        endif()
        add_executable(failure_report_test
            "${STATIC_PREVIEW_ROOT}/test/static_preview/failure_report_test.cpp" FailureReport.cpp)
        target_include_directories(failure_report_test PRIVATE "${CMAKE_CURRENT_LIST_DIR}")
        target_link_libraries(failure_report_test PRIVATE gtest_main)
        gtest_discover_tests(failure_report_test PROPERTIES LABELS "authoring;tools" TIMEOUT 30)
        if(COMMAND luminumbra_configure_first_party_target)
            luminumbra_configure_first_party_target(failure_report_test)
        endif()
    endif()
    find_package(Python3 3.10 COMPONENTS Interpreter REQUIRED)
    if(UNIX)
        add_test(NAME StaticPreviewMinGWRuntimeInstallContract COMMAND "${Python3_EXECUTABLE}"
            "${STATIC_PREVIEW_ROOT}/test/static_preview/test_mingw_runtime_install.py")
        set_tests_properties(StaticPreviewMinGWRuntimeInstallContract PROPERTIES
            LABELS "authoring;tools" TIMEOUT 90)
    endif()
    if(CMAKE_GENERATOR MATCHES "Ninja")
        add_test(NAME StaticPreviewSourceIdentity COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_LIST_DIR}/check_source_identity.py"
            --source "${STATIC_PREVIEW_ROOT}" --build "${CMAKE_BINARY_DIR}"
            --manifest "${CMAKE_CURRENT_BINARY_DIR}/source-inputs.txt"
            --ninja "${CMAKE_MAKE_PROGRAM}")
        set_tests_properties(StaticPreviewSourceIdentity PROPERTIES LABELS "authoring;tools" TIMEOUT 90)
    endif()
    if(NOT CMAKE_SOURCE_DIR STREQUAL STATIC_PREVIEW_ROOT)
        add_test(NAME StaticPreviewCaptureContract COMMAND "${Python3_EXECUTABLE}"
            "${STATIC_PREVIEW_ROOT}/test/static_preview/test_capture_validation.py")
        set_tests_properties(StaticPreviewCaptureContract PROPERTIES LABELS "authoring;tools" TIMEOUT 90)
    endif()
    add_executable(static_preview_render_test "${STATIC_PREVIEW_ROOT}/test/rendering/static_preview_render_test.cpp")
    target_link_libraries(static_preview_render_test PRIVATE luminumbra_render_static gtest_main glm glad entt nlohmann_json)
    target_include_directories(static_preview_render_test PRIVATE
        "${STATIC_PREVIEW_ROOT}/src/luminumbra_client" "${STATIC_PREVIEW_ROOT}/src"
        "${STATIC_PREVIEW_ROOT}/src/luminumbra_common")
    target_compile_definitions(static_preview_render_test PRIVATE STATIC_PREVIEW_RESOURCE_ROOT="${STATIC_PREVIEW_ROOT}")
    if(COMMAND luminumbra_configure_first_party_target)
        luminumbra_configure_first_party_target(static_preview_render_test)
    endif()
    if(UNIX AND NOT APPLE)
        find_program(STATIC_PREVIEW_XVFB Xvfb REQUIRED)
        add_test(NAME StaticPreviewSoftwareGL
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/run_software_gl.py"
                --binary "$<TARGET_FILE:static_preview_render_test>" --xvfb "${STATIC_PREVIEW_XVFB}")
        set_tests_properties(StaticPreviewSoftwareGL PROPERTIES LABELS "rendering;authoring;software-gl" TIMEOUT 200)
    endif()
    add_executable(shaderball_render_test "${STATIC_PREVIEW_ROOT}/test/rendering/shaderball_render_test.cpp")
    target_link_libraries(shaderball_render_test PRIVATE luminumbra_render_static gtest_main glm glad entt nlohmann_json)
    target_include_directories(shaderball_render_test PRIVATE
        "${STATIC_PREVIEW_ROOT}/src/luminumbra_client" "${STATIC_PREVIEW_ROOT}/src"
        "${STATIC_PREVIEW_ROOT}/src/luminumbra_common")
    target_compile_definitions(shaderball_render_test PRIVATE STATIC_PREVIEW_RESOURCE_ROOT="${STATIC_PREVIEW_ROOT}")
    if(COMMAND luminumbra_configure_first_party_target)
        luminumbra_configure_first_party_target(shaderball_render_test)
    endif()
    if(UNIX AND NOT APPLE)
        add_test(NAME ShaderBallSoftwareGL
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/run_software_gl.py"
                --binary "$<TARGET_FILE:shaderball_render_test>" --xvfb "${STATIC_PREVIEW_XVFB}"
                --profile shaderball)
        set_tests_properties(ShaderBallSoftwareGL PROPERTIES LABELS "rendering;authoring;software-gl" TIMEOUT 200)
    endif()
endif()
