# BinomialLLC/basis_universal v1_60, encoder/, transcoder/, zstd/ (omit
# zstddeclib.c), LICENSE and LICENSES from the following source archive.
# https://codeload.github.com/BinomialLLC/basis_universal/tar.gz/refs/tags/v1_60
# SHA256 64ac9363656dc3eb41c59ee52af7e939abe574a92c85fd0ba27008c4a7ec9f40
# Local fixes forward BC5 selectors and disambiguate two LP64 debug
# assertions in basisu_containers.h. Contact addresses and patch links
# are omitted from comments.
add_library(basisu_transcoder STATIC transcoder/basisu_transcoder.cpp zstd/zstd.c)
target_include_directories(basisu_transcoder SYSTEM PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(basisu_transcoder PUBLIC BASISU_SUPPORT_SSE=0
    BASISU_SUPPORT_OPENCL=0 BASISD_SUPPORT_KTX2_ZSTD=1)
add_library(basisu_encoder STATIC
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
