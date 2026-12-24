#pragma once

#include "luminumbra_common/authoring/MaterialGrain.h"

#include <luminumbra/rendering/StaticScene.h>

namespace Luminumbra::Rendering {

static_assert(static_cast<std::size_t>(StaticGrain::Stone) == Authoring::kGrainNames.size());

// The `grain` of a validated material row; Unset when the row leaves it out.
[[nodiscard]] inline StaticGrain AuthoredGrain(const nlohmann::json& row) {
    const auto field = row.find("grain");
    const auto index = field == row.end() ? std::nullopt : Authoring::GrainIndex(*field);
    return index ? static_cast<StaticGrain>(*index + 1) : StaticGrain::Unset;
}

} // namespace Luminumbra::Rendering
