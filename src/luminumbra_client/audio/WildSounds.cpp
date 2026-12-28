#include "audio/WildSounds.h"

#include "audio/WorldSoundDetail.h"

#include <string_view>

namespace Luminumbra::Client::Audio {
namespace {
using namespace Detail;

constexpr std::uint64_t kWildSalt = 0x61;
constexpr std::uint64_t kDripSalt = 0x64;

// Birds and insects are heard from a field around the listener and not from one animal.
constexpr float kFieldM = 25.0f;
constexpr float kTreetopM = 6.0f;
constexpr float kOverheadPart = 0.6f; // Of the field's reach, 50 degrees up.
constexpr float kOverheadUpM = 18.0f;
constexpr std::size_t kFieldPlaces = 5;
// Wind that silences birds and insects.
constexpr float kTooWindyMps = 14.0f;
constexpr float kRainQuiet = 0.35f;
constexpr float kFaintest = 0.02f;
constexpr float kNothingLeft = 0.98f;
constexpr float kFieldTurn = 0.7f; // Radians; keeps the fields off the axes.

constexpr float kDripPlaceOdds = 0.3f;
constexpr float kDripFastestS = 2.0f;
constexpr float kDripSlowestS = 9.0f;
constexpr float kEnclosedBelow = 0.4f;

float Ramp(float value, float from, float to) {
    return Unit((value - from) / (to - from));
}

} // namespace

std::vector<WorldSound> WildlifeSounds(const WildPlace& place) {
    std::vector<WorldSound> out;
    // Shelter muffles them little by little, and deep inside nothing is left.
    const float cover = CoverOf(place.openness);
    if (place.underwater || place.danger || cover >= kNothingLeft)
        return out;
    const float rain = Unit(place.weather.precipitation);
    const float warmth = Ramp(place.season, -0.8f, 0.0f);
    const float quiet = 1.0f - Ramp(place.weather.storm, 0.1f, 0.7f);
    const float calm = quiet *
                       (1.0f - Ramp(glm::length(place.weather.wind_mps), 4.0f, kTooWindyMps)) *
                       (1.0f - Ramp(rain, 0.05f, kRainQuiet));
    const float sun = std::isfinite(place.sun_height) ? place.sun_height : 1.0f;
    const auto field = [&](std::string_view event, std::uint64_t key, float strength, float up) {
        if (strength < kFaintest)
            return;
        for (std::size_t side = 0; side < kFieldPlaces; ++side) {
            // Some call from the trees overhead. With all of them level around the head, the
            // ears would hear a hollow, opposed band near one kilohertz.
            const bool above = side % 2 == 1;
            const glm::vec3 at = place.listener +
                                 OnCircle(side,
                                          kFieldPlaces,
                                          kFieldTurn * static_cast<float>(key),
                                          above ? kOverheadPart * kFieldM : kFieldM) +
                                 glm::vec3(0.0f, above ? kOverheadUpM : up, 0.0f);
            auto sound = Covered(Named(event, at, strength, rain), cover);
            sound.state.gain_db = -10.0f * std::log10(static_cast<float>(kFieldPlaces));
            out.push_back(Lasting(std::move(sound), Id(kWildSalt, key, side)));
        }
    };
    if (place.tree) {
        // Loudest around sunrise and sunset, and a few birds through the day.
        const float light = Ramp(sun, -0.12f, 0.02f) * (1.0f - 0.7f * Ramp(sun, 0.15f, 0.5f));
        field("birds_dawn", 1, light * calm * (0.3f + 0.7f * warmth), kTreetopM);
        field("insects_night", 2, (1.0f - Ramp(sun, -0.15f, -0.02f)) * calm * warmth, 0.5f);
    }
    if (place.shore) {
        // Frogs do not mind rain.
        const float dark = (1.0f - Ramp(sun, -0.15f, -0.02f)) * warmth * quiet;
        if (dark >= kFaintest)
            out.push_back(Lasting(Covered(Named("frogs_night", *place.shore, dark, rain), cover),
                                  Id(kWildSalt, 3)));
    }
    return out;
}

std::vector<WorldSound> CaveDrips::Frame(const WildPlace& place, float dt) {
    std::vector<WorldSound> out;
    if (std::isfinite(dt) && dt > 0.0f)
        m_clock += dt;
    if (!place.underground || place.underwater || place.openness >= kEnclosedBelow) {
        m_next.clear();
        return out;
    }
    std::map<std::uint64_t, double> next;
    const auto cell = [](float metres) {
        return static_cast<std::int64_t>(std::floor(metres / kCellM));
    };
    const std::int64_t level = cell(place.listener.y);
    for (int dx = -kReachCells; dx <= kReachCells; ++dx) {
        for (int dz = -kReachCells; dz <= kReachCells; ++dz) {
            const std::int64_t x = cell(place.listener.x) + dx;
            const std::int64_t z = cell(place.listener.z) + dz;
            const std::uint64_t key = Id(kDripSalt, x, level, z);
            if (Fraction(key) >= kDripPlaceOdds)
                continue;
            const float rhythm =
                kDripFastestS + (kDripSlowestS - kDripFastestS) * Fraction(Id(key, 1));
            const auto old = m_next.find(key);
            // A place that comes into reach is somewhere inside its rhythm.
            double due =
                old != m_next.end() ? old->second : m_clock + rhythm * Fraction(Id(key, 2));
            if (due <= m_clock) {
                const auto count = std::llround(due * 1000.0);
                const glm::vec3 at((static_cast<float>(x) + Fraction(Id(key, 3))) * kCellM,
                                   place.listener.y - 1.5f,
                                   (static_cast<float>(z) + Fraction(Id(key, 4))) * kCellM);
                auto drop = Named("cave_drip", at, 0.4f + 0.6f * Fraction(Id(key, count)), 1.0f);
                drop.event_id = Id(key, count, 5);
                out.push_back(drop);
                // Uneven, but never faster than half the rhythm.
                due = m_clock + rhythm * (0.6 + 0.8 * Fraction(Id(key, count, 6)));
            }
            next.emplace(key, due);
        }
    }
    m_next = std::move(next);
    return out;
}

} // namespace Luminumbra::Client::Audio
