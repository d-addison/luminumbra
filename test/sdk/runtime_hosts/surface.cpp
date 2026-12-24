#include "Host.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace {

// A host-owned scanline with the same moving pixel as the window sample.
struct Surface {
    std::array<std::uint8_t, 32> pixels{};
    std::size_t frames = 0;
    unsigned starts = 0;
    unsigned stops = 0;
    bool active = false;

    bool start() noexcept {
        ++starts;
        active = true;
        return true;
    }

    bool emit(std::uint64_t value) {
        constexpr auto positions = std::to_array<std::size_t>({1, 3, 6, 10});
        if (!active || frames >= positions.size() || value >= pixels.size()) {
            return false;
        }
        pixels.fill(0);
        pixels.at(static_cast<std::size_t>(value)) = 1;
        const auto expected = positions.at(frames);
        ++frames;
        return pixels.at(expected) == 1 && std::count(pixels.begin(), pixels.end(), 1) == 1;
    }

    void stop() noexcept {
        pixels.fill(0);
        active = false;
        ++stops;
    }
};

// A refused presenter must roll back its provider before startup returns.
bool CheckRollback(Surface& surface) {
    using namespace Luminumbra;
    struct Presenter {
        bool attempted = false;
        bool stopped = false;
    } presenter;
    ModuleRegistry modules;
    const ModuleDescriptor provider{
        "surface",
        {"pixels"},
        {},
        [](void* context) noexcept { return static_cast<Surface*>(context)->start(); },
        [](void* context) noexcept { static_cast<Surface*>(context)->stop(); },
        &surface};
    const ModuleDescriptor dependent{
        "presenter",
        {},
        {"pixels"},
        [](void* context) noexcept {
            static_cast<Presenter*>(context)->attempted = true;
            return false;
        },
        [](void* context) noexcept { static_cast<Presenter*>(context)->stopped = true; },
        &presenter};
    return modules.register_module(dependent) == ModuleResult::Ok &&
           modules.register_module(provider) == ModuleResult::Ok &&
           modules.startup() == ModuleResult::StartupFailed && !modules.running() &&
           presenter.attempted && !presenter.stopped && !surface.active && surface.starts == 1 &&
           surface.stops == 1 && surface.frames == 0;
}

} // namespace

int main() {
    Surface surface;
    if (!CheckRollback(surface)) {
        return 5;
    }
    const int result = fixture::RunHost(surface);
    if (surface.active || surface.starts != 2 || surface.stops != 2 || surface.frames != 4) {
        return 6;
    }
    return result;
}
