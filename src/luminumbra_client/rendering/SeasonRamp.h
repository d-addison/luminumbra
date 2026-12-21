#pragma once

#include <glm/glm.hpp>
#include <nlohmann/json_fwd.hpp>

#include <array>
#include <cstdint>
#include <optional>

namespace Luminumbra::Rendering {

// Linear RGB multipliers in spring, summer, autumn, winter order.
struct SeasonRamp {
    glm::mat4 keys{0};
    static std::optional<SeasonRamp> Parse(const nlohmann::json& material);

    // One byte per season per channel. Unity is exactly representable.
    std::array<std::uint32_t, 3> Pack() const;
};

} // namespace Luminumbra::Rendering
