#pragma once

// The `attack` block of a creature species file: how a hunting animal warns, chases and strikes
// a player (world/HunterAttacks.h). A species without the block never attacks players. The block
// is strict like `flight`: every number is a whole number, an unknown key, a wrong type or a
// number out of range refuses the species and names the field.

#include "../body/RoleContacts.h"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace luminumbra::ai {

// Shared strike limits used by both species JSON validation and live strike admission.
inline constexpr std::uint32_t kMinCreatureStrikeSpeedMmS = 100;
inline constexpr std::uint32_t kMaxCreatureStrikeSpeedMmS = 20'000;
inline constexpr std::uint32_t kMinCreatureStrikeMassG = 100;
inline constexpr std::uint32_t kMaxCreatureStrikeMassG = 4'000;
inline constexpr std::uint32_t kMaxCreatureReachMm = 4'000;

// Points: 1000 make an animal attack after its warning. Ticks: 30 are one second.
struct CreatureAttackParams {
    std::uint32_t notice_mm = 14'000; // standing player; half for a crouched, a quarter for a prone
    std::uint32_t boldness = 250;     // points without any reason
    std::uint32_t close = 900;        // points for a player at its feet, none at notice_mm
    std::uint32_t injured = 700;      // points for a player without health
    std::uint32_t hungry = 300;       // points at full hunger
    std::uint32_t company = 350;      // points lost for each other player next to its target
    std::uint32_t warn_ticks = 60;    // the shortest warning before an attack
    std::uint32_t windup_ticks = 15;
    std::uint32_t recover_ticks = 45;
    std::uint32_t reach_mm = 1'800;
    std::uint32_t chase_ticks = 240; // one whole attack, strikes included
    std::uint32_t chase_mm = 20'000;
    std::uint32_t calm_ticks = 2'700;       // after giving up
    std::uint32_t min_health_ppm = 500'000; // with less health than this it never attacks
    std::uint32_t strike_speed_mm_s = 1'800;
    std::uint32_t strike_mass_g = 2'000;
    body::ItemRegion strike_region = body::ItemRegion::Edge;
};

namespace attack_detail {

struct Field {
    std::string_view name;
    std::uint32_t CreatureAttackParams::*member;
    std::uint32_t lower;
    std::uint32_t upper;
};

// The shortest warning and wind-up keep an attack readable, whatever the data says.
inline constexpr Field kFields[] = {
    {"notice_mm", &CreatureAttackParams::notice_mm, 1'000, 60'000},
    {"boldness", &CreatureAttackParams::boldness, 0, 1'000},
    {"close", &CreatureAttackParams::close, 0, 2'000},
    {"injured", &CreatureAttackParams::injured, 0, 2'000},
    {"hungry", &CreatureAttackParams::hungry, 0, 2'000},
    {"company", &CreatureAttackParams::company, 0, 2'000},
    {"warn_ticks", &CreatureAttackParams::warn_ticks, 30, 600},
    {"windup_ticks", &CreatureAttackParams::windup_ticks, 10, 120},
    {"recover_ticks", &CreatureAttackParams::recover_ticks, 10, 600},
    {"reach_mm", &CreatureAttackParams::reach_mm, 500, kMaxCreatureReachMm},
    {"chase_ticks", &CreatureAttackParams::chase_ticks, 30, 1'800},
    {"chase_mm", &CreatureAttackParams::chase_mm, 1'000, 100'000},
    {"calm_ticks", &CreatureAttackParams::calm_ticks, 300, 54'000},
    {"min_health_ppm", &CreatureAttackParams::min_health_ppm, 0, 1'000'000},
    {"strike_speed_mm_s",
     &CreatureAttackParams::strike_speed_mm_s,
     kMinCreatureStrikeSpeedMmS,
     kMaxCreatureStrikeSpeedMmS},
    {"strike_mass_g",
     &CreatureAttackParams::strike_mass_g,
     kMinCreatureStrikeMassG,
     kMaxCreatureStrikeMassG},
};
inline constexpr std::string_view kStrikeRegion = "strike_region";

} // namespace attack_detail

// Reads and checks an `attack` object. Returns false and names the problem in `err`.
[[nodiscard]] inline bool
ParseCreatureAttack(const nlohmann::json& block, CreatureAttackParams& out, std::string& err) {
    out = CreatureAttackParams{};
    if (!block.is_object()) {
        err = "attack must be an object";
        return false;
    }
    for (const auto& item : block.items()) {
        bool known = item.key() == attack_detail::kStrikeRegion;
        for (const auto& field : attack_detail::kFields)
            known = known || field.name == item.key();
        if (!known) {
            err = "attack has unknown key '" + item.key() + "'";
            return false;
        }
    }
    for (const auto& field : attack_detail::kFields) {
        const auto found = block.find(std::string(field.name));
        if (found == block.end())
            continue;
        if (!found->is_number_unsigned() || found->get<std::uint64_t>() < field.lower ||
            found->get<std::uint64_t>() > field.upper) {
            err = "attack." + std::string(field.name) + " must be a whole number from " +
                  std::to_string(field.lower) + " to " + std::to_string(field.upper);
            return false;
        }
        out.*(field.member) = found->get<std::uint32_t>();
    }
    if (const auto found = block.find(std::string(attack_detail::kStrikeRegion));
        found != block.end()) {
        const std::string region = found->is_string() ? found->get<std::string>() : std::string();
        if (region == "edge") {
            out.strike_region = body::ItemRegion::Edge;
        } else if (region == "blunt") {
            out.strike_region = body::ItemRegion::Blunt;
        } else if (region == "tip") {
            out.strike_region = body::ItemRegion::Tip;
        } else {
            err = "attack.strike_region must be 'edge', 'blunt' or 'tip'";
            return false;
        }
    }
    if (out.reach_mm >= out.notice_mm) {
        err = "attack: reach_mm must be less than notice_mm";
        return false;
    }
    if (out.chase_mm < out.reach_mm) {
        err = "attack: chase_mm must cover reach_mm";
        return false;
    }
    if (out.chase_mm < out.notice_mm) {
        err = "attack: chase_mm must cover notice_mm";
        return false;
    }
    return true;
}

} // namespace luminumbra::ai
