#pragma once

#include "app/RenderMeasurement.h"
#include "core/GlRendererInfo.h"
#include "rendering/PerfLeverEnvironment.h"

#include <nlohmann/json.hpp>
#include <stdexcept>

namespace Luminumbra::Client::ScenarioHarness {

inline nlohmann::json PerfLeverTimingHeader(const luminumbra::core::GraphicsHardwareInputs& gpu) {
    if (gpu.vendor.empty() || gpu.renderer.empty() || gpu.version.empty())
        throw std::runtime_error("incomplete GL adapter for perf lever timing");
    const GlRendererInfo gl_renderer{gpu.vendor, gpu.renderer, gpu.version};
    return {{"schema", "luminumbra.perf_lever_timing.v1"}, {"gl_renderer", gl_renderer.report()}};
}

struct PerfLeverPose {
    float yaw;
    float solar_time;
};

// Hold each sun for two frames so both submission and adoption are charged.
// The last sun differs from the first, including across warmup and arm boundaries.
inline constexpr std::array<PerfLeverPose, 6> kPerfLeverPath{
    {{-90, 0.04f}, {-60, 0.04f}, {-30, 0.10f}, {0, 0.10f}, {30, 0.16f}, {60, 0.16f}}};

template<class Backend>
class PerfLeverTimers {
    using Probe = Rendering::PerfLeverProbe;

public:
    PerfLeverTimers() {
        if (!Backend::supported())
            throw std::runtime_error("GPU timestamps unavailable");
        bits = Backend::counter_bits();
        Backend::create(ids.data(), ids.size());
    }
    PerfLeverTimers(const PerfLeverTimers&) = delete;
    PerfLeverTimers& operator=(const PerfLeverTimers&) = delete;
    ~PerfLeverTimers() {
        Backend::destroy(ids.data(), ids.size());
    }

    template<class Render>
    nlohmann::json frame(const Rendering::PerfLeverSwitches& switches, Render render) const {
        Probe probe(switches, ids, Backend::stamp);
        Backend::stamp(ids[0]);
        render();
        Backend::stamp(ids[1]);
        // This QA sweep serializes *between* frames. Resolve the end marker first,
        // outside all CPU intervals, before reusing ids or changing an arm.
        const auto end = Backend::result(ids[1]);
        const auto begin = Backend::result(ids[0]);
        if (!Measurement::gpu_timestamp_pair_ms(begin, end, bits))
            throw std::runtime_error("invalid GPU frame timestamps");

        nlohmann::json result;
        for (std::size_t i = 0; i < Probe::names.size(); ++i) {
            if (probe.calls[i] != 1)
                throw std::runtime_error(std::string("missing or repeated pass: ") +
                                         Probe::names[i]);
            const auto gpu = Measurement::gpu_timestamp_backend_pass_ms<Backend>(
                Backend::result(ids[2 + 2 * i]), Backend::result(ids[3 + 2 * i]), bits, true);
            result[Probe::names[i]] = {
                {"cpu_ms", probe.cpu_ms[i]},
                {"gpu_ms", gpu ? nlohmann::json(*gpu) : nlohmann::json(nullptr)}};
        }
        result["gbuffer"]["population"] = probe.prop_population;
        result["gbuffer"]["candidates"] = probe.prop_candidates;
        result["gbuffer"]["cells"] = probe.prop_cells;
        result["water"]["caustics_draws"] = probe.caustics_draws;
        result["opaque_snapshot"]["copies"] = probe.opaque_copies;
        result["sky_view_refresh"]["submitted"] = probe.sky_submitted;
        result["sky_view_refresh"]["adopted"] = probe.sky_adopted;
        result["sky_view_refresh"]["synchronous"] = probe.sky_synchronous;
        return result;
    }

private:
    Probe::Queries ids{};
    unsigned bits = 0;
};

template<class Backend, class Render>
nlohmann::json MeasurePerfLevers(Render render) {
    using Rendering::PerfLeverSwitches;
    // The v1 flat-lands sweep has four arms. Ladder arms need independent
    // launches (pool creation) and the saved-world traversal workload.
    constexpr auto all = PerfLeverSwitches::Ids();
    constexpr std::array ids{all[0], all[1], all[2], all[3]};
    PerfLeverTimers<Backend> timers;
    nlohmann::json rounds = nlohmann::json::array();
    // One discarded warmup sweep, then two full rotations of the four off arms.
    for (std::size_t round = 0; round <= 2 * ids.size(); ++round) {
        auto runs = nlohmann::json::array();
        for (std::size_t arm = 0; arm <= ids.size(); ++arm) {
            const std::string off =
                arm == 0 ? "" : std::string(ids[(round + arm - 1) % ids.size()]);
            const auto switches = PerfLeverSwitches::ForTimingArm(off);
            if (!switches.Error().empty())
                throw std::logic_error(switches.Error());
            auto frames = nlohmann::json::array();
            for (const auto pose : kPerfLeverPath)
                frames.push_back(timers.frame(switches, [&] { render(pose); }));
            runs.push_back({{"off", off}, {"frames", std::move(frames)}});
        }
        if (round != 0)
            rounds.push_back(std::move(runs));
    }
    return rounds;
}

} // namespace Luminumbra::Client::ScenarioHarness
