cmake_minimum_required(VERSION 3.20)
project(LuminumbraAuthoringEvidence LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

function(probe_pin_fp target_name)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE /fp:strict)
    else()
        target_compile_options(${target_name} PRIVATE -ffp-contract=off)
    endif()
endfunction()

set(_meshopt_dir "${PROBE_ROOT}/dependencies/meshoptimizer")
if(FETCHCONTENT_SOURCE_DIR_MESHOPTIMIZER AND EXISTS "${FETCHCONTENT_SOURCE_DIR_MESHOPTIMIZER}/CMakeLists.txt")
    set(_meshopt_dir "${FETCHCONTENT_SOURCE_DIR_MESHOPTIMIZER}")
endif()
set(_stb_dir "${PROBE_ROOT}/dependencies/stb")
if(FETCHCONTENT_SOURCE_DIR_STB AND EXISTS "${FETCHCONTENT_SOURCE_DIR_STB}/stb_image.h")
    set(_stb_dir "${FETCHCONTENT_SOURCE_DIR_STB}")
endif()
set(_entt_dir "${PROBE_ROOT}/dependencies/entt")
if(FETCHCONTENT_SOURCE_DIR_ENTT AND EXISTS "${FETCHCONTENT_SOURCE_DIR_ENTT}")
    set(_entt_dir "${FETCHCONTENT_SOURCE_DIR_ENTT}")
endif()

set(MESHOPT_BUILD_DEMO OFF CACHE BOOL "" FORCE)
set(MESHOPT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(MESHOPT_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
add_subdirectory("${_meshopt_dir}" meshoptimizer)

add_library(probe_entt INTERFACE)
target_include_directories(probe_entt SYSTEM INTERFACE
    "${_entt_dir}/src" "${_entt_dir}/single_include")

if(EXISTS "${ENGINE_SOURCE}/tools/ActionCompression.cpp")
    # Build asset_processor directly with only its own kit, material, rig and action
    # dependencies, avoiding unrelated engine dependencies (GLAD, RmlUi, Jolt, etc.).
    include("${ENGINE_SOURCE}/cmake/stb_resize.cmake")
    set(_stb_generated_headers "${CMAKE_CURRENT_BINARY_DIR}/stb-headers")
    luminumbra_prepare_stb_resize("${_stb_dir}" "${_stb_generated_headers}")
    add_library(stb_headers INTERFACE)
    target_include_directories(stb_headers SYSTEM INTERFACE
        "${_stb_generated_headers}" "${_stb_dir}")

    add_library(probe_json INTERFACE)
    if(FETCHCONTENT_SOURCE_DIR_NLOHMANN_JSON AND
       (EXISTS "${FETCHCONTENT_SOURCE_DIR_NLOHMANN_JSON}/include/nlohmann/json.hpp" OR
        EXISTS "${FETCHCONTENT_SOURCE_DIR_NLOHMANN_JSON}/single_include/nlohmann/json.hpp"))
        target_include_directories(probe_json SYSTEM INTERFACE
            "${FETCHCONTENT_SOURCE_DIR_NLOHMANN_JSON}/include"
            "${FETCHCONTENT_SOURCE_DIR_NLOHMANN_JSON}/single_include")
    elseif(PROBE_ROOT AND
           (EXISTS "${PROBE_ROOT}/dependencies/nlohmann_json/include/nlohmann/json.hpp" OR
            EXISTS "${PROBE_ROOT}/dependencies/nlohmann_json/single_include/nlohmann/json.hpp"))
        target_include_directories(probe_json SYSTEM INTERFACE
            "${PROBE_ROOT}/dependencies/nlohmann_json/include"
            "${PROBE_ROOT}/dependencies/nlohmann_json/single_include")
    else()
        find_package(nlohmann_json REQUIRED)
        target_link_libraries(probe_json INTERFACE nlohmann_json::nlohmann_json)
    endif()

    add_library(probe_glm INTERFACE)
    if(FETCHCONTENT_SOURCE_DIR_GLM AND EXISTS "${FETCHCONTENT_SOURCE_DIR_GLM}/glm/glm.hpp")
        target_include_directories(probe_glm SYSTEM INTERFACE "${FETCHCONTENT_SOURCE_DIR_GLM}")
    elseif(PROBE_ROOT AND EXISTS "${PROBE_ROOT}/dependencies/glm/glm/glm.hpp")
        target_include_directories(probe_glm SYSTEM INTERFACE "${PROBE_ROOT}/dependencies/glm")
    else()
        find_package(glm REQUIRED)
        target_link_libraries(probe_glm INTERFACE glm::glm)
    endif()

    include("${CMAKE_CURRENT_LIST_DIR}/basisu.cmake")

    # Embed the producer validator's finish table under generated/ with its stamp.
    set(kit_finish_table "${ENGINE_SOURCE}/tools/blender/kit_finish.json")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${kit_finish_table}")
    file(READ "${kit_finish_table}" KIT_FINISH_JSON)
    set(kit_finish_template "${ENGINE_SOURCE}/tools/kit/KitFinishTable.h.in")
    set(kit_finish_header "${CMAKE_BINARY_DIR}/generated/kit/KitFinishTable.h")
    file(SHA256 "${kit_finish_template}" kit_finish_template_digest)
    configure_file("${kit_finish_template}" "${kit_finish_header}" @ONLY)
    file(SHA256 "${kit_finish_header}" kit_finish_header_digest)
    file(WRITE "${kit_finish_header}.sha256"
        "${kit_finish_template_digest}\n${kit_finish_header_digest}\n")

    if(MSVC)
        target_compile_options(meshoptimizer PRIVATE /fp:precise)
    else()
        target_compile_options(meshoptimizer PRIVATE -ffp-contract=off)
    endif()

    add_library(kit_mesh_codec STATIC "${ENGINE_SOURCE}/tools/kit/KitMeshCodec.cpp")
    target_include_directories(kit_mesh_codec SYSTEM PRIVATE "${ENGINE_SOURCE}/vendor/cgltf")
    target_link_libraries(kit_mesh_codec PRIVATE meshoptimizer probe_json)
    probe_pin_fp(kit_mesh_codec)

    add_library(luminumbra_matlib STATIC
        "${ENGINE_SOURCE}/src/luminumbra_client/rendering/static_scene/MaterialLibrary.cpp")
    target_include_directories(luminumbra_matlib PRIVATE
        "${CMAKE_BINARY_DIR}/generated/kit" "${ENGINE_SOURCE}/include" "${ENGINE_SOURCE}/src")
    target_link_libraries(luminumbra_matlib PRIVATE probe_json)
    probe_pin_fp(luminumbra_matlib)

    add_library(kit_texture STATIC
        "${ENGINE_SOURCE}/src/luminumbra_client/rendering/kit/AtlasTexture.cpp"
        "${ENGINE_SOURCE}/src/luminumbra_client/rendering/kit/KitTexture.cpp"
        "${ENGINE_SOURCE}/src/luminumbra_common/authoring/PrefabDigest.cpp")
    target_include_directories(kit_texture PUBLIC
        "${ENGINE_SOURCE}/include" "${ENGINE_SOURCE}/src/luminumbra_client"
        PRIVATE "${ENGINE_SOURCE}/src")
    target_link_libraries(kit_texture PRIVATE basisu_encoder probe_json)
    probe_pin_fp(kit_texture)

    add_library(kit_finish STATIC
        "${ENGINE_SOURCE}/tools/kit/KitFinish.cpp"
        "${ENGINE_SOURCE}/tools/kit/KitLibrary.cpp"
        "${ENGINE_SOURCE}/tools/kit/KitTextures.cpp")
    target_include_directories(kit_finish PRIVATE
        "${ENGINE_SOURCE}/src" "${ENGINE_SOURCE}/include" "${CMAKE_BINARY_DIR}/generated/kit")
    target_include_directories(kit_finish SYSTEM PRIVATE "${ENGINE_SOURCE}/vendor/cgltf")
    target_link_libraries(kit_finish PUBLIC kit_texture
        PRIVATE kit_mesh_codec basisu_encoder luminumbra_matlib stb_headers probe_json)
    probe_pin_fp(kit_finish)

    add_library(lod_deviation STATIC "${ENGINE_SOURCE}/tools/kit/KitLodDeviation.cpp")
    target_include_directories(lod_deviation PUBLIC
        "${ENGINE_SOURCE}/tools/kit" PRIVATE "${ENGINE_SOURCE}/src")
    target_link_libraries(lod_deviation PRIVATE probe_glm)
    probe_pin_fp(lod_deviation)

    add_library(kit_lod STATIC
        "${ENGINE_SOURCE}/tools/kit/KitLod.cpp"
        "${ENGINE_SOURCE}/tools/kit/KitLodManifest.cpp"
        "${ENGINE_SOURCE}/src/luminumbra_client/app/WorldContentKit.cpp"
        "${ENGINE_SOURCE}/src/luminumbra_common/destruction/FractureSet.cpp"
        "${ENGINE_SOURCE}/src/luminumbra_common/authoring/VariationSet.cpp"
        "${ENGINE_SOURCE}/src/luminumbra_common/materials/PhysicalMaterial.cpp")
    target_include_directories(kit_lod PRIVATE
        "${ENGINE_SOURCE}/src/luminumbra_common" "${ENGINE_SOURCE}/src" "${ENGINE_SOURCE}/include")
    target_link_libraries(kit_lod PRIVATE lod_deviation probe_glm meshoptimizer probe_json)
    probe_pin_fp(kit_lod)

    add_executable(asset_processor
        "${ENGINE_SOURCE}/tools/asset_processor.cpp"
        "${ENGINE_SOURCE}/tools/ActionCompression.cpp"
        "${ENGINE_SOURCE}/tools/morph_asset_processor.cpp"
        "${ENGINE_SOURCE}/src/luminumbra_common/animation/ActionSet.cpp"
        "${ENGINE_SOURCE}/src/luminumbra_common/animation/AnimationRuntime.cpp"
        "${ENGINE_SOURCE}/src/luminumbra_common/animation/BodyPose.cpp"
        "${ENGINE_SOURCE}/src/luminumbra_common/animation/BodyRootPath.cpp"
        "${ENGINE_SOURCE}/src/luminumbra_common/animation/MorphMesh.cpp"
        "${ENGINE_SOURCE}/src/luminumbra_common/animation/BodyPalette.cpp"
        "${ENGINE_SOURCE}/src/luminumbra_common/animation/RigCompanion.cpp"
        "${ENGINE_SOURCE}/src/luminumbra_common/materials/PhysicalMaterial.cpp"
        "${ENGINE_SOURCE}/src/luminumbra_common/core/FilesystemPath.cpp")
    target_include_directories(asset_processor PUBLIC "${ENGINE_SOURCE}/src")
    target_include_directories(asset_processor SYSTEM PRIVATE "${ENGINE_SOURCE}/vendor/cgltf")
    target_link_libraries(asset_processor PRIVATE
        kit_lod kit_finish luminumbra_matlib meshoptimizer stb_headers probe_json probe_entt)
    probe_pin_fp(asset_processor)
    install(TARGETS asset_processor RUNTIME DESTINATION bin)

    enable_testing()
    add_test(NAME AuthoringProcessorLinks COMMAND $<TARGET_FILE:asset_processor>)
    set_tests_properties(AuthoringProcessorLinks PROPERTIES PASS_REGULAR_EXPRESSION "--kit-manifest")
else()
    # Retain the original minimal processor for the pinned pre-action evidence sources.
    add_executable(asset_processor
        "${ENGINE_SOURCE}/tools/asset_processor.cpp"
        "${ENGINE_SOURCE}/tools/morph_asset_processor.cpp"
        "${ENGINE_SOURCE}/src/luminumbra_common/animation/MorphMesh.cpp"
        "${ENGINE_SOURCE}/src/luminumbra_common/core/FilesystemPath.cpp")
    target_include_directories(asset_processor PRIVATE
        "${ENGINE_SOURCE}/src" "${ENGINE_SOURCE}/vendor/cgltf" "${_stb_dir}")
    target_link_libraries(asset_processor PRIVATE meshoptimizer)
    probe_pin_fp(asset_processor)
    install(TARGETS asset_processor RUNTIME DESTINATION bin)
endif()

add_executable(animation_readback animation_readback.cpp
    "${ENGINE_SOURCE}/src/luminumbra_common/animation/AnimationRuntime.cpp"
    "${ENGINE_SOURCE}/src/luminumbra_common/core/FilesystemPath.cpp")
target_include_directories(animation_readback PRIVATE "${ENGINE_SOURCE}/src")
target_link_libraries(animation_readback PRIVATE probe_entt)
probe_pin_fp(animation_readback)
install(TARGETS animation_readback RUNTIME DESTINATION bin)
