#pragma once

#include <cstdint>

namespace luminumbra::body {
// Read the controller codec's precision-tagged scalar without pulling avatar
// ownership or the physics build flags into configuration readers.
[[nodiscard]] std::uint32_t BipedControllerVersion();
} // namespace luminumbra::body
