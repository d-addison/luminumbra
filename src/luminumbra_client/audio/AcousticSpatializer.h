#pragma once

// Places sounds in the world: measured head filters on headphones, panning on
// loudspeakers, terrain between source and listener, and the reverb of the space
// the listener is in (#2435, #86, #88).
//
// UpdateScene copies changed terrain and hands work to two threads: one finds how
// each sound reaches the listener, one traces reverb. The audio thread reads their
// latest finished results without waiting. Presentation only: nothing here feeds
// back into the simulation.

#include "AcousticGrid.h"
#include "AcousticPaths.h"
#include "Spatializer.h"
#include "SteamAudioBackend.h"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace Luminumbra::Client::Audio {

struct AcousticSpatializerConfig {
    SteamAudioConfig steam{};
    bool use_steam_audio = true;
    float reverb_gain = 1.0f;
    // False does all work inside UpdateScene, for tests and offline rendering.
    bool threaded = true;
    // Reverb is traced again after the listener moved this far, or terrain changed.
    float retrace_m = 0.5f;
    float min_retrace_s = 0.2f;
};

class AcousticSpatializer final : public ISpatializer {
public:
    // `terrain` may be null: then everything is in the open. Only UpdateScene calls it.
    AcousticSpatializer(std::unique_ptr<IAcousticTerrain> terrain,
                        const AcousticSurfaces& surfaces,
                        AcousticSpatializerConfig config = {});
    ~AcousticSpatializer() override;

    // Without Steam Audio or its filter file this still succeeds, with panning and a
    // simpler reverb. `head_filters` tells which one is running.
    [[nodiscard]] bool Prepare() override;
    [[nodiscard]] bool head_filters() const;
    [[nodiscard]] bool HasHeadphoneMode() const noexcept override {
        return head_filters();
    }

    void UpdateScene(const ListenerPose& listener,
                     std::span<const SpatialSceneSource> sources) override;

    void BeginBlock(const SpatialBlock& block) noexcept override;
    void StartVoice(std::size_t slot) noexcept override;
    void RenderVoice(const SpatialVoice& voice, MonoBlock samples, StereoMix mix) noexcept override;
    void EndBlock(StereoMix mix) noexcept override;

    // Control thread, for tests and diagnostics.
    struct Stats {
        std::uint64_t solves = 0;
        std::uint64_t traces = 0;
        std::size_t brick_fills = 0; // In the last UpdateScene.
    };
    [[nodiscard]] Stats stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace Luminumbra::Client::Audio
