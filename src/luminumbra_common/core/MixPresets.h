#pragma once

// The named mix presets: the one list the sound mixer, the mix policy, the saved settings and
// the settings screen all read. A preset is a balance of the six buses; the loudness and
// limiter numbers that go with it belong to the mixer and the mix policy and are keyed by Id.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace luminumbra::core::mix_presets {

// Music, Ambient, Sfx, Events, Ui, Dialogue: the order of Luminumbra::Client::Audio::MixBus.
inline constexpr std::size_t kBusCount = 6;

enum class Id : std::uint8_t {
    StylisedReadable = 0, // The accepted listening balance: each bus at its own level.
    Cinematic,            // Score and beds forward, interface and effects restrained.
    Count,
};
inline constexpr std::size_t kCount = static_cast<std::size_t>(Id::Count);
inline constexpr Id kDefault = Id::StylisedReadable;

struct Entry {
    Id id;
    std::string_view name;
    std::string_view label; // as the settings screen shows it
    std::array<float, kBusCount> bus_trim_db;
};

inline constexpr std::array<Entry, kCount> kList{{
    {Id::StylisedReadable,
     "stylised_readable",
     "Stylised, readable",
     {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f}},
    {Id::Cinematic, "cinematic", "Cinematic", {2.0f, 2.0f, -2.0f, 1.0f, -4.0f, 0.0f}},
}};

[[nodiscard]] constexpr const Entry& EntryOf(Id id) noexcept {
    const auto index = static_cast<std::size_t>(id);
    return kList[index < kCount ? index : static_cast<std::size_t>(kDefault)];
}

[[nodiscard]] constexpr std::optional<Id> Find(std::string_view name) noexcept {
    for (const Entry& entry : kList)
        if (entry.name == name)
            return entry.id;
    return std::nullopt;
}

// A name read from a saved file. Files written before the two named presets hold the earlier
// loudness names; each goes to the preset nearest its balance. Anything else is not a preset.
[[nodiscard]] constexpr std::optional<Id> FromSaved(std::string_view saved) noexcept {
    if (const auto current = Find(saved))
        return current;
    if (saved == "natural" || saved == "clear")
        return Id::StylisedReadable;
    if (saved == "night")
        return Id::Cinematic;
    return std::nullopt;
}

} // namespace luminumbra::core::mix_presets
