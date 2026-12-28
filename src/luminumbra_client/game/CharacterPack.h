#pragma once

// The description of an installed character model: which published body kit each role of a race
// is drawn with, and its textures. It is read from <root>/game-assets/characters/<pack>/
// character.json. The models themselves are not part of the game's files; a player who has
// them installed sees them, anybody else keeps the stand-in figures.

#include "luminumbra_common/animation/ActionSet.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Client {

inline constexpr const char* kCharacterPacksDirectory = "game-assets/characters";
inline constexpr const char* kCharacterPackFile = "character.json";
inline constexpr const char* kCharacterPackSchema = "luminumbra.character_pack.v1";

enum class CharacterRole : std::uint8_t {
    Player,   // the player's own body
    Visitor,  // another player
    Villager, // somebody who lives in the world
    Count
};

[[nodiscard]] constexpr std::string_view RoleName(CharacterRole role) {
    constexpr std::array<std::string_view, 3> kNames{"player", "visitor", "villager"};
    return kNames[static_cast<std::size_t>(role)];
}

// Paths are relative to the directory of the pack.
// A run of triangle indices of the mesh, three to a triangle: `first` and `count` are both
// multiples of three.
struct IndexRange {
    std::uint32_t first = 0;
    std::uint32_t count = 0;
    friend bool operator==(const IndexRange&, const IndexRange&) = default;
};

inline constexpr std::size_t kMaxDetailLevels = 8;
inline constexpr std::string_view kDefaultHandSocket = "grip_r";

struct CharacterRoleFiles {
    std::string kit; // the *.body_rig.manifest.json of the published kit; empty: no entry
    // Square .ktx2 or .ltex files, optional. The other two need an albedo.
    std::string albedo;
    std::string normal;
    std::string orm; // occlusion, roughness and metal
    // The triangles of the head that the player's own view hides, one range for each detail
    // level of the mesh, the full detail first. Empty: nothing is hidden.
    std::vector<IndexRange> head_hidden;
    // The socket of the kit that carries what the hand holds in the player's own view.
    std::string hand{kDefaultHandSocket};
    std::string actions;
    std::string actions_sha256;
};

// Player and visitor can stand in for each other. A villager never dresses a player.
inline constexpr std::array kPlayerRoles{CharacterRole::Player, CharacterRole::Visitor};
inline constexpr std::array kVisitorRoles{CharacterRole::Visitor, CharacterRole::Player};
inline constexpr std::array kVillagerRoles{
    CharacterRole::Villager, CharacterRole::Visitor, CharacterRole::Player};

[[nodiscard]] constexpr std::span<const CharacterRole> FallbackRoles(CharacterRole role) {
    switch (role) {
        case CharacterRole::Visitor:
            return kVisitorRoles;
        case CharacterRole::Villager:
            return kVillagerRoles;
        default:
            return kPlayerRoles;
    }
}

// The ground speed in metres per second each locomotion clip of the kit was authored at (0: the
// pack lists none). A clip plays at ground speed / authored speed so its feet do not slide.
struct CharacterClipSpeeds {
    float walk = 0.0f;
    float jog = 0.0f;
    float run = 0.0f;
    float crouch_walk = 0.0f;
    float crawl = 0.0f;
    friend bool operator==(const CharacterClipSpeeds&, const CharacterClipSpeeds&) = default;
};

// The largest authored speed a pack may state.
inline constexpr float kMaxClipSpeed = 20.0f;

struct CharacterPack {
    std::string race;
    CharacterClipSpeeds clip_speeds;
    std::array<CharacterRoleFiles, 3> roles;
    float scale = 1.0f; // drawn size against the model's own
    luminumbra::animation::ActionStyle action_style = luminumbra::animation::ActionStyle::Realistic;

    [[nodiscard]] const CharacterRoleFiles& Entry(CharacterRole role) const {
        return roles[static_cast<std::size_t>(role)];
    }
    // The entry a role is drawn with: its own, else the nearest one that exists. A villager
    // looks like a visitor, a visitor like the player. Null when the pack has none.
    [[nodiscard]] const CharacterRoleFiles* Resolve(CharacterRole role) const;
};

// False, with every problem in `errors`, when the text is not a pack this game can use. Unknown
// fields and paths that leave the pack are refused.
bool ParseCharacterPack(std::string_view text,
                        CharacterPack& pack,
                        std::vector<std::string>& errors);

} // namespace Luminumbra::Client
