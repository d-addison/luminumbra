#pragma once

// Frozen water and wind samples for the body controller.
//
// The session samples these once per tick at the read point, after the rigid
// boundary, and then never again for that generation: a flow or wind change
// after the freeze is invisible until the next preparation. Each field says
// whether it was sampled, absent (no local simulation, the provider answered
// from its datum) or unavailable (no provider or a refused read), so a dry
// column is never confused with a failed one.

#include "CollisionView.h"

#include <glm/glm.hpp>

#include <array>
#include <cstddef>
#include <cstdint>

namespace luminumbra::body {

enum class FieldStatus : std::uint8_t {
    Unavailable, // no provider, a refused read or a non-finite answer
    Absent,      // the provider has no local simulation here
    Present,     // a sampled value
};

struct WaterSample {
    FieldStatus status = FieldStatus::Unavailable;
    float level = 0.0f;   // absolute surface Y
    glm::vec2 flow{0.0f}; // horizontal m/s
};

struct WindSample {
    FieldStatus status = FieldStatus::Unavailable;
    glm::vec2 wind{0.0f}; // horizontal m/s, ground layer
};

struct MediumSample {
    OwnerToken token = 0;
    glm::vec3 position{0.0f};
    WaterSample water{};
    WindSample wind{};
};

// Supplied by the host. The explicit fixture provider in tests implements the
// same interface as the session's default water and wind provider.
class MediumProvider {
public:
    virtual ~MediumProvider() = default;
    [[nodiscard]] virtual WaterSample Water(const glm::vec3& position) const = 0;
    [[nodiscard]] virtual WindSample Wind(const glm::vec3& position) const = 0;
};

struct MediumView {
    bool valid = false;
    std::uint64_t generation = 0; // the collision lease this view belongs to
    std::uint64_t tick = 0;
    std::uint64_t edit_revision = 0; // collision edit revision at the freeze
    std::uint64_t content_hash = 0;  // every frozen sample, in owner order
    std::uint32_t samples_taken = 0; // provider calls spent on this freeze
    std::uint32_t unavailable = 0;   // fields that came back Unavailable
    std::size_t count = 0;
    std::array<MediumSample, kViewOwnerBudget> samples{};
};

[[nodiscard]] inline std::uint64_t HashMedium(const MediumView& view) {
    std::uint64_t hash = detail::kFnvOffset;
    detail::fold(hash, view.count);
    for (std::size_t i = 0; i < view.count; ++i) {
        const auto& sample = view.samples[i];
        detail::fold(hash, sample.token);
        detail::fold(hash, static_cast<std::uint64_t>(sample.water.status));
        detail::fold_float(hash, sample.water.level);
        detail::fold_float(hash, sample.water.flow.x);
        detail::fold_float(hash, sample.water.flow.y);
        detail::fold(hash, static_cast<std::uint64_t>(sample.wind.status));
        detail::fold_float(hash, sample.wind.wind.x);
        detail::fold_float(hash, sample.wind.wind.y);
    }
    return hash;
}

} // namespace luminumbra::body
