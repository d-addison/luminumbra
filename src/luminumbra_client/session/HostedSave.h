#pragma once

// A host writes a world in a form that a single-player game cannot continue. It therefore gets
// a copy, and the player's own save is only read.

#include <filesystem>
#include <stop_token>
#include <string>
#include <string_view>

namespace Luminumbra::Client {

struct WorldCopyResult {
    // The new save in the target root. Empty when nothing was copied.
    std::string world_id;
    // A sentence for the player. Empty after success and after a stop.
    std::string error;
};

// Copies `<from>/worlds/saves/<world_id>` to a new save under `to`. An incomplete copy is never
// listed as a world, and is removed. Runs on any thread.
[[nodiscard]] WorldCopyResult CopySavedWorld(const std::filesystem::path& from,
                                             const std::string& world_id,
                                             const std::filesystem::path& to,
                                             const std::stop_token& stop = {});

// Whether CopySavedWorld gave the save its name.
[[nodiscard]] bool IsWorldCopy(std::string_view world_id);

} // namespace Luminumbra::Client
