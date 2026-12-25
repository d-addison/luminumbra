#pragma once

// Shared by the files that turn world state into WorldSound requests.

#include "audio/WorldSounds.h"
#include "luminumbra_common/body/BodyState.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace Luminumbra::Client::Audio::Detail {

inline float Unit(float value) {
    return std::isfinite(value) ? std::clamp(value, 0.0f, 1.0f) : 0.0f;
}

inline std::uint64_t Mix(std::uint64_t hash, std::uint64_t value) {
    hash ^= value + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
    hash = (hash ^ (hash >> 30)) * 0xbf58476d1ce4e5b9ull;
    hash = (hash ^ (hash >> 27)) * 0x94d049bb133111ebull;
    return hash ^ (hash >> 31);
}

// Zero means "no id", so a hash never returns it.
template<class... Values>
std::uint64_t Id(std::uint64_t salt, Values... values) {
    std::uint64_t hash = salt;
    ((hash = Mix(hash, static_cast<std::uint64_t>(values))), ...);
    return hash != 0 ? hash : 1;
}

// A hash as a number in [0, 1).
inline float Fraction(std::uint64_t hash) {
    return static_cast<float>(hash >> 40) / static_cast<float>(1u << 24);
}

inline std::uint64_t BodyKeyId(std::uint64_t salt, const luminumbra::body::BodyKey& key) {
    return Id(salt, key.kind, key.id, key.generation);
}

inline WorldSound
Named(std::string_view event, const glm::vec3& at, float intensity, float wetness = 0.0f) {
    WorldSound sound;
    sound.event = event;
    sound.state.position = at;
    sound.state.parameters = {Unit(intensity), Unit(wetness), 0.0f, 0.0f};
    return sound;
}

inline WorldSound
Surface(const GroundSurface& ground, SurfaceContact contact, const glm::vec3& at, float intensity) {
    WorldSound sound = Named({}, at, intensity, ground.wetness);
    sound.material = ground.material;
    sound.contact = contact;
    return sound;
}

// Level ground hides half of all directions, so an open plain measures about 0.82. From
// here up a place counts as fully open.
inline constexpr float kOpenGround = 0.8f;

inline float CoverOf(float openness) {
    return 1.0f - Unit(openness / kOpenGround);
}

inline WorldSound Covered(WorldSound sound, float cover) {
    sound.state.parameters[static_cast<std::size_t>(SoundParameter::Cover)] = Unit(cover);
    return sound;
}

// One of `count` places evenly on a circle, `turn` radians from the X axis. Five of them
// have no mirrored pairs, whose equal delays between the ears would sound hollow.
inline glm::vec3 OnCircle(std::size_t place, std::size_t count, float turn, float radius) {
    const float angle = turn + 6.2831853f * static_cast<float>(place) / static_cast<float>(count);
    return {std::cos(angle) * radius, 0.0f, std::sin(angle) * radius};
}

inline WorldSound Lasting(WorldSound sound, std::uint64_t key) {
    sound.sustain = key;
    return sound;
}

template<class Integer>
glm::vec3 Metres(const std::array<Integer, 3>& mm) {
    return {static_cast<float>(static_cast<double>(mm[0]) / 1000.0),
            static_cast<float>(static_cast<double>(mm[1]) / 1000.0),
            static_cast<float>(static_cast<double>(mm[2]) / 1000.0)};
}

} // namespace Luminumbra::Client::Audio::Detail
