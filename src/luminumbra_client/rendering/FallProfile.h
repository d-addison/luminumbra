#pragma once
#include "FallFrame.h"
#include <nlohmann/json.hpp>
#include <set>

namespace Luminumbra::Rendering::Falls {
struct Profile {
    std::string sheet, foam, splash, roar;
    float pool_opacity;
};
// Only references resolved in the compiled material, particle and sound
// catalogs can dress a site. The pool must stay translucent at full flow.
inline Profile Admit(const nlohmann::json& row,
                     const std::set<std::string>& materials,
                     const nlohmann::json& particles,
                     const nlohmann::json& bank) try {
    Profile p{row.at("sheet").get<std::string>(),
              row.at("foam").get<std::string>(),
              row.at("splash").get<std::string>(),
              row.at("roar").get<std::string>(),
              row.at("max_pool_opacity").get<float>()};
    const auto& sound = bank.at("events").at(p.roar);
    if (row.at("schema") != "luminumbra.fall.v1" || p.sheet.empty() || p.foam.empty() ||
        p.sheet == p.foam || !materials.contains(p.sheet) || !materials.contains(p.foam) ||
        !(p.pool_opacity > 0 && p.pool_opacity <= .86f) || p.splash.empty() ||
        particles.at("schema") != "luminumbra.particle_emitter.v1" ||
        particles.at("name") != p.splash || particles.at("blend") != "alpha" ||
        particles.at("impact_splash") != false || bank.at("bank_id") != "sfx_main" ||
        p.roar.empty() || sound.at("is_3d") != true || !sound.at("files").is_array() ||
        sound.at("files").empty())
        throw std::invalid_argument("invalid waterfall binding");
    return p;
} catch (const nlohmann::json::exception& e) {
    throw std::invalid_argument(e.what());
}
} // namespace Luminumbra::Rendering::Falls
