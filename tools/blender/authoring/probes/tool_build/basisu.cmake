# Locate or stage Basis Universal sources for the standalone authoring processor probe,
# matching vendor/basisu/CMakeLists.txt without pulling unrelated engine dependencies.
set(_probe_basisu_identity "2c65ed48a0b2f61991a62fe393e7c2aac7dfbce8f1b8253b2a1eee4178e13e4f")
set(_probe_basisu_dir "")
if(BASISU_SOURCE_DIR AND EXISTS "${BASISU_SOURCE_DIR}/transcoder/basisu_transcoder.cpp")
    set(_probe_basisu_dir "${BASISU_SOURCE_DIR}")
elseif(PROBE_ROOT AND EXISTS "${PROBE_ROOT}/dependencies/basisu/transcoder/basisu_transcoder.cpp")
    set(_probe_basisu_dir "${PROBE_ROOT}/dependencies/basisu")
elseif(EXISTS "${CMAKE_BINARY_DIR}/_deps/basisu-${_probe_basisu_identity}-src/transcoder/basisu_transcoder.cpp")
    set(_probe_basisu_dir "${CMAKE_BINARY_DIR}/_deps/basisu-${_probe_basisu_identity}-src")
else()
    file(GLOB _probe_basisu_candidates LIST_DIRECTORIES TRUE
        "${ENGINE_SOURCE}/build/*/_deps/basisu-${_probe_basisu_identity}-src"
        "${ENGINE_SOURCE}/build/_deps/basisu-${_probe_basisu_identity}-src")
    foreach(_candidate IN LISTS _probe_basisu_candidates)
        if(EXISTS "${_candidate}/transcoder/basisu_transcoder.cpp")
            set(_probe_basisu_dir "${_candidate}")
            break()
        endif()
    endforeach()
endif()

if(NOT _probe_basisu_dir)
    set(_probe_basisu_helper "${ENGINE_SOURCE}/tools/ci/dependency_source.py")
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND AND EXISTS "${_probe_basisu_helper}" AND
       (LUMINUMBRA_BASISU_PACK OR NOT FETCHCONTENT_FULLY_DISCONNECTED))
        set(_probe_basisu_args --dependency basisu --root "${CMAKE_BINARY_DIR}"
            --source-id "${_probe_basisu_identity}")
        if(FETCHCONTENT_FULLY_DISCONNECTED)
            list(APPEND _probe_basisu_args --fully-disconnected)
        elseif(LUMINUMBRA_BASISU_PACK)
            list(APPEND _probe_basisu_args --pack "${LUMINUMBRA_BASISU_PACK}")
        endif()
        execute_process(
            COMMAND "${Python3_EXECUTABLE}" -I -B "${_probe_basisu_helper}" download ${_probe_basisu_args}
            RESULT_VARIABLE _probe_basisu_dl)
        if(_probe_basisu_dl EQUAL 0)
            execute_process(
                COMMAND "${Python3_EXECUTABLE}" -I -B "${_probe_basisu_helper}" verify
                        --dependency basisu --root "${CMAKE_BINARY_DIR}"
                COMMAND_ERROR_IS_FATAL ANY)
            set(_probe_basisu_dir "${CMAKE_BINARY_DIR}/_deps/basisu-${_probe_basisu_identity}-src")
        endif()
    endif()
endif()

if(NOT _probe_basisu_dir OR NOT EXISTS "${_probe_basisu_dir}/transcoder/basisu_transcoder.cpp")
    message(FATAL_ERROR
        "Basis Universal sources not found for standalone asset_processor. "
        "Pass -DBASISU_SOURCE_DIR=<path>, stage dependencies/basisu, or pass -DLUMINUMBRA_BASISU_PACK=<pack>.")
endif()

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
