#pragma once

#include "rendering/RenderHistory.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include <glm/vec2.hpp>
#include <glm/vec3.hpp>

namespace Luminumbra::Rendering {

struct HybridReflectionResult;
struct HybridShadowResult;

enum class NrdSignal : std::uint8_t {
    Shadow,
    Reflection,
    GlobalIllumination
};

struct NrdSurface {
    glm::vec3 normal{0.0F, 1.0F, 0.0F}; // Unit world normal.
    float depth = 0.0F;                 // Reversed device Z, zero is clear.
    float roughness = 0.0F;
    float penumbra_px = 0.0F; // Shadow filter radius. Zero preserves a hard edge.
};

struct NrdPixel {
    // Finite linear RGB before exposure. For GI supply HybridRtGiFrame::Evaluate directly.
    glm::vec3 value{0.0F};
    NrdSurface surface{};
    glm::vec2 motion_px{0.0F};  // Unjittered previous minus current, right/down.
    bool history_valid = false; // False rejects correspondence but seeds fresh history.
    bool traced = true;         // Raster and ambient fallbacks pass through and never seed history.

    // Preserve the resolved signal and the per-pixel fallback decision together.
    void SetShadow(const HybridShadowResult& result, float penumbra_px) noexcept;
    void SetReflection(const HybridReflectionResult& result) noexcept;
};

struct NrdFrame {
    glm::ivec2 size{0};
    std::span<const NrdPixel> pixels{}; // Top-left origin, row-major at render resolution.
    std::optional<HistoryReset> reset{};
    bool bypass = false;
};

struct NrdMetrics {
    // Per-frame population variance averaged over RGB channels, including scene contrast.
    double input_variance = 0.0;
    double output_variance = 0.0;
    std::size_t history_resets = 0; // One for a frame-wide reset, zero otherwise.
    std::optional<HistoryReset> reset_reason{};
    std::size_t disoccluded_pixels = 0; // Failed correspondences on frames with history.
};

struct NrdCapture {
    std::vector<glm::vec3> pixels;
    NrdMetrics metrics;
};

// GL-free reference adapter. Keep one instance per view and signal, in rendered frame order.
class NrdDenoiser {
public:
    explicit NrdDenoiser(NrdSignal signal)
        : m_signal(signal) {}

    // Bypass copies the input exactly. Malformed extents return an empty capture.
    // Both discard history so a later frame cannot sample across the gap.
    [[nodiscard]] NrdCapture Resolve(const NrdFrame& frame);

private:
    struct HistoryPixel {
        NrdSurface surface{};
        glm::vec3 value{0.0F};
        unsigned samples = 0;
    };

    [[nodiscard]] HistoryPixel
    Filter(const NrdFrame& frame, glm::ivec2 position, NrdMetrics& metrics) const;

    NrdSignal m_signal;
    glm::ivec2 m_size{0};
    std::vector<HistoryPixel> m_history;
};

} // namespace Luminumbra::Rendering
