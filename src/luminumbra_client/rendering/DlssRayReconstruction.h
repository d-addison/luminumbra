#pragma once

#include "rendering/GhostingMetrics.h"
#include "rendering/LightingCapabilities.h"
#include "rendering/RenderHistory.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <glm/vec2.hpp>
#include <glm/vec3.hpp>

namespace Luminumbra::Rendering {

struct DlssRrCapabilities {
    bool rtx_device = false;
    bool ray_reconstruction_supported = false;
    std::uint32_t driver_version = 0;
};

// Borrowed from the adapter for one synchronous call. Both handles must be live.
struct DlssRrRuntime {
    const void* library = nullptr;
    const void* feature = nullptr;
    std::uint32_t minimum_driver_version = 0;
    bool license_reviewed = false;
};

struct DlssRrPixel {
    glm::vec3 noisy_radiance{0.0F};
    glm::vec2 motion_px{0.0F}; // Unjittered previous minus current, right/down.
    float reversed_depth = 0.0F;
    glm::vec3 world_normal{0.0F, 0.0F, 1.0F};
    float roughness = 0.0F;
    glm::vec3 albedo{0.0F};
    std::uint8_t reactive = 0;
    std::uint8_t composition = 0;
    std::uint8_t disocclusion = 0;
};

struct DlssRrFrame {
    glm::ivec2 render_size{0};
    std::span<const DlssRrPixel> pixels{};
    glm::dvec2 jitter_px{0.0};
    float near_plane = 0.0F;
    float far_plane = 0.0F;
    float exposure = 1.0F;
};

struct DlssRrEvaluation {
    const DlssRrFrame& frame;
    HistoryKey key;
    glm::dvec2 motion_to_uv;
    glm::dvec2 previous_jitter_px;
    bool reset_history;
};

class DlssRrSdkAdapter {
public:
    virtual ~DlssRrSdkAdapter() = default;
    [[nodiscard]] virtual DlssRrRuntime Runtime() const noexcept = 0;
    [[nodiscard]] virtual bool Evaluate(const DlssRrEvaluation& evaluation,
                                        std::span<glm::vec3> output) noexcept = 0;
};

struct DenoiserQuality {
    double noise_rmse = 0.0;
    Motion::GhostingMetrics ghosting{};
};

// The renderer owns the NRD limits and measurement, independently of the vendor.
struct DenoiserQualityGate {
    DenoiserQuality limits;
    std::function<std::optional<DenoiserQuality>(std::span<const glm::vec3>)> measure;

    [[nodiscard]] bool Accepts(std::span<const glm::vec3> output) const;
};

enum class SelectionReason : std::uint8_t {
    DisabledByTier,
    NonNvidiaAdapter,
    UnsupportedDevice,
    DriverUnsupported,
    SdkNotLinked,
    LicenseNotCleared,
    Ready,
    InvalidInput,
    EvaluationFailed,
    QualityRejected,
    Evaluated
};

[[nodiscard]] std::string_view SelectionReasonText(SelectionReason reason) noexcept;

enum class DenoiserBackend : std::uint8_t {
    Nrd,
    DlssRr
};

struct DlssRrResult {
    SelectionReason reason = SelectionReason::SdkNotLinked;
    std::vector<glm::vec3> output{};

    [[nodiscard]] DenoiserBackend Backend() const noexcept {
        return reason == SelectionReason::Evaluated ? DenoiserBackend::DlssRr
                                                    : DenoiserBackend::Nrd;
    }
};

// One selector per history set and signal. The optional adapter outlives the selector.
class DlssRrSelector {
public:
    explicit DlssRrSelector(DlssRrSdkAdapter* adapter = nullptr) noexcept
        : m_adapter(adapter) {}

    [[nodiscard]] SelectionReason Select(const LightingTierPlan& plan,
                                         DlssRrCapabilities capabilities) const noexcept;
    [[nodiscard]] DlssRrResult Evaluate(const LightingTierPlan& plan,
                                        DlssRrCapabilities capabilities,
                                        const RenderHistory& history,
                                        const DlssRrFrame& frame,
                                        const DenoiserQualityGate& nrd_quality);

private:
    DlssRrSdkAdapter* m_adapter;
    std::optional<HistoryKey> m_previous;
    glm::dvec2 m_previous_jitter_px{0.0};
    glm::ivec2 m_previous_size{0};
    const void* m_previous_feature = nullptr;
};

} // namespace Luminumbra::Rendering
