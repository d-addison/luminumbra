# Locate or stage Basis Universal sources for the standalone authoring processor probe,
# matching vendor/basisu/CMakeLists.txt without pulling unrelated engine dependencies.
set(_probe_basisu_identity "2c65ed48a0b2f61991a62fe393e7c2aac7dfbce8f1b8253b2a1eee4178e13e4f")
set(_probe_basisu_dir "")
if(BASISU_SOURCE_DIR AND EXISTS "${BASISU_SOURCE_DIR}/transcoder/basisu_transcoder.cpp")
    set(_probe_basisu_dir "${BASISU_SOURCE_DIR}")
elseif(PROBE_ROOT AND EXISTS "${PROBE_ROOT}/dependencies/basisu/transcoder/basisu_transcoder.cpp")
    set(_probe_basisu_dir "${PROBE_ROOT}/dependencies/basisu")
endif()

if(NOT _probe_basisu_dir)
    set(_probe_basisu_helper "${ENGINE_SOURCE}/tools/ci/dependency_source.py")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${_probe_basisu_helper}"
        "${ENGINE_SOURCE}/vendor/basisu/basisu-v1_60-source.json"
        "${ENGINE_SOURCE}/cmake/patches/basisu-v1_60.patch")
    if(NOT Python3_EXECUTABLE OR NOT EXISTS "${Python3_EXECUTABLE}")
        find_package(Python3 COMPONENTS Interpreter REQUIRED)
    endif()
    if(NOT EXISTS "${_probe_basisu_helper}")
        message(FATAL_ERROR
            "Missing Basis Universal delivery helper: ${_probe_basisu_helper}")
    endif()
    # Initialize a private dependency root once (CMake already created CMAKE_BINARY_DIR,
    # whereas dependency_source.py init requires a fresh root for its ownership record).
    set(_probe_basisu_root "${CMAKE_BINARY_DIR}/basisu-source-root")
    if(NOT EXISTS "${_probe_basisu_root}")
        execute_process(
            COMMAND "${Python3_EXECUTABLE}" -I -B "${_probe_basisu_helper}" init
                    --dependency basisu --root "${_probe_basisu_root}"
            COMMAND_ERROR_IS_FATAL ANY)
    endif()
    set(_probe_basisu_args --dependency basisu --root "${_probe_basisu_root}"
        --source-id "${_probe_basisu_identity}")
    # An explicit offline pack imports without network even under FETCHCONTENT_FULLY_DISCONNECTED.
    if(LUMINUMBRA_BASISU_PACK)
        list(APPEND _probe_basisu_args --pack "${LUMINUMBRA_BASISU_PACK}")
    elseif(FETCHCONTENT_FULLY_DISCONNECTED)
        list(APPEND _probe_basisu_args --fully-disconnected)
    endif()
    execute_process(
        COMMAND "${Python3_EXECUTABLE}" -I -B "${_probe_basisu_helper}" download ${_probe_basisu_args}
        COMMAND_ERROR_IS_FATAL ANY)
    execute_process(
        COMMAND "${Python3_EXECUTABLE}" -I -B "${_probe_basisu_helper}" verify
                --dependency basisu --root "${_probe_basisu_root}"
        COMMAND_ERROR_IS_FATAL ANY)
    set(_probe_basisu_dir "${_probe_basisu_root}/_deps/basisu-${_probe_basisu_identity}-src")
endif()

if(NOT _probe_basisu_dir OR NOT EXISTS "${_probe_basisu_dir}/transcoder/basisu_transcoder.cpp")
    message(FATAL_ERROR
        "Basis Universal sources not found for standalone asset_processor. "
        "Pass -DBASISU_SOURCE_DIR=<path>, stage dependencies/basisu, or pass -DLUMINUMBRA_BASISU_PACK=<pack>.")
endif()

file(GLOB_RECURSE _probe_basisu_inputs CONFIGURE_DEPENDS
    "${_probe_basisu_dir}/encoder/*"
    "${_probe_basisu_dir}/transcoder/*"
    "${_probe_basisu_dir}/zstd/*")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_probe_basisu_inputs})

add_library(basisu_transcoder STATIC
    "${_probe_basisu_dir}/transcoder/basisu_transcoder.cpp"
    "${_probe_basisu_dir}/zstd/zstd.c")
target_include_directories(basisu_transcoder SYSTEM PUBLIC "${_probe_basisu_dir}")
target_compile_definitions(basisu_transcoder PUBLIC
    BASISU_SUPPORT_SSE=0 BASISU_SUPPORT_OPENCL=0 BASISD_SUPPORT_KTX2_ZSTD=1)

set(_probe_basisu_encoder_sources
    encoder/basisu_backend.cpp
    encoder/basisu_basis_file.cpp
    encoder/basisu_comp.cpp
    encoder/basisu_enc.cpp
    encoder/basisu_etc.cpp
    encoder/basisu_frontend.cpp
    encoder/basisu_gpu_texture.cpp
    encoder/basisu_pvrtc1_4.cpp
    encoder/basisu_resampler.cpp
    encoder/basisu_resample_filters.cpp
    encoder/basisu_ssim.cpp
    encoder/basisu_uastc_enc.cpp
    encoder/basisu_bc7enc.cpp
    encoder/jpgd.cpp
    encoder/basisu_kernels_sse.cpp
    encoder/basisu_opencl.cpp
    encoder/pvpngreader.cpp
    encoder/basisu_uastc_hdr_4x4_enc.cpp
    encoder/basisu_astc_hdr_6x6_enc.cpp
    encoder/basisu_astc_hdr_common.cpp
    encoder/3rdparty/android_astc_decomp.cpp
    encoder/3rdparty/tinyexr.cpp)
list(TRANSFORM _probe_basisu_encoder_sources PREPEND "${_probe_basisu_dir}/")
add_library(basisu_encoder STATIC ${_probe_basisu_encoder_sources})
find_package(Threads REQUIRED)
target_link_libraries(basisu_encoder PUBLIC basisu_transcoder PRIVATE Threads::Threads)
foreach(_basisu_lib IN ITEMS basisu_transcoder basisu_encoder)
    target_compile_definitions(${_basisu_lib} PRIVATE NDEBUG)
    if(MSVC)
        target_compile_options(${_basisu_lib} PRIVATE /fp:strict /EHsc)
    else()
        target_compile_options(${_basisu_lib} PRIVATE -fno-strict-aliasing -ffp-contract=off -O2)
    endif()
endforeach()
