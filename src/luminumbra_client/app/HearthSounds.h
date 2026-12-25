#pragma once

// What the sound engine hears of the hearths: each one as an object that can burn.

#include "luminumbra_common/world/Hearths.h"

#include <span>
#include <vector>

namespace Luminumbra::Client::Audio {
struct FireSource;
}

namespace Luminumbra::Client::App {

[[nodiscard]] std::vector<Audio::FireSource> HearthFires(std::span<const world::Hearth> hearths);

} // namespace Luminumbra::Client::App
