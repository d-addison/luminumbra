#pragma once

#include "luminumbra_common/world/CaveRoute.h"

#include <array>
#include <cstdint>
#include <luminumbra/rendering/StaticScene.h>
#include <map>
#include <memory>
#include <nlohmann/json_fwd.hpp>
#include <string>
#include <string_view>

namespace Luminumbra::Client::PropAudio {
struct PartSound;
}

namespace Luminumbra::Client::App {
struct WorldContentKit;
struct CaveDressing;
using CaveDraws = std::shared_ptr<const Rendering::StaticDrawSnapshot>;
inline constexpr std::size_t kVisibleCaveClusters = 32;

// Immutable compiler outputs keyed by kit GLB, and material audio keyed by part.
struct CaveAssets {
    std::map<std::string, CaveDraws> models;
    std::uint64_t soundRevision = 0;
    std::map<std::string, std::shared_ptr<const PropAudio::PartSound>> sounds;
};

// Worker-safe. Throws invalid_argument on a broken join, frame or clearance.
// No resources are published until the owner validates the survey again.
std::shared_ptr<const CaveDressing> FitCaveDressing(std::shared_ptr<const World::CaveRoute> route,
                                                    const WorldContentKit& kit,
                                                    const CaveAssets& assets,
                                                    const nlohmann::json& bank,
                                                    std::string_view manifest);

struct CaveBed {
    std::array<std::string, 2> events;
    Vec3 point{};
    float gain = 0;
};

// The world kit's draws followed by the cave draws. Either may be null.
[[nodiscard]] inline CaveDraws AppendCaveDraws(CaveDraws world, const CaveDraws& cave) {
    if (!cave)
        return world;
    if (!world)
        return cave;
    auto combined = std::make_shared<Rendering::StaticDrawSnapshot>(*world);
    combined->draws.insert(combined->draws.end(), cave->draws.begin(), cave->draws.end());
    return combined;
}

// One world presentation. A null fitted snapshot is the default (disabled).
// Use independent ambient handles so a shared recording cannot stop a biome bed.
struct CavePresentation {
    std::shared_ptr<const CaveDressing> fitted;
    std::array<std::uint64_t, 2> handles{};
    CaveBed playing;
    bool drawn = false; // The renderer accepted this frame's cave draws.

    template<class Audio>
    void Silence(Audio& audio) {
        for (auto& handle : handles) {
            if (handle)
                audio.StopEvent(handle);
            handle = 0;
        }
        playing = {};
    }

    // Drops the opening until a fresh fit arrives: its world was replaced or
    // the renderer refused its draws.
    template<class Audio>
    void Retire(Audio& audio) {
        fitted.reset();
        Silence(audio);
    }

    template<class Audio>
    CaveDraws Frame(const Systems::SHIELD_WorldSystem* world,
                    Audio& audio,
                    Vec3 eye,
                    double seconds,
                    std::size_t lod = 0) {
        CaveBed next;
        auto draws = Snapshot(world, eye, seconds, lod, next);
        if (playing.events != next.events || playing.point != next.point ||
            (playing.gain > 0 && next.gain <= 0))
            Silence(audio);
        if (next.gain > 0) {
            for (std::size_t i = 0; i < handles.size(); ++i) {
                const auto handle =
                    audio.UpdateBiomeLoop(next.events[i], handles[i], next.point, next.gain);
                if (!handle && handles[i])
                    audio.StopEvent(handles[i]);
                handles[i] = handle;
            }
        }
        playing = next;
        return draws;
    }

private:
    CaveDraws Snapshot(const Systems::SHIELD_WorldSystem* world,
                       Vec3 eye,
                       double seconds,
                       std::size_t lod,
                       CaveBed& bed);
    std::uint64_t revision = 0;
};
} // namespace Luminumbra::Client::App
