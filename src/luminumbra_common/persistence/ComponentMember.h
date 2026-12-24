#pragma once

#include "../core/ComponentRegistry.h"

#include <filesystem>
#include <stop_token>
#include <string>
#include <vector>

namespace Luminumbra::Persistence {

// Written only when a registered component has a value, so other saves keep their members.
inline constexpr const char* kComponentStatePath = "chunks/region/components.cmp";

// A missing member gives no blocks. Checks the framing only: whether this session can use the
// blocks is for ComponentRegistry::Admit. `blocks` changes only on success.
[[nodiscard]] bool ReadComponentMember(const std::filesystem::path& save_dir,
                                       const std::stop_token& stop,
                                       std::vector<ComponentBlock>& blocks,
                                       std::string& error);

} // namespace Luminumbra::Persistence
