#pragma once

#include "rendering/AtlasEmission.h"

namespace Luminumbra::TestSupport {
struct GlowFixture {
    Client::App::WorldContentKit kit;
    nlohmann::json profile = {
        {"schema", "luminumbra.emission.v1"},
        {"material_version", 1},
        {"kit_id", "atlas"},
        {"part", "prism"},
        {"material", "LuminCrystal"},
        {"linear_rgb", {.1, .05, .025}},
        {"masks", {"near", "far"}},
        {"intensity", 3},
        {"radius_m", 6},
        {"aether_response", 1},
        {"pulse_amplitude", .1},
        {"pulse_hz", .5},
        {"hum", {{"acoustic_version", 1}, {"sound_id", "prism_hum"}, {"event", "quiet"}}}};
    nlohmann::json bank = {{"bank_id", "sfx_main"},
                           {"events", {{"quiet", {{"is_3d", true}, {"files", {"optional.ogg"}}}}}}};
    std::vector<std::shared_ptr<const Rendering::StaticMaterial>> levels;
    GlowFixture() {
        kit.kitId = "atlas";
        auto& part = kit.parts["prism"];
        part.kind = "prop";
        part.prop.emplace().materialId = "glass";
        part.lodGlbs = {"near.glb", "far.glb"};
        for (const auto* key : {"near", "far"}) {
            auto level = std::make_shared<Rendering::StaticMaterial>();
            level->identity = key;
            level->metallic = 0;
            level->base_color = {0, 0, 0, 1};
            auto mask = std::make_shared<Rendering::StaticTexture>();
            mask->identity = key;
            mask->encoding = Rendering::StaticEncoding::Srgb;
            const std::uint8_t value = levels.empty() ? 255 : 248;
            mask->mips.push_back({1, 1, {value, value, value, 255}});
            level->textures[4].texture = mask;
            levels.push_back(level);
        }
    }
    Rendering::AtlasEmission admit() const {
        return Rendering::AdmitEmission(kit, profile, bank, levels);
    }
};

// Same pendant in the survey fixture and the fixed-exposure route readback.
inline GlowFixture CaveGlow() {
    GlowFixture fixture;
    fixture.profile["linear_rgb"] = {.7, .9, 1.};
    fixture.profile["intensity"] = 5;
    return fixture;
}
} // namespace Luminumbra::TestSupport
