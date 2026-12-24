#include "rendering/NrdDenoiser.h"

#include "rendering/HybridRtReflections.h"
#include "rendering/HybridRtShadows.h"
#include "rendering/MotionVectors.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include <glm/common.hpp>
#include <glm/geometric.hpp>

namespace Luminumbra::Rendering {
namespace {

// Online RGB moments keep small noise measurable on top of bright HDR lighting.
struct ColorMoments {
    glm::dvec3 mean{0.0};
    double sum_squared = 0.0;
    std::size_t count = 0;

    void Add(const glm::dvec3& value) {
        const auto delta = value - mean;
        ++count;
        mean += delta / static_cast<double>(count);
        sum_squared += glm::dot(delta, value - mean);
    }

    [[nodiscard]] double Variance() const {
        return std::max(0.0, sum_squared) / (3.0 * static_cast<double>(count));
    }
};

std::size_t Index(glm::ivec2 position, int width) {
    return static_cast<std::size_t>(position.y) * static_cast<std::size_t>(width) +
           static_cast<std::size_t>(position.x);
}

std::optional<std::size_t> Reproject(const NrdPixel& pixel, glm::ivec2 position, glm::ivec2 size) {
    if (!pixel.history_valid) {
        return std::nullopt;
    }
    const glm::dvec2 extent(size);
    const auto uv = Motion::PreviousUv(
        (glm::dvec2(position) + 0.5) / extent, glm::dvec2(pixel.motion_px), extent);
    if (!(uv.x >= 0.0 && uv.x < 1.0 && uv.y >= 0.0 && uv.y < 1.0)) {
        return std::nullopt;
    }
    return Index(glm::ivec2(uv * extent), size.x);
}

bool Filterable(const NrdPixel& pixel, NrdSignal signal) {
    const auto& surface = pixel.surface;
    return pixel.traced && surface.depth > 0.0F && surface.depth <= 1.0F &&
           surface.roughness >= 0.0F && surface.roughness <= 1.0F &&
           std::abs(glm::dot(surface.normal, surface.normal) - 1.0F) < 0.01F &&
           (signal != NrdSignal::Shadow ||
            (std::isfinite(surface.penumbra_px) && surface.penumbra_px > 0.0F));
}

bool Compatible(const NrdSurface& center, const NrdSurface& sample, NrdSignal signal) {
    // A relative depth gate keeps the rejection band narrow even at distant reversed Z.
    return std::abs(center.depth - sample.depth) <= 0.02F * center.depth &&
           glm::dot(center.normal, sample.normal) >= 0.95F &&
           std::abs(center.roughness - sample.roughness) <= 0.1F &&
           (signal != NrdSignal::Shadow ||
            std::abs(center.penumbra_px - sample.penumbra_px) <= 1.0F);
}

struct SpatialEstimate {
    glm::vec3 value;
    glm::vec3 low;
    glm::vec3 high;

    // Even stationary geometry can change lighting. Discard history outside the current
    // neighborhood, allowing a small noise margin for flat or isolated samples.
    [[nodiscard]] bool Accepts(const glm::vec3& prior) const {
        const auto margin = 0.05F * glm::max(glm::abs(value), glm::vec3(1.0F));
        return glm::clamp(prior, low - margin, high + margin) == prior;
    }
};

SpatialEstimate FilterSpatial(const NrdFrame& frame, glm::ivec2 position, NrdSignal signal) {
    const auto& center = frame.pixels[Index(position, frame.size.x)];
    const bool shadow = signal == NrdSignal::Shadow;
    const int radius =
        shadow ? static_cast<int>(std::ceil(std::min(center.surface.penumbra_px, 2.0F))) : 1;
    const auto first = glm::max(-position, glm::ivec2(-radius));
    const auto last = glm::min(frame.size - position - 1, glm::ivec2(radius));
    const auto visit = [&](auto accumulate) {
        for (int y = first.y; y <= last.y; ++y) {
            for (int x = first.x; x <= last.x; ++x) {
                const auto& tap = frame.pixels[Index(position + glm::ivec2(x, y), frame.size.x)];
                if (Filterable(tap, signal) && Compatible(center.surface, tap.surface, signal)) {
                    accumulate(tap.value);
                }
            }
        }
    };

    SpatialEstimate result{center.value, center.value, center.value};
    ColorMoments local;
    visit([&](const glm::vec3& value) {
        local.Add(glm::dvec3(value));
        result.low = glm::min(result.low, value);
        result.high = glm::max(result.high, value);
    });

    // Average visibility across the penumbra, including tinted glass transmission.
    // For radiance use a bilateral range weight with a two-sigma RGB bandwidth.
    if (shadow || local.Variance() == 0.0) {
        result.value = glm::vec3(local.mean);
        return result;
    }
    const double bandwidth_squared = 4.0 * 3.0 * local.Variance();
    glm::dvec3 sum(0.0);
    double total = 0.0;
    visit([&](const glm::vec3& value) {
        const auto delta = glm::dvec3(value) - glm::dvec3(center.value);
        const double weight = bandwidth_squared / (bandwidth_squared + glm::dot(delta, delta));
        sum += glm::dvec3(value) * weight;
        total += weight;
    });
    result.value = glm::vec3(sum / total);
    return result;
}

} // namespace

void NrdPixel::SetShadow(const HybridShadowResult& result, float penumbra_px) noexcept {
    value = result.transmission;
    traced = result.RtApplied();
    surface.penumbra_px = penumbra_px;
}

void NrdPixel::SetReflection(const HybridReflectionResult& result) noexcept {
    value = result.color;
    traced = result.rt_weight > 0.0F;
}

NrdDenoiser::HistoryPixel
NrdDenoiser::Filter(const NrdFrame& frame, glm::ivec2 position, NrdMetrics& metrics) const {
    const auto& pixel = frame.pixels[Index(position, frame.size.x)];
    if (!Filterable(pixel, m_signal)) {
        return {pixel.surface, pixel.value, 0};
    }

    // Filter only current-frame samples so adjacent history cannot leak into
    // a disocclusion. Reproject against the immutable previous frame.
    const auto spatial = FilterSpatial(frame, position, m_signal);
    HistoryPixel result{pixel.surface, spatial.value, 1};
    if (metrics.reset_reason) {
        return result;
    }
    const auto previous = Reproject(pixel, position, frame.size);
    if (!previous || m_history[*previous].samples == 0 ||
        !Compatible(pixel.surface, m_history[*previous].surface, m_signal)) {
        ++metrics.disoccluded_pixels;
        return result;
    }
    const auto& prior = m_history[*previous];
    if (spatial.Accepts(prior.value)) {
        // Cap the running mean so long-lived pixels still follow lighting changes.
        result.samples = std::min(prior.samples + 1U, 8U);
        result.value =
            glm::mix(prior.value, spatial.value, 1.0F / static_cast<float>(result.samples));
    }
    return result;
}

NrdCapture NrdDenoiser::Resolve(const NrdFrame& frame) {
    NrdCapture capture;
    const auto count =
        static_cast<std::uint64_t>(frame.size.x) * static_cast<std::uint64_t>(frame.size.y);
    if (frame.size.x <= 0 || frame.size.y <= 0 || count != frame.pixels.size()) {
        m_history.clear();
        return capture;
    }

    auto& metrics = capture.metrics;
    metrics.reset_reason = frame.reset;
    if (!frame.reset && !frame.bypass) {
        if (m_history.empty()) {
            metrics.reset_reason = HistoryReset::FirstVisibility;
        } else if (m_size != frame.size) {
            metrics.reset_reason = HistoryReset::Resize;
        }
    }
    metrics.history_resets = metrics.reset_reason ? 1U : 0U;
    std::vector<HistoryPixel> next;
    if (!frame.bypass) {
        next.reserve(frame.pixels.size());
    }
    capture.pixels.reserve(frame.pixels.size());
    ColorMoments input;
    ColorMoments output;
    for (int y = 0; y < frame.size.y; ++y) {
        for (int x = 0; x < frame.size.x; ++x) {
            const glm::ivec2 position(x, y);
            auto value = frame.pixels[Index(position, frame.size.x)].value;
            input.Add(glm::dvec3(value));
            if (!frame.bypass) {
                next.push_back(Filter(frame, position, metrics));
                value = next.back().value;
            }
            capture.pixels.push_back(value);
            output.Add(glm::dvec3(value));
        }
    }
    metrics.input_variance = input.Variance();
    metrics.output_variance = output.Variance();
    m_size = frame.size;
    m_history = std::move(next);
    return capture;
}

} // namespace Luminumbra::Rendering
