#pragma once

#include "LiquidBody.h"

#include <nlohmann/json.hpp>
#include <ostream>

namespace Luminumbra::Rendering::Liquid {

// Offline only. The caller supplies the matching generated survey or a copy
// of the resident cells from the same observation, including drained cells.
inline void WriteReport(std::ostream& output,
                        const std::string& preset,
                        int seed,
                        const Body& body,
                        const Grid& reference) {
    const auto volumes = Audit(body, reference);
    constexpr auto sources = std::to_array<const char*>({"sea", "lake", "river", "resident"});
    std::map<Cell, nlohmann::json> boundaries;
    for (const auto& face : body.faces) {
        if (face.role == Role::Surface || face.role == Role::Bed)
            continue;
        const auto [low, high] = std::ranges::minmax_element(face.loop, {}, &Vertex::y);
        const auto a = face.loop.front().corner;
        const auto b = face.loop.back().corner;
        const char* side =
            a.x == b.x ? (a.x == face.owner.x ? "-x" : "+x") : (a.z == face.owner.z ? "-z" : "+z");
        const char* role = face.role == Role::Cap    ? "cap"
                           : face.role == Role::Bank ? "bank"
                                                     : "step";
        boundaries[face.owner].push_back(
            {{"side", side}, {"role", role}, {"low_mm", low->y}, {"high_mm", high->y}});
    }
    for (const auto& [cell, column] : body.columns) {
        nlohmann::json component = nullptr;
        double volume = 0;
        if (const auto root = body.component.find(cell); root != body.component.end()) {
            component = {root->second.x, root->second.z};
            volume = volumes.cubic_metres.at(root->second);
        }
        const auto sides = boundaries.find(cell);
        const auto& ref = reference.at(cell);
        const nlohmann::json row{
            {"schema", "luminumbra.liquid_body.v1"},
            {"preset", preset},
            {"seed", seed},
            {"terrain_identity", std::to_string(column.identity)},
            {"water_revision", column.water_revision},
            {"kind", "water"},
            {"source", sources.at(static_cast<std::size_t>(column.source))},
            {"component", component},
            {"component_volume_m3", volume},
            {"owned_boundaries",
             sides == boundaries.end() ? nlohmann::json::array() : sides->second},
            {"x_m", cell.x * body.pitch},
            {"z_m", cell.z * body.pitch},
            {"pitch_m", body.pitch},
            {"bed_mm", column.bed},
            {"level_mm", column.level},
            {"level_error_mm", std::abs(column.level - ref.level)},
            {"depth_mm", column.depth()},
            {"flow_m_s", {column.flow.x, column.flow.y}},
            {"material", "Water"},
            {"sound_id", "ambient_stream"}};
        output << row.dump() << '\n';
    }
}
} // namespace Luminumbra::Rendering::Liquid
