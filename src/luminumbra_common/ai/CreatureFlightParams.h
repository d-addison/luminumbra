#pragma once

// The `flight` block of a creature species file. A species without the block never flies. The
// block is validated strictly (unknown keys, wrong types and out-of-range numbers are errors with
// the name of the field), then read into plain numbers the flight step uses.

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstddef>
#include <string>
#include <string_view>

namespace luminumbra::ai {

struct CreatureFlightParams {
    float cruise_speed_mps = 6.0f;
    float flee_speed_mps = 9.0f;
    float climb_rate_mps = 3.0f;
    float descent_rate_mps = 2.5f;
    float turn_rate_deg_s = 120.0f;
    float max_bank_deg = 35.0f;
    float max_pitch_deg = 25.0f;
    float cruise_agl_m = 10.0f;
    float min_clearance_m = 3.0f;
    float max_agl_m = 40.0f;
    float lookahead_s = 2.5f;
    float circle_radius_m = 16.0f;
    float flight_seconds = 120.0f;
    float recover_seconds = 60.0f;
    float min_takeoff_energy = 0.6f;
    float min_flee_energy = 0.25f;
    float land_energy = 0.1f;
    float max_landing_slope = 0.3f;
    float water_margin_m = 0.5f;
    float landing_search_m = 24.0f;
    float max_precipitation = 0.5f;
    float ground_urge_seconds = 20.0f;
};

namespace flight_detail {

struct Field {
    std::string_view name;
    float CreatureFlightParams::*member;
    double lower;
    double upper;
};

inline const Field* Fields(std::size_t& count) {
    static const Field kFields[] = {
        {"cruise_speed_mps", &CreatureFlightParams::cruise_speed_mps, 0.5, 40.0},
        {"flee_speed_mps", &CreatureFlightParams::flee_speed_mps, 0.5, 60.0},
        {"climb_rate_mps", &CreatureFlightParams::climb_rate_mps, 0.1, 30.0},
        {"descent_rate_mps", &CreatureFlightParams::descent_rate_mps, 0.1, 30.0},
        {"turn_rate_deg_s", &CreatureFlightParams::turn_rate_deg_s, 10.0, 720.0},
        {"max_bank_deg", &CreatureFlightParams::max_bank_deg, 0.0, 75.0},
        {"max_pitch_deg", &CreatureFlightParams::max_pitch_deg, 0.0, 60.0},
        {"cruise_agl_m", &CreatureFlightParams::cruise_agl_m, 0.5, 200.0},
        {"min_clearance_m", &CreatureFlightParams::min_clearance_m, 0.2, 100.0},
        {"max_agl_m", &CreatureFlightParams::max_agl_m, 1.0, 300.0},
        {"lookahead_s", &CreatureFlightParams::lookahead_s, 0.5, 10.0},
        {"circle_radius_m", &CreatureFlightParams::circle_radius_m, 1.0, 300.0},
        {"flight_seconds", &CreatureFlightParams::flight_seconds, 5.0, 3600.0},
        {"recover_seconds", &CreatureFlightParams::recover_seconds, 5.0, 3600.0},
        {"min_takeoff_energy", &CreatureFlightParams::min_takeoff_energy, 0.0, 1.0},
        {"min_flee_energy", &CreatureFlightParams::min_flee_energy, 0.0, 1.0},
        {"land_energy", &CreatureFlightParams::land_energy, 0.0, 1.0},
        {"max_landing_slope", &CreatureFlightParams::max_landing_slope, 0.02, 1.0},
        {"water_margin_m", &CreatureFlightParams::water_margin_m, 0.0, 10.0},
        {"landing_search_m", &CreatureFlightParams::landing_search_m, 3.0, 100.0},
        {"max_precipitation", &CreatureFlightParams::max_precipitation, 0.0, 1.0},
        {"ground_urge_seconds", &CreatureFlightParams::ground_urge_seconds, 1.0, 3600.0},
    };
    count = sizeof(kFields) / sizeof(kFields[0]);
    return kFields;
}

} // namespace flight_detail

// Reads and checks a `flight` object. Returns false and names the problem in `err`.
[[nodiscard]] inline bool
ParseCreatureFlight(const nlohmann::json& block, CreatureFlightParams& out, std::string& err) {
    out = CreatureFlightParams{};
    if (!block.is_object()) {
        err = "flight must be an object";
        return false;
    }
    std::size_t count = 0;
    const auto* fields = flight_detail::Fields(count);
    for (const auto& item : block.items()) {
        bool known = false;
        for (std::size_t i = 0; i < count; ++i)
            known = known || fields[i].name == item.key();
        if (!known) {
            err = "flight has unknown key '" + item.key() + "'";
            return false;
        }
    }
    for (std::size_t i = 0; i < count; ++i) {
        const auto& field = fields[i];
        const auto found = block.find(std::string(field.name));
        if (found == block.end())
            continue;
        if (!found->is_number()) {
            err = "flight." + std::string(field.name) + " must be a number";
            return false;
        }
        const double value = found->get<double>();
        if (!std::isfinite(value) || value < field.lower || value > field.upper) {
            err = "flight." + std::string(field.name) + " must be between " +
                  std::to_string(field.lower) + " and " + std::to_string(field.upper);
            return false;
        }
        out.*(field.member) = static_cast<float>(value);
    }
    const auto& p = out;
    const auto fail = [&](const char* what) {
        err = std::string("flight: ") + what;
        return false;
    };
    if (p.flee_speed_mps < p.cruise_speed_mps)
        return fail("flee_speed_mps must be at least cruise_speed_mps");
    if (p.min_clearance_m > p.cruise_agl_m)
        return fail("min_clearance_m must not exceed cruise_agl_m");
    if (p.cruise_agl_m > p.max_agl_m)
        return fail("cruise_agl_m must not exceed max_agl_m");
    if (!(p.land_energy < p.min_flee_energy) || p.min_flee_energy > p.min_takeoff_energy)
        return fail("energies must satisfy land_energy < min_flee_energy <= min_takeoff_energy");
    // An orbit needs a radius the turn limit can fly: radius >= speed / turn rate (rad/s).
    constexpr float kRadiansPerDegree = 0.017453292519943295f;
    if (p.circle_radius_m * (p.turn_rate_deg_s * kRadiansPerDegree) < p.cruise_speed_mps)
        return fail("circle_radius_m is too small for cruise_speed_mps at turn_rate_deg_s");
    return true;
}

} // namespace luminumbra::ai
