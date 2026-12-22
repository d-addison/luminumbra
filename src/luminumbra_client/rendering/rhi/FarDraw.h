#pragma once

#include "../FarWorldSelection.h"
#include "FarUpload.h"
#include "GraphicsDevice.h"

namespace Luminumbra::Rendering {
class FarVolumeGpuDriver;

namespace Rhi {
std::unique_ptr<FarVolumeGpuDriver> make_far_volume_driver();

struct FarRegionDraw {
    HistoryClass history_class;
    ParameterWriter identity;
};

// Legacy terrain inherits the bound G-buffer program and targets. The caller
// selects the visible regions and emits water last, under its own marker.
class FarRegionPass {
public:
    explicit FarRegionPass(ProgramHandle program, float inner_radius);
    ~FarRegionPass();
    FarRegionPass(const FarRegionPass&) = delete;
    FarRegionPass& operator=(const FarRegionPass&) = delete;
    void draw(const FarRegionMesh& mesh, u32 count, FarRegionDraw command) const;

private:
    ProgramHandle program_;
};

// Fixed parameter slots for one linked generation, shared by the ordinary,
// diagnostic and ladder variants. No location lookup on tile submission.
class FarParameters {
public:
    void CacheLocations(ProgramHandle program) noexcept;
    void Reset() noexcept;
    void Begin() noexcept;
    void UseInstanceOrigin(bool enabled) noexcept;
    bool Prepare(const FarWorldDrawCommand& command) noexcept;
    bool SupportsRecords() const noexcept;

private:
    ProgramHandle program_;
    int ladder_ = -1, bias_ = -1, near_ = -1, far_ = -1, instance_ = -1;
    int outer_ = -1, edge_ = -1, arrival_ = -1, finer_outer_ = -1, children_ = -1;
    int chunk_ = -1, remainder_ = -1, count_ = -1, relative_ = -1, world_ = -1;
    int records_ = -1;
    bool first_ = true, using_records_ = false;
    float tier_edge_ = 0;
};
} // namespace Rhi
} // namespace Luminumbra::Rendering
