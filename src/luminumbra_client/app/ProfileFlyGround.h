#pragma once

#include <algorithm>
#include <cstddef>
#include <vector>

namespace Luminumbra::Client {

// --profile-fly keeps its start height, so rising land can swallow the camera. Frames
// taken inside a hill draw a different picture and must not be read as a renderer cost.
// The flight only records where the camera was. A height lookup can bake erosion for land
// nobody has sampled yet, which would add a hitch that players do not have.
class ProfileFlyPath {
public:
    static constexpr double kSpacingSeconds = 0.05;
    static constexpr std::size_t kMaxSamples = 72000; // one hour

    struct Underground {
        double begin = 0.0; // flight seconds of the first and last sample below the surface
        double end = 0.0;
        double deepest = 0.0; // metres
    };

    // Reserves the whole flight at once, so recording never allocates.
    void start(double seconds) {
        m_samples.clear();
        m_samples.reserve(std::min(
            kMaxSamples, static_cast<std::size_t>(std::max(0.0, seconds) / kSpacingSeconds) + 2));
    }
    void record(double seconds, float x, float y, float z) {
        if (m_samples.size() < m_samples.capacity() &&
            (m_samples.empty() || seconds - m_samples.back().seconds >= kSpacingSeconds))
            m_samples.push_back({seconds, x, y, z});
    }
    [[nodiscard]] std::size_t samples() const {
        return m_samples.size();
    }
    // After the flight only. `height` returns the surface height at (x, z).
    template<typename Height>
    [[nodiscard]] std::vector<Underground> underground(Height&& height) const {
        std::vector<Underground> result;
        bool inside = false;
        for (const auto& sample : m_samples) {
            const double depth = static_cast<double>(height(sample.x, sample.z)) - sample.y;
            const bool below = depth > 0.0;
            if (below && !inside)
                result.push_back({sample.seconds, sample.seconds, depth});
            else if (below)
                result.back() = {
                    result.back().begin, sample.seconds, std::max(result.back().deepest, depth)};
            inside = below;
        }
        return result;
    }

private:
    struct Sample {
        double seconds = 0.0;
        float x = 0.0f, y = 0.0f, z = 0.0f;
    };
    std::vector<Sample> m_samples;
};

} // namespace Luminumbra::Client
