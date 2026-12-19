#pragma once

#include "../FarWorldReplay.h"

#include <memory>

namespace Luminumbra::Rendering::Rhi {
// Allocate only for an explicit diagnostic replay. The returned transaction
// captures state on Save, then journals each touched object on first write.
std::unique_ptr<ReplayStateAccess> make_replay_state();
} // namespace Luminumbra::Rendering::Rhi
