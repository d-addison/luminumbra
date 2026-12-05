#pragma once

#include "debug/DebugCamera.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"

#include <array>
#include <atomic>
#include <memory>
#include <optional>

namespace Luminumbra::Client::App {

struct BackgroundWorldScan {
    const void* world = nullptr; // identity guard: consume only for the world scanned
    Luminumbra::Systems::SHIELD_WorldSystem::SurfaceBreakInfo doline;
    float doline_surface_h = 0.0f;
    std::optional<Luminumbra::Debug::DebugCamPose> hero;
    std::array<std::optional<glm::vec3>, 25> anchor_caves; // one slot per anchor (disjoint writes)
};

// The world owner serializes claims, result consumption and teardown. Only the
// claim is atomic so it can also be observed while teardown waits for readers.
struct BackgroundWorldScanState {
    std::shared_ptr<BackgroundWorldScan> scan; // null = idle/consumed
    Luminumbra::JobHandle handle;
    std::atomic<bool> dispatched{false};

    bool TryClaimDispatch();
};

BackgroundWorldScanState& GetBackgroundWorldScanState();

// Finish readers but retain the claim and results for the still-live world.
void WaitForBackgroundWorldScan(BackgroundWorldScanState& state, Luminumbra::JobSystem& jobs);
// TEARDOWN CONTRACT: jobs hold a raw SHIELD_WorldSystem*. Wait before releasing
// results and re-arming the claim for the next world.
void DrainBackgroundWorldScan(BackgroundWorldScanState& state, Luminumbra::JobSystem& jobs);

void WaitForBackgroundWorldScan(Luminumbra::JobSystem& jobs);
void DrainBackgroundWorldScan(Luminumbra::JobSystem& jobs);

} // namespace Luminumbra::Client::App
