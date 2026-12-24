#include "luminumbra_common/world/GameSession.h"

#include <filesystem>
#include <string>
#include <system_error>

#include "luminumbra_common/core/SystemConfig.h"

namespace Luminumbra::world {

GamePackage GameSession::ComposedPackage(const std::filesystem::path& runtime_root) {
    GamePackage package;
    const auto config = runtime_root / "data/common/game/systems.json";
    std::error_code missing;
    // Anything but a clean "not found" goes on to the strict reader, which reports it.
    if (std::filesystem::status(config, missing).type() != std::filesystem::file_type::not_found)
        package.config = config;
    return package;
}

bool GameSession::RegisterComposedGame(const std::filesystem::path& runtime_root,
                                       const luminumbra::core::SystemConfig* systems,
                                       std::string& error) {
    auto package = ComposedPackage(runtime_root);
    if (systems)
        package.config.clear();
    ApplySystemConfig(systems ? *systems
                              : luminumbra::core::SystemConfig::LoadFromRuntimeRoot(runtime_root));
    return SetGamePackage(package, error);
}

} // namespace Luminumbra::world
