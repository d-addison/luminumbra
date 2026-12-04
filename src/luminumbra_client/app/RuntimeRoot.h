#pragma once

// Runtime-root resolution for the client app, extracted verbatim from
// main_client.cpp. Walks the cwd/exe ancestor directories to find the first
// directory that actually holds the runtime assets (shaders, audio banks,
// world presets), so the client boots correctly from a build tree, an
// installed layout, or a packaging staging dir. Each ancestor is also tried
// with the installed-layout suffix (Filesystem::kInstalledRuntimeRoot), so
// <prefix>/bin/<app> and a working directory of <prefix> both find
// <prefix>/share/luminumbra.

#include <array>
#include <filesystem>
#include <string>
#include <string_view>

namespace Luminumbra::Client::App {

// A directory is a runtime root only when every one of these files exists in it.
// Discovery and --runtime-root validation share this list, and the release
// install rules must ship every entry: tools/release/check_package_layout.py
// parses this list and fails a package that lacks one.
inline constexpr std::array<std::string_view, 3> kRuntimeRootSentinels = {
    "res/shaders/g_buffer.vert", "data/audio/music.bank.json", "worlds/atlas/presets/default.json"};

// An explicit root bypasses discovery and throws on invalid or incomplete layouts.
std::filesystem::path ResolveRuntimeRoot(const char* argv0,
                                         const std::filesystem::path& explicit_root = {});
std::string RuntimeRootString(const std::filesystem::path& root_dir);

} // namespace Luminumbra::Client::App
