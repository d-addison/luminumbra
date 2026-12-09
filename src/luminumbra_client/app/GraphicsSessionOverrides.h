#pragma once

#include "luminumbra_common/core/GraphicsPresets.h"

#include <algorithm>
#include <optional>
#include <string_view>

namespace Luminumbra::Client {

// Host-parsed overrides are session-only. Preserve the existing order: the
// benchmark profile wins over saved graphics, then the environment scale wins
// over the profile. Explicit CLI volumetrics wins over the selected preset.
// Scenario captures pin the scene to native scale: their sky mask is read from the internal
// depth and must align with the output pixels, so the pin wins over every other scale source.
inline luminumbra::core::GraphicsOverrides
GraphicsSessionOverrides(std::string_view profile,
                         const std::optional<float>& environment_scale,
                         const std::optional<int>& volumetrics,
                         bool pin_native_scale = false) {
    luminumbra::core::GraphicsOverrides overrides;
    if (!profile.empty())
        overrides["render_scale"] = profile == "quality" ? 1.0 : 0.67;
    if (environment_scale && *environment_scale > 0.0f)
        overrides["render_scale"] = static_cast<double>(std::clamp(*environment_scale, 0.5f, 1.0f));
    if (pin_native_scale)
        overrides["render_scale"] = 1.0;
    if (volumetrics)
        overrides["volumetric_quality"] = *volumetrics > 0 ? 1.0 : 0.0;
    return overrides;
}

} // namespace Luminumbra::Client
