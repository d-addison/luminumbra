#pragma once

#include "PerfLeverSwitches.h"

#include <chrono>
#include <cstdint>
#include <functional>

namespace Luminumbra::Rendering {
namespace Rhi {
struct CasterDraw;
}

// One synchronous QA render on the GL thread. No process environment mutation,
// timing queries or changes to other render threads during a comparison.
struct PerfLeverProbe {
    enum class Pass : std::size_t {
        GBuffer,
        Water,
        OpaqueSnapshot,
        SkyView,
        Count
    };
    static constexpr auto names =
        std::array{"gbuffer", "water", "opaque_snapshot", "sky_view_refresh"};
    static_assert(names.size() == static_cast<std::size_t>(Pass::Count));

    using Queries = std::array<std::uint32_t, 2 + 2 * names.size()>;
    using Stamp = void (*)(std::uint32_t);

    PerfLeverProbe(const PerfLeverSwitches& selected, const Queries& ids, Stamp timestamp)
        : switches(selected)
        , queries(ids)
        , stamp(timestamp)
        , previous(current) {
        current = this;
    }
    ~PerfLeverProbe() {
        current = previous;
    }
    PerfLeverProbe(const PerfLeverProbe&) = delete;
    PerfLeverProbe& operator=(const PerfLeverProbe&) = delete;

    static inline thread_local PerfLeverProbe* current = nullptr;
    const PerfLeverSwitches& switches;
    const Queries& queries;
    Stamp stamp;
    Pass active = Pass::Count;
    std::array<unsigned, names.size()> calls{};
    std::array<double, names.size()> cpu_ms{};

    // Count completed work at the consumer, independently of the requested switches.
    std::size_t prop_population = 0, prop_candidates = 0, prop_cells = 0;
    std::size_t vulkan_material_view_builds = 0;
    std::size_t tree_caster_regions = 0, bush_caster_regions = 0;
    unsigned caustics_draws = 0, opaque_copies = 0;
    // The timing sweep fixes a dry scene. Pixel comparisons can retain live water.
    bool dry_water = true;
    unsigned sky_submitted = 0, sky_adopted = 0, sky_synchronous = 0;

    // The instance span is valid only during the callback.
    std::function<void(int cascade, const Rhi::CasterDraw&)> held_caster_submitted;

    class Interval {
    public:
        explicit Interval(Pass pass)
            : probe(current)
            , index(static_cast<std::size_t>(pass)) {
            if (probe) {
                probe->active = pass;
                probe->stamp(probe->queries[2 + 2 * index]);
                start = Clock::now();
            }
        }
        ~Interval() {
            if (probe) {
                probe->cpu_ms[index] =
                    std::chrono::duration<double, std::milli>(Clock::now() - start).count();
                probe->stamp(probe->queries[3 + 2 * index]);
                ++probe->calls[index];
                probe->active = Pass::Count;
            }
        }
        Interval(const Interval&) = delete;
        Interval& operator=(const Interval&) = delete;

    private:
        using Clock = std::chrono::steady_clock;
        PerfLeverProbe* probe;
        std::size_t index;
        Clock::time_point start;
    };

private:
    PerfLeverProbe* previous;
};

} // namespace Luminumbra::Rendering
