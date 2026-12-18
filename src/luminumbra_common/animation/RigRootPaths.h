#pragma once

#include "BodyRootPath.h"

#include <nlohmann/json_fwd.hpp>

namespace luminumbra::body {

// Shared by the strict rig source and generation manifest readers after duplicate-key checks.
bool DecodeRootPaths(const nlohmann::json& paths,
                     const std::vector<uint16_t>& rigActionPaths,
                     std::vector<RootPathSourceEntry>& out,
                     RootPathError& error);

} // namespace luminumbra::body
