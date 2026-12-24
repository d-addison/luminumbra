#pragma once

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace Luminumbra::Authoring {

// The close-up relief an artist gives a material: `luminumbra_grain` in the
// extras of a GLB material, `grain` in a prefab material or library row.
// tools/blender/kit_finish.py and the authoring service hold the same names.
inline constexpr char kGrainKey[] = "luminumbra_grain";
inline constexpr std::array<std::string_view, 5> kGrainNames{
    "none", "cloth", "wood", "leather", "stone"};

// Position in kGrainNames, or nothing for any other value.
[[nodiscard]] inline std::optional<std::size_t> GrainIndex(const nlohmann::json& value) {
    if (!value.is_string())
        return std::nullopt;
    const auto found = std::ranges::find(kGrainNames, value.get_ref<const std::string&>());
    if (found == kGrainNames.end())
        return std::nullopt;
    return static_cast<std::size_t>(found - kGrainNames.begin());
}

} // namespace Luminumbra::Authoring
