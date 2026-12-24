#include <luminumbra/engine/EngineHost.h>

#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/systems/WeatherSystem.h"
#include "luminumbra_common/systems/WindFieldSystem.h"
#include "luminumbra_common/world/TerrainPresetLoader.h"

#include <bit>
#include <stdexcept>
#include <vector>

namespace luminumbra::engine {
namespace {

constexpr int kMaxRadius = 8;

std::uint64_t Fold(std::uint64_t hash, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8)
        hash = (hash ^ ((value >> shift) & 0xffu)) * 1099511628211ull;
    return hash;
}

auto LoadPreset(const EngineConfig& config) {
    if (config.content_root.empty() || config.preset.empty())
        throw std::invalid_argument("Engine content root and preset are required");
    if (config.chunk_radius < 0 || config.chunk_radius > kMaxRadius)
        throw std::invalid_argument("Engine chunk radius is out of range");
    auto preset = Luminumbra::world::LoadTerrainPreset(
        config.preset,
        config.content_root,
        Luminumbra::world::WorldgenContentRoots{.structures = config.structures_folder});
    if (!preset.ok) {
        std::string message = "Cannot load preset";
        for (const auto& error : preset.errors)
            message += "\n" + error;
        throw std::invalid_argument(message);
    }
    return preset;
}

std::string ConfigHash(const EngineConfig& config) {
    auto systems = luminumbra::core::SystemConfig::Defaults();
    std::string error;
    if (!config.game_config.empty() && !systems.ApplyGamePackage(config.game_config, error))
        throw std::invalid_argument(error);
    return systems.ComputeConfigSubHash();
}

struct Jobs {
    Luminumbra::JobSystem system;
    Jobs() {
        system.startup(2);
    }
    ~Jobs() {
        system.shutdown();
    }
    Jobs(const Jobs&) = delete;
    Jobs& operator=(const Jobs&) = delete;
};

struct Physics {
    Luminumbra::Systems::PhysicsSystem system;
    Physics() {
        system.startup();
    }
    ~Physics() {
        system.shutdown();
    }
    Physics(const Physics&) = delete;
    Physics& operator=(const Physics&) = delete;
};

} // namespace

struct EngineHost::Impl {
    // Reverse destruction stops the services before physics and the worker pool.
    std::string config_hash;
    decltype(LoadPreset(EngineConfig{})) preset;
    Jobs jobs;
    Physics physics;
    Luminumbra::Systems::SHIELD_WorldSystem world;
    Luminumbra::Systems::WindFieldSystem wind;
    Luminumbra::Systems::WeatherSystem weather;
    std::size_t chunks = 0;
    std::uint64_t terrain = 14695981039346656037ull;
    std::uint64_t ticks = 0;

    explicit Impl(const EngineConfig& config)
        : config_hash(ConfigHash(config))
        , preset(LoadPreset(config))
        , world(&jobs.system, nullptr, preset.params, config.seed)
        , wind(config.seed)
        , weather(config.seed) {
        std::vector<Luminumbra::IVec3> coords;
        for (int x = -config.chunk_radius; x <= config.chunk_radius; ++x)
            for (int z = -config.chunk_radius; z <= config.chunk_radius; ++z)
                coords.emplace_back(x, 0, z);
        world.dispatch_generation_jobs(coords);
        world.wait_for_streaming_jobs();
        for (const auto& coord : coords) {
            const auto chunk = world.find_streamed_chunk(coord);
            if (!chunk || chunk->sdf_data.empty())
                continue;
            ++chunks;
            for (const float value : chunk->sdf_data)
                terrain = Fold(terrain, std::bit_cast<std::uint32_t>(value));
        }
        if (chunks != coords.size())
            throw std::runtime_error("Generated " + std::to_string(chunks) + " of " +
                                     std::to_string(coords.size()) + " chunks");
    }
};

EngineHost::EngineHost(const EngineConfig& config)
    : impl_(std::make_unique<Impl>(config)) {}

EngineHost::~EngineHost() = default;

void EngineHost::tick() {
    const Luminumbra::Vec3 anchor(8.0f);
    const auto next = impl_->ticks + 1;
    impl_->wind.Update(next, anchor);
    impl_->weather.Update(next, anchor, &impl_->wind);
    impl_->physics.system.update(1.0f / 60.0f);
    impl_->ticks = next;
}

std::uint64_t EngineHost::tick_count() const noexcept {
    return impl_->ticks;
}

EngineState EngineHost::state() const {
    return {impl_->preset.preset_content_hash,
            impl_->chunks,
            impl_->terrain,
            impl_->wind.ComputeWindSubHash(),
            impl_->weather.ComputeWeatherSubHash(),
            impl_->config_hash};
}

} // namespace luminumbra::engine
