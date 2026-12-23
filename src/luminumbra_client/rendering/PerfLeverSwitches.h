#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace Luminumbra::Rendering {

enum class PerfLever : std::size_t {
    StaticPropSpatial,
    WaterCausticsSkip,
    OpaqueCopyPrune,
    SkyLutAsyncReadback,
    FarUniformDraws,
    FarUnmappedGeometry,
    FarCommandReuse,
    FarWaitPrune,
    FarCopyWait,
    FarFlatRecords,
    FarPoolSplit,
    FarVisibility,
    ShadowReuse,
    LadderSkySkip,
    CloudReuse,
    SsaoFastFilter,
    GpuTimerPoll,

    Count
};

// Pure render-only policy. Invalid input publishes no partial switches.
class PerfLeverSwitches {
public:
    static constexpr auto Count = static_cast<std::size_t>(PerfLever::Count);
    static constexpr std::array<std::string_view, Count> Ids() {
        return {"static_prop_spatial",
                "water_caustics_skip",
                "opaque_copy_prune",
                "sky_lut_async_readback",
                "far_uniform_draws",
                "far_unmapped_geometry",
                "far_command_reuse",
                "far_wait_prune",
                "far_copy_wait",
                "far_flat_records",
                "far_pool_split",
                "far_visibility",
                "shadow_reuse",
                "ladder_sky_skip",
                "cloud_reuse",
                "ssao_fast_filter",
                "gpu_timer_poll"};
    }

    bool Enabled(PerfLever lever) const {
        // Deferred sky publication cost CPU time without a reliable GPU saving.
        if (lever == PerfLever::SkyLutAsyncReadback && !m_timing) {
            return false;
        }
        const auto index = static_cast<std::size_t>(lever);
        return index >= m_off.size() || !m_off[index];
    }

    const std::string& Error() const {
        return m_error;
    }

    static PerfLeverSwitches Parse(const std::optional<std::string>& value) {
        PerfLeverSwitches result;
        if (!value || value->empty()) {
            return result;
        }
        std::array<bool, Count> parsed{};
        std::size_t start = 0;
        while (start <= value->size()) {
            const auto end = value->find(',', start);
            const auto length = end == std::string::npos ? value->size() - start : end - start;
            const std::string_view token(value->data() + start, length);
            const auto ids = Ids();
            std::size_t index = 0;
            while (index < ids.size() && ids[index] != token) {
                ++index;
            }
            if (index == ids.size() || parsed[index]) {
                result.m_error = "LUMIN_PERF_LEVERS_OFF: invalid or duplicate token '" +
                                 std::string(token) + "'";
                return result;
            }
            parsed[index] = true;
            if (end == std::string::npos) {
                break;
            }
            start = end + 1;
        }
        result.m_off = parsed;
        return result;
    }

    /// Start the timing sweep with all levers enabled, then honor the arm's off list.
    static PerfLeverSwitches ForTimingArm(const std::optional<std::string>& off) {
        auto result = Parse(off);
        result.m_timing = result.Error().empty();
        return result;
    }

private:
    std::array<bool, Count> m_off{};
    bool m_timing = false;
    std::string m_error;
};

} // namespace Luminumbra::Rendering
