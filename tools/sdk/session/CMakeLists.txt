# Embed the common engine in one shared library. Its private archives and their
# compile requirements must never enter the consumer's link or include paths.
foreach(dependency IN ITEMS Jolt Luau.VM Luau.Compiler Luau.Common Luau.Ast Luau.Bytecode
                            spdlog lz4_static FastNoise TracyClient)
    if(TARGET ${dependency})
        get_target_property(kind ${dependency} TYPE)
        if(kind STREQUAL "STATIC_LIBRARY")
            set_property(TARGET ${dependency} PROPERTY POSITION_INDEPENDENT_CODE ON)
        endif()
    endif()
endforeach()

add_library(luminumbra_session_host SHARED SessionHost.cpp)
add_library(Luminumbra::SessionHost ALIAS luminumbra_session_host)
set_target_properties(luminumbra_session_host PROPERTIES EXPORT_NAME SessionHost
    DEFINE_SYMBOL LUMINUMBRA_SESSION_BUILD
    CXX_VISIBILITY_PRESET default VISIBILITY_INLINES_HIDDEN ON)
target_compile_features(luminumbra_session_host PUBLIC cxx_std_20)
target_link_libraries(luminumbra_session_host PRIVATE luminumbra_common)
target_include_directories(luminumbra_session_host PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>" "$<INSTALL_INTERFACE:include>")
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(luminumbra_session_host PRIVATE "LINKER:--exclude-libs,ALL")
endif()
luminumbra_configure_first_party_target(luminumbra_session_host)
luminumbra_pin_fp_determinism(luminumbra_session_host)

set(header "include/luminumbra/session/SessionHost.h")
configure_file("${CMAKE_SOURCE_DIR}/${header}" "${CMAKE_CURRENT_BINARY_DIR}/${header}" COPYONLY)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/${header}" DESTINATION include/luminumbra/session
    COMPONENT SDK)
install(TARGETS luminumbra_session_host EXPORT LuminumbraTargets
    LIBRARY DESTINATION lib COMPONENT SDK
    RUNTIME DESTINATION bin COMPONENT SDK
    ARCHIVE DESTINATION lib COMPONENT SDK)

# Minimal headless content for the default preset. Saves use a caller-owned root.
install(FILES "${CMAKE_SOURCE_DIR}/worlds/atlas/presets/default.json"
    DESTINATION share/luminumbra/worlds/atlas/presets COMPONENT SDK)
install(FILES "${CMAKE_SOURCE_DIR}/data/common/biomes.json"
              "${CMAKE_SOURCE_DIR}/data/common/atlas_biomes.json"
    DESTINATION share/luminumbra/data/common COMPONENT SDK)
install(DIRECTORY "${CMAKE_SOURCE_DIR}/data/common/structures"
    DESTINATION share/luminumbra/data/common COMPONENT SDK FILES_MATCHING PATTERN "*.json")
