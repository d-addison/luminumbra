#pragma once

#include "luminumbra_common/authoring/VariationSet.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::World {
struct BiomeDefinition;
struct EcotopeSample;
} // namespace Luminumbra::World

namespace Luminumbra::Client::AudioModel {

// Owned by one world presentation. Only accepted one-shots advance a pool's history.
struct SoundscapeState {
    double seconds = 0;
    std::uint64_t attempt = 0;
    float activity = 1.0f;
    std::map<std::string, std::vector<std::string>> recent;
    // Calls that must not come from nowhere now, because the animal itself is close and warns.
    std::vector<std::string> silenced;
};

struct AmbientShot {
    std::uint64_t attempt;
    int x, z;
    std::string event;
    bool operator==(const AmbientShot&) const = default;
};

class Soundscape {
public:
    // Resolve a kit part through its PartSounds entry, or a bank key directly.
    // An empty event rejects the sidecar before any pool is installed.
    using ResolveEvent = std::function<std::string(const std::string&)>;
    static Soundscape
    Load(std::string_view document, std::string_view kitId, const ResolveEvent& resolve);

    // Default host channels for vegetated ground, wet margins and exposed ground.
    [[nodiscard]] static World::EcotopeSample Habitat(std::uint8_t biome, float cover, float river);

    using Sampler = std::function<World::EcotopeSample(int, int)>;
    struct Listener {
        float x, z, nightFactor;
    };
    [[nodiscard]] std::vector<AmbientShot> Advance(SoundscapeState& state,
                                                   std::uint64_t seed,
                                                   double dt,
                                                   Listener listener,
                                                   std::span<const World::BiomeDefinition> biomes,
                                                   const Sampler& sample) const;

private:
    struct Pool {
        Authoring::VariationSet events;
        std::size_t window{};
        [[nodiscard]] std::string Pick(std::uint64_t seed, std::vector<std::string>& recent) const;
    };
    struct Profile {
        std::string pool;
        std::size_t channel;
        double day, night;
    };
    std::map<std::string, Pool> pools;
    std::map<std::string, Profile> profiles;
};

} // namespace Luminumbra::Client::AudioModel
