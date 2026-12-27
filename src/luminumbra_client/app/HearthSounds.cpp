#include "app/HearthSounds.h"

#include "audio/WorldSounds.h"

#include <algorithm>
#include <cstdint>

namespace Luminumbra::Client::App {
namespace {

using Components::FuelBedState;

constexpr float kMilli = 1000.0f;
constexpr float kSoaked = 1'000'000.0f; // FuelLog::moisture counts in millionths.
constexpr float kCmPerM = 100.0f;

// Water or a hand put the fire out while there was wood left. Otherwise it burnt down.
bool PutOut(const Components::FuelBedComponent& bed, FuelBedState state) {
    return state == FuelBedState::Wet || std::ranges::any_of(bed.slots, [](const auto& slot) {
               return slot.log.fuel > 0 && slot.fire == Components::FuelLogFire::Smothered;
           });
}

Audio::FirePhase PhaseOf(const Components::FuelBedComponent& bed, FuelBedState state) {
    if (state == FuelBedState::Burning)
        return Audio::FirePhase::Burning;
    const bool burned = state == FuelBedState::Embers || state == FuelBedState::BurntOut;
    return burned && !PutOut(bed, state) ? Audio::FirePhase::Burnt : Audio::FirePhase::Unburnt;
}

} // namespace

std::vector<Audio::FireSource> HearthFires(std::span<const world::Hearth> hearths) {
    std::vector<Audio::FireSource> fires;
    fires.reserve(hearths.size());
    for (const auto& hearth : hearths) {
        const auto read = world::Hearths::Rules().Read(hearth.bed);
        std::uint32_t wettest = 0;
        for (const auto& slot : hearth.bed.slots)
            if (slot.log.fuel > 0)
                wettest = std::max(wettest, slot.log.moisture);
        // The host measured the rain and the open sky above this bed: the rain the fire feels is
        // what falls on it through that sky, and what the hearth sounds like follows its bed.
        const float rain = static_cast<float>(hearth.weather.rain_milli) / kMilli *
                           static_cast<float>(hearth.weather.sky_open_milli) / kMilli;
        fires.push_back({.key = hearth.id,
                         .position = hearth.Position(),
                         .phase = PhaseOf(hearth.bed, read.state),
                         .fuel = static_cast<float>(read.burning_logs) /
                                 static_cast<float>(hearth.bed.slots.size()),
                         .moisture = std::max(static_cast<float>(wettest) / kSoaked, rain),
                         .embers = static_cast<float>(read.ember_milli) / kMilli,
                         .heat = static_cast<float>(read.heat_milli) / kMilli,
                         .wind_mps = static_cast<float>(hearth.weather.wind_cm_s) / kCmPerM,
                         .weathered = true});
    }
    return fires;
}

} // namespace Luminumbra::Client::App
