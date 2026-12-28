#include "PassShaderLayouts.h"

#include <set>
#include <stdexcept>
#include <utility>

namespace Luminumbra::Rendering {

// List only active samplers. A negative unit means the pass assigns it at draw time.
const std::vector<PassShaderLayout>& AllPassShaderLayouts() {
    static const std::vector<PassShaderLayout> kLayouts = [] {
        std::vector<PassShaderLayout> v;

        v.push_back({"god_rays", "res/shaders/ssao.vert", "res/shaders/god_rays.frag", [] {
                         ExpectedLayout e;
                         e.pass_name = "god_rays";
                         e.samplers = {{"u_scene", SamplerType::Sampler2D, -1},
                                       {"u_sceneDepth", SamplerType::Sampler2D, -1}};
                         return e;
                     }()});

        v.push_back({"post", "res/shaders/ssao.vert", "res/shaders/post.frag", [] {
                         ExpectedLayout expected;
                         expected.pass_name = "post";
                         expected.samplers = {{"u_scene", SamplerType::Sampler2D, -1},
                                              {"u_bloom", SamplerType::Sampler2D, -1},
                                              {"u_lookLut", SamplerType::Sampler3D, -1},
                                              {"u_sceneDepth", SamplerType::Sampler2D, -1}};
                         return expected;
                     }()});

        // --- GBufferPass ----------------------------------------------------
        // Constant terrain UVs eliminate the derivative normal-map branch. Validate
        // the mesh programs separately so their authored normal maps remain active.
        v.push_back(
            {"gbuffer_geometry", "res/shaders/g_buffer.vert", "res/shaders/g_buffer.frag", [] {
                 ExpectedLayout e;
                 e.pass_name = "gbuffer_geometry";
                 e.samplers = {
                     {"u_materialLUT", SamplerType::Sampler2D, -1},
                     {"u_terrainTextures", SamplerType::Sampler2DArray, -1},
                     {"u_terrainNormals", SamplerType::Sampler2DArray, -1},
                     {"u_skinnedTextures", SamplerType::Sampler2DArray, -1},
                     {"u_staticSurface", SamplerType::Sampler2DArray, 6},
                     {"u_kitBase", SamplerType::Sampler2D, 7},
                     {"u_kitMask", SamplerType::Sampler2D, 8},
                     {"u_groundPatch", SamplerType::Sampler2D, 14},
                     {"u_terrainRoughness", SamplerType::Sampler2DArray, -1},
                 };
                 return e;
             }()});
        const auto terrainLayout = v.back();
        for (const auto& mesh : {std::pair{"gbuffer_static", "res/shaders/instanced_mesh.vert"},
                                 std::pair{"gbuffer_skinned", "res/shaders/skinned_mesh.vert"}}) {
            auto entry = terrainLayout;
            // Both variants derive from the terrain layout, with real interpolated UVs.
            entry.layout_name = mesh.first;
            entry.vert = mesh.second;
            entry.expected.pass_name = mesh.first;
            entry.expected.samplers.push_back({"u_staticNormals", SamplerType::Sampler2DArray, 5});
            v.push_back(std::move(entry));
        }
        v.push_back({"gbuffer_impostor",
                     "res/shaders/tree_impostor.vert",
                     "res/shaders/tree_impostor.frag",
                     [] {
                         ExpectedLayout e;
                         e.pass_name = "gbuffer_impostor";
                         e.samplers = {
                             {"u_albedo", SamplerType::Sampler2D, -1},
                             {"u_normal", SamplerType::Sampler2D, -1},
                         };
                         return e;
                     }()});

        v.push_back(
            {"gbuffer_authored",
             "res/shaders/static_asset.vert",
             "res/shaders/static_asset.frag",
             [] {
                 ExpectedLayout expected;
                 expected.pass_name = "gbuffer_authored";
                 for (const char* name : {"u_baseColor",
                                          "u_metallicRoughness",
                                          "u_normalMap",
                                          "u_occlusion",
                                          "u_emissive"})
                     expected.samplers.push_back({name, SamplerType::Sampler2D, -1});
                 expected.samplers.push_back({"u_matlibBase", SamplerType::Sampler2DArray, 5});
                 expected.samplers.push_back({"u_matlibData", SamplerType::Sampler2DArray, 6});
                 expected.samplers.push_back({"u_groundPatch", SamplerType::Sampler2D, 14});
                 expected.samplers.push_back({"u_grain", SamplerType::Sampler2DArray, 15});
                 return expected;
             }()});

        // --- SsaoPass (four programs, all off ssao.vert) ---------------------
        v.push_back({"ssao", "res/shaders/ssao.vert", "res/shaders/ssao.frag", [] {
                         ExpectedLayout e;
                         e.pass_name = "ssao";
                         e.samplers = {
                             {"gPosition", SamplerType::Sampler2D, -1},
                             {"gDepth", SamplerType::Sampler2D, -1},
                             {"gNormalMaterial", SamplerType::Sampler2D, -1},
                             {"u_noiseTexture", SamplerType::Sampler2D, -1},
                         };
                         return e;
                     }()});
        v.push_back({"ssao_gtao", "res/shaders/ssao.vert", "res/shaders/ssao_gtao.frag", [] {
                         ExpectedLayout e;
                         e.pass_name = "ssao_gtao";
                         e.samplers = {
                             {"gPosition", SamplerType::Sampler2D, -1},
                             {"gDepth", SamplerType::Sampler2D, -1},
                             {"gNormalMaterial", SamplerType::Sampler2D, -1},
                         };
                         return e;
                     }()});
        v.push_back({"ssao_blur", "res/shaders/ssao.vert", "res/shaders/ssao_blur.frag", [] {
                         ExpectedLayout e;
                         e.pass_name = "ssao_blur";
                         e.samplers = {
                             {"u_ssaoInput", SamplerType::Sampler2D, -1},
                         };
                         return e;
                     }()});
        v.push_back({"ssao_bilateral_upsample",
                     "res/shaders/ssao.vert",
                     "res/shaders/ssao_bilateral_upsample.frag",
                     [] {
                         ExpectedLayout e;
                         e.pass_name = "ssao_bilateral_upsample";
                         e.samplers = {
                             {"u_aoHalf", SamplerType::Sampler2D, -1},
                             {"gPosition", SamplerType::Sampler2D, -1},
                             {"gDepth", SamplerType::Sampler2D, -1},
                         };
                         return e;
                     }()});

        v.push_back({"aerial_perspective",
                     "res/shaders/ssao.vert",
                     "res/shaders/volumetric_lighting.frag",
                     [] {
                         ExpectedLayout e;
                         e.pass_name = "aerial_perspective";
                         e.samplers = {{"gDepth", SamplerType::Sampler2D, -1},
                                       {"u_skyViewLut", SamplerType::Sampler2D, -1},
                                       {"u_transmittanceLut", SamplerType::Sampler2D, -1},
                                       {"u_froxelIntegrated", SamplerType::Sampler3D, -1}};
                         return e;
                     }()});

        // --- LightingPass ---------------------------------------------------
        // NB: u_terrainTextures is bound by execute at unit 7 but the shader no
        // longer samples it (legacy tri-planar override removed) -> the GL linker
        // strips it -> intentionally NOT declared (a stripped-unused sampler would
        // make the non-vacuity assertion fail).
        v.push_back(
            {"lighting", "res/shaders/lighting_pass.vert", "res/shaders/lighting_pass.frag", [] {
                 ExpectedLayout e;
                 e.pass_name = "lighting";
                 e.samplers = {
                     {"gPosition", SamplerType::Sampler2D, -1},
                     {"gNormalMaterial", SamplerType::Sampler2D, -1},
                     {"gAlbedoRoughness", SamplerType::Sampler2D, -1},
                     {"gMetallicAO", SamplerType::Sampler2D, -1},
                     {"u_ssao", SamplerType::Sampler2D, -1},
                     {"u_materialLUT", SamplerType::Sampler2D, -1},
                     {"u_aetherField", SamplerType::Sampler2D, -1},
                     {"u_environmentBrdf", SamplerType::Sampler2D, -1},
                     {"u_sceneDepth", SamplerType::Sampler2D, -1},
                     {"u_authoredSurface", SamplerType::Sampler2D, -1},
                     {"u_shadowCascades", SamplerType::Sampler2DArray, -1},
                     {"u_shadowTintCascades", SamplerType::Sampler2DArray, -1},
                     {"u_cloudField", SamplerType::Sampler2D, 15},
                     {"u_localShadow", SamplerType::Sampler2DArray, 14},
                 };
                 return e;
             }()});
        // The lazily-created lightning overlay program.
        v.push_back({"lightning_overlay",
                     "res/shaders/lightning_overlay.vert",
                     "res/shaders/lightning_overlay.frag",
                     [] {
                         ExpectedLayout e;
                         e.pass_name = "lightning_overlay";
                         e.samplers = {
                             {"u_scene", SamplerType::Sampler2D, -1},
                             {"u_sceneDepth", SamplerType::Sampler2D, -1},
                         };
                         return e;
                     }()});

        // --- WaterPass (the caustics_generator program binds no samplers) ----
        v.push_back({"water", "res/shaders/water.vert", "res/shaders/water.frag", [] {
                         ExpectedLayout e;
                         e.pass_name = "water";
                         e.samplers = {
                             {"u_opaque_scene_color", SamplerType::Sampler2D, -1},
                             {"u_opaque_depth", SamplerType::Sampler2D, -1},
                             {"u_normal_map", SamplerType::Sampler2D, -1},
                             {"u_flow_map", SamplerType::Sampler2D, -1},
                             {"u_caustics_texture", SamplerType::Sampler2D, -1},
                             {"u_cloudField", SamplerType::Sampler2D, 15},
                             {"u_underwater_texture", SamplerType::Sampler2D, -1},
                         };
                         return e;
                     }()});
        v.push_back(
            {"water_motion", "res/shaders/water_motion.vert", "res/shaders/water_motion.frag", [] {
                 ExpectedLayout e;
                 e.pass_name = "water_motion";
                 e.samplers = {
                     {"u_opaque_depth", SamplerType::Sampler2D, -1},
                     {"u_flow_map", SamplerType::Sampler2D, -1},
                 };
                 return e;
             }()});

        // --- SkyboxPass -----------------------------------------------------
        v.push_back({"skybox", "res/shaders/skybox.vert", "res/shaders/skybox.frag", [] {
                         ExpectedLayout e;
                         e.pass_name = "skybox";
                         e.samplers = {
                             {"u_skyViewLut", SamplerType::Sampler2D, -1},
                             {"u_transmittanceLut", SamplerType::Sampler2D, -1},
                         };
                         return e;
                     }()});
        v.push_back(
            {"cloud_composite", "res/shaders/ssao.vert", "res/shaders/cloud_composite.frag", [] {
                 ExpectedLayout e;
                 e.pass_name = "cloud_composite";
                 e.samplers = {{"u_cloudColor", SamplerType::Sampler2D, -1},
                               {"u_sceneDepth", SamplerType::Sampler2D, -1}};
                 return e;
             }()});
        // The weather overlay reuses ssao.vert. NB: gPosition is declared + bound at
        // unit 2 but never sampled in weather_system.frag -> stripped -> excluded.
        v.push_back(
            {"weather_overlay", "res/shaders/ssao.vert", "res/shaders/weather_system.frag", [] {
                 ExpectedLayout e;
                 e.pass_name = "weather_overlay";
                 e.samplers = {
                     {"u_sceneColor", SamplerType::Sampler2D, -1},
                     {"u_sceneDepth", SamplerType::Sampler2D, -1},
                     {"gNormal", SamplerType::Sampler2D, -1},
                 };
                 return e;
             }()});

        // --- ParticlePass ---------------------------------------------------
        v.push_back({"magical_particles",
                     "res/shaders/magical_particles.vert",
                     "res/shaders/magical_particles.frag",
                     [] {
                         ExpectedLayout e;
                         e.pass_name = "magical_particles";
                         e.samplers = {
                             {"u_sceneDepth", SamplerType::Sampler2D, -1},
                             {"u_shadowCascades", SamplerType::Sampler2DArray, 1},
                             {"u_dustNormal", SamplerType::Sampler2D, 2},
                             {"u_dustAlbedo", SamplerType::Sampler2D, 3},
                         };
                         return e;
                     }()});

        // --- DebugViewPass --------------------------------------------------
        v.push_back(
            {"debug_view", "res/shaders/fullscreen_tri.vert", "res/shaders/debug_view.frag", [] {
                 ExpectedLayout e;
                 e.pass_name = "debug_view";
                 e.samplers = {
                     {"gPosition", SamplerType::Sampler2D, -1},
                     {"gNormalMaterial", SamplerType::Sampler2D, -1},
                     {"gAlbedo", SamplerType::Sampler2D, -1},
                     {"gDepth", SamplerType::Sampler2D, -1},
                 };
                 return e;
             }()});

        // --- GroundDecalPass ------------------------------------------------
        v.push_back(
            {"scent_decal", "res/shaders/fullscreen_tri.vert", "res/shaders/scent_decal.frag", [] {
                 ExpectedLayout e;
                 e.pass_name = "scent_decal";
                 e.samplers = {
                     {"gPosition", SamplerType::Sampler2D, -1},
                     {"gDepth", SamplerType::Sampler2D, -1},
                     {"u_scentField", SamplerType::Sampler2D, -1},
                 };
                 return e;
             }()});

        v.push_back({"taau_resolve", "res/shaders/ssao.vert", "res/shaders/taau_resolve.frag", [] {
                         ExpectedLayout expected;
                         expected.pass_name = "taau_resolve";
                         expected.samplers = {
                             {"u_current", SamplerType::Sampler2D, -1},
                             {"u_history", SamplerType::Sampler2D, -1},
                             {"u_motion", SamplerType::Sampler2D, -1},
                             {"u_sceneDepth", SamplerType::Sampler2D, -1},
                             {"u_historyDepth", SamplerType::Sampler2D, -1},
                             {"u_reactive", SamplerType::Sampler2D, -1},
                             {"u_composition", SamplerType::Sampler2D, -1},
                             {"u_disocclusion", SamplerType::Sampler2D, -1},
                         };
                         return expected;
                     }()});

        std::set<std::pair<std::string_view, std::string_view>> identities;
        for (const auto& entry : v) {
            if (!identities.emplace(entry.layout_name, entry.variant()).second)
                throw std::logic_error("Duplicate pass shader variant for " + entry.layout_name);
        }
        return v;
    }();
    return kLayouts;
}

const PassShaderLayout* FindPassShaderLayout(std::string_view layout_name,
                                             std::string_view variant) {
    for (const auto& entry : AllPassShaderLayouts()) {
        if (entry.layout_name == layout_name && entry.variant() == variant)
            return &entry;
    }
    return nullptr;
}

const ExpectedLayout* FindPassExpectedLayout(std::string_view layout_name,
                                             std::string_view variant) {
    const PassShaderLayout* entry = FindPassShaderLayout(layout_name, variant);
    return entry ? &entry->expected : nullptr;
}

} // namespace Luminumbra::Rendering
