#pragma once

// Per-stage time and work of each completed server tick, plus the region scheduler's own
// counts. Observation only: never serialize into a save, a simulation hash or a checkpoint,
// and never let it decide a smoke verdict. Units are listed in docs/sim-budget-telemetry.md.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace Luminumbra::Server {

enum class ServerStage : std::uint8_t {
    Physics,
    Simulation,
    BodyStep,
    Terrain,
    Water,
    Activation,
    Replication,
    Autosave,
    Count
};

inline constexpr std::size_t kServerStageCount = static_cast<std::size_t>(ServerStage::Count);
// Same names as the means in `tick_subsystem_ms`.
inline constexpr std::array<std::string_view, kServerStageCount> kServerStageNames = {"physics",
                                                                                      "simulation",
                                                                                      "body_step",
                                                                                      "terrain",
                                                                                      "water",
                                                                                      "activation",
                                                                                      "replication",
                                                                                      "autosave"};

using ServerStageMs = std::array<double, kServerStageCount>;
using ServerStageWork = std::array<std::uint64_t, kServerStageCount>;

// Nearest rank over ascending samples: the convention of `main_wait_ms`.
[[nodiscard]] inline double NearestRank(std::span<const double> sorted, double fraction) {
    if (sorted.empty())
        return 0.0;
    const auto rank =
        static_cast<std::size_t>(std::ceil(fraction * static_cast<double>(sorted.size())));
    return sorted[std::clamp<std::size_t>(rank, 1, sorted.size()) - 1];
}

struct ServerStageSummary {
    double p50_ms = 0.0;
    double p95_ms = 0.0;
    double p99_ms = 0.0;
    double max_ms = 0.0;
    double total_ms = 0.0;
    std::uint64_t work_total = 0;
    std::uint64_t work_max = 0;
};

// What the region scheduler decided over the sampled ticks. All zero with regions off.
struct ServerRegionCounts {
    std::uint64_t due_total = 0;
    std::uint64_t due_max = 0;
    std::uint64_t work_total = 0;
    std::uint64_t work_max = 0;
    std::uint64_t transitions_total = 0;
    std::uint64_t records_max = 0;
    std::uint64_t rejected_total = 0;

    void Add(std::uint64_t due,
             std::uint64_t work,
             std::uint64_t transitions,
             std::uint64_t records,
             std::uint64_t rejected) {
        due_total += due;
        due_max = std::max(due_max, due);
        work_total += work;
        work_max = std::max(work_max, work);
        transitions_total += transitions;
        records_max = std::max(records_max, records);
        rejected_total += rejected;
    }
    bool operator==(const ServerRegionCounts&) const = default;
};

struct ServerStageTelemetry {
    // Completed ticks only. A refused preparation or a faulted tick adds no sample.
    std::uint64_t ticks = 0;
    bool regions_enabled = false;
    ServerRegionCounts regions;
    std::array<ServerStageSummary, kServerStageCount> stages{};

    [[nodiscard]] const ServerStageSummary& operator[](ServerStage stage) const {
        return stages[static_cast<std::size_t>(stage)];
    }
};

// Turns running stage totals into one sample per completed tick.
class ServerStageSampler {
public:
    explicit ServerStageSampler(std::size_t expected_ticks) {
        m_samples.reserve(expected_ticks);
    }

    void
    Record(const ServerStageMs& before, const ServerStageMs& after, const ServerStageWork& work) {
        ServerStageMs elapsed{};
        for (std::size_t i = 0; i < kServerStageCount; ++i) {
            elapsed[i] = std::max(0.0, after[i] - before[i]);
            m_work_total[i] += work[i];
            m_work_max[i] = std::max(m_work_max[i], work[i]);
        }
        m_samples.push_back(elapsed);
    }

    void Summarize(ServerStageTelemetry& out) const {
        out.ticks = m_samples.size();
        std::vector<double> sorted(m_samples.size());
        for (std::size_t i = 0; i < kServerStageCount; ++i) {
            auto& stage = out.stages[i];
            stage = {};
            stage.work_total = m_work_total[i];
            stage.work_max = m_work_max[i];
            for (std::size_t tick = 0; tick < m_samples.size(); ++tick) {
                sorted[tick] = m_samples[tick][i];
                stage.total_ms += sorted[tick];
            }
            std::sort(sorted.begin(), sorted.end());
            stage.p50_ms = NearestRank(sorted, 0.50);
            stage.p95_ms = NearestRank(sorted, 0.95);
            stage.p99_ms = NearestRank(sorted, 0.99);
            stage.max_ms = sorted.empty() ? 0.0 : sorted.back();
        }
    }

private:
    std::vector<ServerStageMs> m_samples;
    ServerStageWork m_work_total{};
    ServerStageWork m_work_max{};
};

} // namespace Luminumbra::Server
