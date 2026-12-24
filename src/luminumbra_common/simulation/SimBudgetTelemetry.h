#pragma once

#include "SimWorkCounters.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>
#include <vector>

namespace luminumbra::simulation {

// Observational only. Never serialize into a save, simulation hash or LREC1 checkpoint.
// Stage identities and work units are declared in docs/sim-budget-telemetry.md.
enum class SimBudgetStage : std::uint8_t {
    ServerPhysics,
    Animation,
    Instinct,
    Perception,
    Scent,
    Locomotion,
    Creatures,
    Wind,
    Weather,
    WindWeather,
    Aether,
    Energy,
    Irrigation,
    Soil,
    Plants,
    Pollination,
    Disease,
    Crops,
    Fire,
    Grazing,
    Lifespan,
    Alarm,
    Decay,
    Circadian,
    Territory,
    Packs,
    Migration,
    Events,
    ServerStreaming,
    ServerWater,
    Count
};

inline constexpr std::array<std::string_view, static_cast<std::size_t>(SimBudgetStage::Count)>
    kSimBudgetStageNames = {"server_physics",
                            "animation",
                            "instinct",
                            "perception",
                            "scent",
                            "locomotion",
                            "creatures",
                            "wind",
                            "weather",
                            "wind_weather",
                            "aether",
                            "energy",
                            "irrigation",
                            "soil",
                            "plants",
                            "pollination",
                            "disease",
                            "crops",
                            "fire",
                            "grazing",
                            "lifespan",
                            "alarm",
                            "decay",
                            "circadian",
                            "territory",
                            "packs",
                            "migration",
                            "events",
                            "server_streaming",
                            "server_water"};

// Region-system phases that run between the ordered stages above. Kept apart from them so the
// frozen stage order never changes and no duration is counted twice.
enum class SimRegionStage : std::uint8_t {
    RegionSchedule,
    FieldPages,
    RegionalWater,
    Count
};
inline constexpr std::array<std::string_view, static_cast<std::size_t>(SimRegionStage::Count)>
    kSimRegionStageNames{"region_schedule", "field_pages", "regional_water"};

// Current CPU payload and high-water mark at completed tick boundaries.
enum class SimResidency : std::uint8_t {
    StreamedSdf,
    StreamedHeightmap,
    StreamedMesh,
    Count
};
inline constexpr std::array<std::string_view, static_cast<std::size_t>(SimResidency::Count)>
    kSimResidencyNames{"streamed_sdf", "streamed_heightmap", "streamed_mesh"};

struct SimResidencyStats {
    std::uint64_t resident_bytes = 0;
    std::uint64_t peak_bytes = 0;
    std::uint64_t count = 0;
    bool observed = false;
    bool operator==(const SimResidencyStats&) const = default;
};

struct SimBudgetSample {
    std::uint64_t tick = 0;
    std::uint64_t work = 0;
    double duration_ms = 0.0;
};

struct SimBudgetSummary {
    std::uint64_t work_total = 0;
    std::size_t samples = 0;
    double p50_ms = 0.0;
    double p95_ms = 0.0;
    double p99_ms = 0.0;
    double max_ms = 0.0;
};

class SimBudgetTelemetry {
public:
    using Samples = std::array<std::vector<SimBudgetSample>, kSimBudgetStageNames.size()>;

    void SetEnabled(bool enabled) {
        enabled_ = enabled;
        Clear();
    }
    [[nodiscard]] bool Enabled() const {
        return enabled_;
    }
    void Clear() {
        order_.clear();
        for (auto& stage : samples_)
            stage.clear();
        for (auto& counter : work_items_)
            counter.clear();
        for (auto& stage : region_samples_)
            stage.clear();
        residency_ = {};
    }
    [[nodiscard]] const Samples& SamplesByStage() const {
        return samples_;
    }

    // First completion of each stage on the latest observed tick.
    [[nodiscard]] const auto& StageOrder() const {
        return order_;
    }

    void Record(SimBudgetStage stage, std::uint64_t tick, std::uint64_t work, double duration_ms) {
        if (!enabled_)
            return;
        auto& samples = samples_[static_cast<std::size_t>(stage)];
        // Resume can revisit a stage within one host tick. Measure the whole opportunity.
        if (!samples.empty() && samples.back().tick == tick) {
            AddWork(samples.back().work, work);
            samples.back().duration_ms += duration_ms;
        } else {
            if (order_tick_ != tick) {
                order_.clear();
                order_tick_ = tick;
            }
            order_.push_back(stage);
            samples.push_back({tick, work, duration_ms});
        }
    }

    void RecordWork(SimWork counter, std::uint64_t tick, std::uint64_t work) {
        if (!enabled_)
            return;
        auto& samples = work_items_[static_cast<std::size_t>(counter)];
        if (!samples.empty() && samples.back().tick == tick)
            AddWork(samples.back().work, work);
        else
            samples.push_back({tick, work});
    }
    [[nodiscard]] const auto& WorkItems() const {
        return work_items_;
    }

    void
    RecordRegion(SimRegionStage stage, std::uint64_t tick, std::uint64_t work, double duration_ms) {
        if (!enabled_)
            return;
        auto& samples = region_samples_[static_cast<std::size_t>(stage)];
        if (!samples.empty() && samples.back().tick == tick) {
            AddWork(samples.back().work, work);
            samples.back().duration_ms += duration_ms;
        } else {
            samples.push_back({tick, work, duration_ms});
        }
    }
    [[nodiscard]] const auto& RegionSamples() const {
        return region_samples_;
    }

    // Runs one region phase and records it. `count` executes only when enabled, after the timer
    // stops, because a phase's work is known only once it has run.
    template<typename Run, typename Count>
    void MeasureRegion(SimRegionStage stage, std::uint64_t tick, Run run, Count count) {
        if (!enabled_) {
            run();
            return;
        }
        const auto start = std::chrono::steady_clock::now();
        run();
        const double elapsed =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                .count();
        RecordRegion(stage, tick, count(), elapsed);
    }

    void RecordResidency(SimResidency cls, std::uint64_t bytes, std::uint64_t count) {
        if (!enabled_)
            return;
        auto& stats = residency_[static_cast<std::size_t>(cls)];
        stats = {bytes, std::max(stats.peak_bytes, bytes), count, true};
    }
    [[nodiscard]] const auto& Residency() const {
        return residency_;
    }

    // Deliberately excludes all wall-clock values, including in replay validation.
    [[nodiscard]] bool WorkMatches(const SimBudgetTelemetry& other) const {
        if (work_items_ != other.work_items_ || residency_ != other.residency_)
            return false;
        const auto same_work = [](const auto& left_stages, const auto& right_stages) {
            for (std::size_t stage = 0; stage < left_stages.size(); ++stage) {
                const auto& left = left_stages[stage];
                const auto& right = right_stages[stage];
                if (left.size() != right.size())
                    return false;
                for (std::size_t i = 0; i < left.size(); ++i)
                    if (left[i].tick != right[i].tick || left[i].work != right[i].work)
                        return false;
            }
            return true;
        };
        return same_work(samples_, other.samples_) &&
               same_work(region_samples_, other.region_samples_);
    }

    [[nodiscard]] SimBudgetSummary Summarize(SimBudgetStage stage) const {
        return Summarize(samples_[static_cast<std::size_t>(stage)]);
    }
    [[nodiscard]] SimBudgetSummary Summarize(SimRegionStage stage) const {
        return Summarize(region_samples_[static_cast<std::size_t>(stage)]);
    }
    [[nodiscard]] static SimBudgetSummary Summarize(const std::vector<SimBudgetSample>& samples) {
        SimBudgetSummary result;
        std::vector<double> durations;
        durations.reserve(samples.size());
        for (const auto& sample : samples) {
            AddWork(result.work_total, sample.work);
            durations.push_back(sample.duration_ms);
        }
        result.samples = samples.size();
        if (samples.empty())
            return result;
        std::sort(durations.begin(), durations.end());
        // tools/perf/perf.py: linear interpolation at (n - 1) * fraction. The form
        // lower + (upper - lower) * weight is exact for equal neighbours, and the clamp keeps
        // every percentile inside its neighbours, so p50 <= p95 <= p99 <= maximum always holds
        // (lower * (1 - weight) + upper * weight can round one ulp above an equal pair).
        const auto percentile = [&durations](double fraction) {
            const double position = static_cast<double>(durations.size() - 1) * fraction;
            const auto lower = static_cast<std::size_t>(std::floor(position));
            const auto upper = static_cast<std::size_t>(std::ceil(position));
            const double weight = position - static_cast<double>(lower);
            const double low = durations[lower];
            const double high = durations[upper];
            return std::clamp(low + (high - low) * weight, low, high);
        };
        result.p50_ms = percentile(0.50);
        result.p95_ms = percentile(0.95);
        result.p99_ms = percentile(0.99);
        result.max_ms = durations.back();
        return result;
    }

    // A cursor measures the existing ordered stages without changing their scopes.
    // Count callbacks execute only when enabled, before the stage's timer starts.
    class TickScope {
    public:
        TickScope(SimBudgetTelemetry& telemetry, std::uint64_t tick)
            : telemetry_(telemetry.Enabled() ? &telemetry : nullptr)
            , tick_(tick) {}
        TickScope(const TickScope&) = delete;
        TickScope& operator=(const TickScope&) = delete;
        ~TickScope() {
            Finish();
        }

        template<typename Counter>
        void Next(SimBudgetStage stage, Counter count) {
            if (!telemetry_)
                return;
            Finish();
            stage_ = stage;
            work_ = count();
            start_ = std::chrono::steady_clock::now();
            active_ = true;
        }
        void Finish() {
            if (!active_)
                return;
            const double elapsed =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start_)
                    .count();
            telemetry_->Record(stage_, tick_, work_, elapsed);
            active_ = false;
        }

    private:
        SimBudgetTelemetry* telemetry_;
        std::uint64_t tick_;
        SimBudgetStage stage_ = SimBudgetStage::Animation;
        std::uint64_t work_ = 0;
        std::chrono::steady_clock::time_point start_{};
        bool active_ = false;
    };

private:
    // A wrapped total could otherwise pass a lower cap.
    static void AddWork(std::uint64_t& total, std::uint64_t work) {
        total += std::min(work, std::numeric_limits<std::uint64_t>::max() - total);
    }

    bool enabled_ = false;
    std::array<SimResidencyStats, kSimResidencyNames.size()> residency_{};
    std::uint64_t order_tick_ = 0;
    std::vector<SimBudgetStage> order_;
    Samples samples_;
    std::array<std::vector<SimBudgetSample>, kSimRegionStageNames.size()> region_samples_;
    // Finite captures only, with the same lifetime/reset policy as stage traces.
    std::array<std::vector<SimWorkSample>, kSimWorkNames.size()> work_items_;
};

} // namespace luminumbra::simulation
