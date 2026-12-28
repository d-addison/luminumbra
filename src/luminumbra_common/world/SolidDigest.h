#pragma once

// Identifies collision solids by value, so peers and a loaded save can compare them.

#include "../body/RockSolids.h"
#include "../core/DeterministicRng.h"

#include <bit>
#include <cstdint>
#include <span>

namespace Luminumbra::World {

class SolidDigest {
public:
    void fold(std::uint64_t word) {
        m_value = ::luminumbra::core::DeterministicRng::mix(m_value ^ word);
    }
    void fold(float value) {
        fold(static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(value + 0.0f)));
    }
    void fold(const glm::vec3& value) {
        fold(value.x);
        fold(value.y);
        fold(value.z);
    }
    [[nodiscard]] std::uint64_t value() const {
        return m_value;
    }

private:
    std::uint64_t m_value = 0x524F434B46494C44ull;
};

// The solids of one column. A pose without a stretch folds as it did before stretches existed.
[[nodiscard]] inline std::uint64_t
ColumnDigest(std::uint64_t shapes, std::span<const ::luminumbra::body::RockPose> poses) {
    SolidDigest digest;
    digest.fold(shapes);
    for (const auto& pose : poses) {
        if (pose.id.source == ::luminumbra::body::RockPoseId::Source::Grown)
            digest.fold(std::uint64_t{0x47524F574E}); // GROWN
        digest.fold(pose.id.value);
        digest.fold(static_cast<std::uint64_t>(pose.shape));
        digest.fold(pose.origin);
        digest.fold(pose.yaw);
        digest.fold(pose.scale);
        if (pose.stretch != 1.0f)
            digest.fold(pose.stretch);
    }
    return digest.value();
}

} // namespace Luminumbra::World
