# Use only the kit libraries. The upstream project also configures applications,
# install rules and platform options that do not belong to this build.
set(_basisu_helper "${CMAKE_SOURCE_DIR}/tools/ci/dependency_source.py")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${_basisu_helper}" "${CMAKE_CURRENT_SOURCE_DIR}/basisu-v1_60-source.json"
    "${CMAKE_SOURCE_DIR}/cmake/patches/basisu-v1_60.patch")
if(NOT "${FETCHCONTENT_SOURCE_DIR_BASISU}" STREQUAL "")
    message(FATAL_ERROR "Basis Universal requires the owned source delivery")
endif()

# RmlUi already validated the bootstrap interpreter and build-local base.
set(_basisu_args --dependency basisu --root "${CMAKE_BINARY_DIR}" --source-id "${_basisu_identity}")
if(FETCHCONTENT_FULLY_DISCONNECTED)
    list(APPEND _basisu_args --fully-disconnected)
elseif(LUMINUMBRA_BASISU_PACK)
    list(APPEND _basisu_args --pack "${LUMINUMBRA_BASISU_PACK}")
endif()
# Download runs the ownership preflight even on reuse. Disconnected mode
# requires a ready receipt and never contacts the upstream repository.
execute_process(COMMAND "${_rmlui_python}" -I -B "${_basisu_helper}" download ${_basisu_args}
    COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${_rmlui_python}" -I -B "${_basisu_helper}" verify
    --dependency basisu --root "${CMAKE_BINARY_DIR}" COMMAND_ERROR_IS_FATAL ANY)
set(basisu_SOURCE_DIR "${CMAKE_BINARY_DIR}/_deps/basisu-${_basisu_identity}-src")
# Reverify the manifest if the implementation used by the kit changes in place.
file(GLOB_RECURSE _basisu_inputs CONFIGURE_DEPENDS
    "${basisu_SOURCE_DIR}/encoder/*" "${basisu_SOURCE_DIR}/transcoder/*"
    "${basisu_SOURCE_DIR}/zstd/*")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_basisu_inputs})

add_library(basisu_transcoder STATIC
    "${basisu_SOURCE_DIR}/transcoder/basisu_transcoder.cpp"
    "${basisu_SOURCE_DIR}/zstd/zstd.c")
target_include_directories(basisu_transcoder SYSTEM PUBLIC "${basisu_SOURCE_DIR}")
target_compile_definitions(basisu_transcoder PUBLIC BASISU_SUPPORT_SSE=0
    BASISU_SUPPORT_OPENCL=0 BASISD_SUPPORT_KTX2_ZSTD=1)
set(_basisu_encoder_sources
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
list(TRANSFORM _basisu_encoder_sources PREPEND "${basisu_SOURCE_DIR}/")
add_library(basisu_encoder STATIC ${_basisu_encoder_sources})
find_package(Threads REQUIRED)
target_link_libraries(basisu_encoder PUBLIC basisu_transcoder PRIVATE Threads::Threads)
foreach(lib IN ITEMS basisu_transcoder basisu_encoder)
    target_compile_definitions(${lib} PRIVATE NDEBUG)
    if(MSVC)
        target_compile_options(${lib} PRIVATE /fp:strict /EHsc)
    else()
        target_compile_options(${lib} PRIVATE -fno-strict-aliasing -ffp-contract=off -O2)
    endif()
endforeach()
