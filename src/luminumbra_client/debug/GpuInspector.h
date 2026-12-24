#pragma once

#include "app/RenderMeasurement.h"
#include "core/InspectorRegistry.h"

#include <cmath>

namespace Luminumbra::Client::Debug {

// Same frame clock as the timestamp ring. Each sample belongs to one polled
// slot, never the legacy rolling cache of last-known values from mixed frames.
struct GpuInspection {
    using Panel = std::optional<luminumbra::core::InspectorPanelSnapshot>;
    std::array<Panel, 2> panels;
    std::optional<double> total_ms;
    std::optional<double> ssao_total_ms;
};

class GpuInspector {
public:
    explicit GpuInspector(luminumbra::core::InspectorRegistry& registry)
        : m_registry(registry) {
        using namespace luminumbra::core;
        std::array<InspectorMetricDefinition, Measurement::kLegacyPassCount> definitions{};
        for (std::size_t i = 0; i < definitions.size(); ++i) {
            const auto* name = Measurement::kPassNames[i];
            definitions[i] = {name, name, "GL_TIMESTAMP on rendering context", "ms", 2};
        }
        const std::span all(definitions);
        m_handles[0] =
            registry.Register("perf.gpu", "GPU passes", all.first(kInspectorMetricLimit));
        m_handles[1] = registry.Register(
            "perf.gpu.forward", "GPU passes (continued)", all.subspan(kInspectorMetricLimit));
        if (!m_handles[0] || !m_handles[1]) {
            for (const auto& handle : m_handles)
                if (handle)
                    registry.Unregister(*handle);
        }
    }

    GpuInspector(const GpuInspector&) = delete;
    GpuInspector& operator=(const GpuInspector&) = delete;
    ~GpuInspector() {
        for (const auto& handle : m_handles)
            if (handle)
                m_registry.Unregister(*handle);
    }

    GpuInspection Observe(const Measurement::GpuTimingFrame& frame,
                          std::uint64_t current_frame) const {
        using namespace luminumbra::core;
        std::array<InspectorMetricSample, Measurement::kLegacyPassCount> samples{};
        for (std::size_t i = 0; i < samples.size(); ++i) {
            auto& sample = samples[i];
            if (!frame.supported) {
                sample.availability = MetricAvailability::Unsupported;
                continue;
            }
            sample.sampled_frame = frame.producer;
            if (!frame.producer || frame.pending[i])
                continue;
            const auto value = frame.milliseconds[i];
            if (value && std::isfinite(*value) && *value > 0.0) {
                sample.availability = MetricAvailability::Available;
                sample.value = value;
            } else {
                sample.availability = MetricAvailability::Unavailable;
            }
        }
        GpuInspection result;
        double total = 0.0;
        bool complete = true;
        bool measured = false;
        const std::span all(samples);
        for (std::size_t i = 0; i < m_handles.size(); ++i) {
            const auto part =
                i == 0 ? all.first(kInspectorMetricLimit) : all.subspan(kInspectorMetricLimit);
            if (!m_handles[i] || !m_registry.Publish(*m_handles[i], part))
                return {};
            auto& panel = result.panels[i];
            panel = m_registry.Read(*m_handles[i], current_frame);
            if (!panel)
                return {};
            for (std::size_t j = 0; j < panel->metric_count; ++j) {
                const auto value = panel->metrics[j].value;
                if (value) {
                    total += *value;
                    measured = true;
                } else if (!frame.skipped[i * kInspectorMetricLimit + j]) {
                    complete = false;
                }
            }
        }
        static_assert(std::string_view(Measurement::kPassNames[2]) == "ssao" &&
                      std::string_view(Measurement::kPassNames[3]) == "ssao_blur");
        const auto& passes = result.panels.front()->metrics;
        const auto ssao = passes[2].value;
        const auto blur = passes[3].value;
        if (ssao && blur && std::isfinite(*ssao + *blur))
            result.ssao_total_ms = *ssao + *blur;
        if (complete && measured && std::isfinite(total))
            result.total_ms = total;
        return result;
    }

private:
    luminumbra::core::InspectorRegistry& m_registry;
    std::array<std::optional<luminumbra::core::InspectorPanelHandle>, 2> m_handles{};
};
} // namespace Luminumbra::Client::Debug
