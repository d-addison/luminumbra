#include "Soundscape.h"

#include "luminumbra_common/authoring/KitJson.h"
#include "luminumbra_common/core/DeterministicRng.h"
#include "luminumbra_common/world/Ecotope.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <stdexcept>
#include <utility>

namespace Luminumbra::Client::AudioModel {
using luminumbra::core::DeterministicRng;

Soundscape Soundscape::Load(std::string_view document,
                            std::string_view kitId,
                            const ResolveEvent& resolve) try {
    using namespace Authoring::KitJson;
    const auto data = Parse(document);
    Fields(data, {"variations", "no_repeat", "biomes"});
    std::map<std::string, std::string> events;
    const auto variations = Authoring::LoadVariationSets(
        data.at("variations").dump(), kitId, [&](const std::string& part) {
            return !events.try_emplace(part, resolve(part)).first->second.empty();
        });

    Soundscape result;
    const auto& windows = data.at("no_repeat");
    Require(windows.is_object() && windows.size() == variations.soundscape.size(),
            "expected one window per soundscape binding");
    for (const auto& [name, set] : variations.soundscape) {
        Pool pool;
        pool.events = *set;
        std::set<std::string> enabled;
        for (auto& entry : pool.events.pool) {
            entry.part = events.at(entry.part);
            if (entry.weight > 0)
                enabled.insert(entry.part);
        }
        const auto& count = windows.at(name);
        Require(count.is_number_unsigned() && count.get<std::uint64_t>() < enabled.size(),
                "no-repeat window needs more distinct enabled events in " + name);
        pool.window = count.get<std::size_t>();
        result.pools.emplace(name, std::move(pool));
    }

    const auto& rows = data.at("biomes");
    Require(rows.is_object() && !rows.empty(), "expected soundscape biomes");
    for (const auto& [name, row] : rows.items()) {
        Fields(row, {"pool", "channel", "day", "night"});
        const auto pool = Id(row, "pool");
        Require(Identifier(name) && result.pools.contains(pool),
                "invalid soundscape biome " + name);
        const auto& channel = row.at("channel");
        Require(channel.is_number_unsigned() &&
                    channel.get<std::uint64_t>() < World::EcotopeSample{}.weights.size(),
                "invalid soundscape channel");
        result.profiles.emplace(name,
                                Profile{pool,
                                        channel.get<std::size_t>(),
                                        Number(row.at("day"), 0, 1, "day density"),
                                        Number(row.at("night"), 0, 1, "night density")});
    }
    return result;
} catch (const Authoring::KitJson::Json::exception& error) {
    throw std::invalid_argument(error.what());
}

std::string Soundscape::Pool::Pick(std::uint64_t seed, std::vector<std::string>& recent) const {
    // Keep the variation-set draw and file order. Renormalize only eligible mass so even
    // an overwhelmingly heavy recent call cannot exhaust a retry budget.
    const auto eligible = [&](const Authoring::VariationPart& entry) {
        return entry.weight > 0 &&
               std::find(recent.begin(), recent.end(), entry.part) == recent.end();
    };
    std::string event;
    if (recent.empty()) {
        event = events.select(seed).part;
    } else {
        double total = 0;
        for (const auto& entry : events.pool)
            if (eligible(entry))
                total += entry.weight;
        const double draw = static_cast<double>(DeterministicRng::mix(seed) >> 11) * 0x1p-53;
        double cumulative = 0;
        for (const auto& entry : events.pool) {
            if (eligible(entry)) {
                cumulative += entry.weight;
                if (draw < cumulative / total) {
                    event = entry.part;
                    break;
                }
            }
        }
    }
    if (window > 0) {
        if (recent.size() == window)
            recent.erase(recent.begin());
        recent.push_back(event);
    }
    return event;
}

World::EcotopeSample Soundscape::Habitat(std::uint8_t biome, float cover, float river) {
    const auto encode = [](float weight) {
        return static_cast<std::uint8_t>(std::lround(std::clamp(weight, 0.f, 1.f) * 255.f));
    };
    World::EcotopeSample local;
    local.biome = biome;
    local.weights[0] = encode(cover * (1.f - river));
    local.weights[1] = encode(std::max(cover, river));
    local.weights[2] = encode((1.f - cover) * (1.f - river));
    return local;
}

std::vector<AmbientShot> Soundscape::Advance(SoundscapeState& state,
                                             std::uint64_t seed,
                                             double dt,
                                             Listener listener,
                                             std::span<const World::BiomeDefinition> biomes,
                                             const Sampler& sample) const {
    std::vector<AmbientShot> shots;
    const auto [x, z, nightFactor] = listener;
    // Bound offline batches too. The live host submits one frame at a time.
    if (!(state.activity >= 0.0f && state.activity <= 1.0f) || profiles.empty() || !sample ||
        !(dt > 0 && dt <= 86400) || !std::isfinite(nightFactor) ||
        !(std::abs(x) <= 32'000'000.f && std::abs(z) <= 32'000'000.f))
        return shots;

    // Sample a 2 m square centre at least a few metres away. Each opportunity has its
    // own stream so a silent patch cannot move subsequent candidates.
    constexpr double interval = 4;
    state.seconds += dt;
    // One irregularly timed opportunity in each window. After a draw, seconds is
    // relative to the start of the next window, so splitting a frame changes nothing.
    const auto offset = [&] {
        const auto bits = DeterministicRng::mix(seed ^ (state.attempt + 1));
        return 1.0 + 2.0 * static_cast<double>(bits >> 11) * 0x1p-53;
    };
    while (state.seconds >= offset()) {
        state.seconds -= interval;
        auto rng = DeterministicRng::for_module(seed, "audio", "soundscape", 0, ++state.attempt);
        int dx = 4 + static_cast<int>(rng.next_u64() % 9);
        int dz = static_cast<int>(rng.next_u64() % 17) - 8;
        if (rng.next_unit() < .5f)
            dx = -dx;
        if (rng.next_unit() < .5f)
            std::swap(dx, dz);
        const int sx = 2 * (static_cast<int>(std::floor(x / 2)) + dx) + 1;
        const int sz = 2 * (static_cast<int>(std::floor(z / 2)) + dz) + 1;
        const auto local = sample(sx, sz);
        const auto biome = std::find_if(
            biomes.begin(), biomes.end(), [&](const auto& row) { return row.id == local.biome; });
        if (biome == biomes.end())
            continue;
        const auto found = profiles.find(biome->name);
        if (found == profiles.end())
            continue;
        const auto& profile = found->second;
        const double density = std::lerp(
            profile.day, profile.night, std::clamp(static_cast<double>(nightFactor), 0., 1.));
        if (rng.next_unit() >= density * local.weights.at(profile.channel) / 255. * state.activity)
            continue;
        const auto& pool = pools.at(profile.pool);
        auto event = pool.Pick(rng.next_u64(), state.recent[profile.pool]);
        if (std::ranges::find(state.silenced, event) == state.silenced.end())
            shots.push_back({state.attempt, sx, sz, std::move(event)});
    }
    return shots;
}

} // namespace Luminumbra::Client::AudioModel
