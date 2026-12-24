#pragma once

#include "app/CaveContent.h"

#include <functional>
#include <map>
#include <memory>
#include <set>
#include <tuple>
#include <vector>

namespace Luminumbra {
class JobSystem;
namespace Systems {
class SHIELD_WorldSystem;
}
} // namespace Luminumbra
namespace luminumbra::body {
struct PreparedCollisionView;
}

namespace Luminumbra::Client::App {

// The survey windows around the cave mouths near a point, nearest mouth first. The
// windows of one mouth depend only on the world.
[[nodiscard]] std::vector<IVec3> CaveMouthWindows(const Systems::SHIELD_WorldSystem& world,
                                                  Vec3 eye);

// Surveys the caves near the player, fits their dressing and publishes it to the
// presentation. Each Tick does at most one bounded step on the owner thread; the
// survey and the fit run on jobs. Render state only.
class CaveLive {
public:
    using Windows = std::function<std::vector<IVec3>(const Systems::SHIELD_WorldSystem&, Vec3)>;

    CaveLive();
    explicit CaveLive(Windows windows);
    ~CaveLive();
    CaveLive(CaveLive&&) noexcept;
    CaveLive& operator=(CaveLive&&) noexcept;
    CaveLive(const CaveLive&) = delete;
    CaveLive& operator=(const CaveLive&) = delete;

    // pack is the installed cave set, or null for the engine's own parts.
    void Tick(JobSystem& jobs,
              const Systems::SHIELD_WorldSystem& world,
              Vec3 eye,
              CavePresentation& presentation,
              const CaveSetPtr& pack);
    // The world was replaced or unloaded.
    void Reset();

private:
    struct Work;
    void Forget(IVec3 origin);
    Windows windows;
    std::unique_ptr<Work> work;
    CaveSetPtr engine;
};
} // namespace Luminumbra::Client::App
