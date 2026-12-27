#pragma once

#include <vector>

// The linked shader programs, read by the native link tests and tools/ci/compile_shaders.py.
struct ShaderProgramSpec {
    const char* name;
    const char* vertex;
    const char* fragment;
    const char* geometry = nullptr;
};

inline std::vector<ShaderProgramSpec> PipelineProgramSpecs() {
    // Also consumed by the offline GLSL linker. Keep entries literal so additions
    // cannot escape its exhaustive registry parser and permutation coverage check.
    return {
        {"basic", "basic.vert", "basic.frag"},
        {"g_buffer", "g_buffer.vert", "g_buffer.frag"},
        {"instanced_mesh_gbuffer", "instanced_mesh.vert", "g_buffer.frag"},
        {"skinned_mesh_gbuffer", "skinned_mesh.vert", "g_buffer.frag"},
        {"lighting_pass", "lighting_pass.vert", "lighting_pass.frag"},
        {"skybox", "skybox.vert", "skybox.frag"},
        {"shadow_map", "shadow_map.vert", "shadow_map.frag"},
        {"ssao", "ssao.vert", "ssao.frag"},
        {"post", "ssao.vert", "post.frag"},
        {"ssao_blur", "ssao.vert", "ssao_blur.frag"},
        {"water", "water.vert", "water.frag"},
        {"water_motion", "water_motion.vert", "water_motion.frag"},
        {"rml_ui", "rml.vert", "rml.frag"},
        {"loading_hologram", "loading_hologram.vert", "loading_hologram.frag"},
        {"loading_visual", "loading_visual.vert", "loading_visual.frag"},
        {"volumetric_lighting", "volumetric_lighting.vert", "volumetric_lighting.frag"},
        {"magical_particles",
         "magical_particles.vert",
         "magical_particles.frag",
         "magical_particles.geom"},
        {"foliage", "foliage.vert", "foliage.frag"},
        // Render-optimization (cloud-raymarch-optimization, ): the depth-masked
        // upsample compositing the reduced-res sky dome into the lighting FBO.
        {"cloud_composite", "ssao.vert", "cloud_composite.frag"},
        // Render-optimization (ssao-gtao): XeGTAO horizon-slice AO variant.
        {"ssao_gtao", "ssao.vert", "ssao_gtao.frag"},
        // Render-optimization (ssao-gtao ): joint-bilateral AO upsample.
        {"ssao_bilateral_upsample", "ssao.vert", "ssao_bilateral_upsample.frag"},
        // Fidelity: screen-space crepuscular rays (god rays).
        {"god_rays", "ssao.vert", "god_rays.frag"},
        {"tree_impostor", "tree_impostor.vert", "tree_impostor.frag"},
        {"static_asset", "static_asset.vert", "static_asset.frag"},
        {"shadow_tint", "shadow_tint.vert", "shadow_tint.frag"},
        {"plant_procgen", "plant_procgen.vert", "plant_procgen.frag"},
        {"waterfall", "basic.vert", "waterfall.frag"},
        {"caustics_generator", "lighting_pass.vert", "caustics_generator.frag"},
        {"taau_resolve", "ssao.vert", "taau_resolve.frag"},
        {"glass_oit", "glass_oit.vert", "glass_oit.frag"},
        {"glass_oit_resolve", "volumetric_lighting.vert", "glass_oit_resolve.frag"},
        {"aerial_perspective", "ssao.vert", "volumetric_lighting.frag"},
        {"lightning_overlay", "lightning_overlay.vert", "lightning_overlay.frag"},
        {"weather_overlay", "ssao.vert", "weather_system.frag"},
        {"debug_view", "fullscreen_tri.vert", "debug_view.frag"},
        {"decal_box", "decal_box.vert", "decal_box.frag"},
        {"scent_decal", "fullscreen_tri.vert", "scent_decal.frag"},
        // The live particle path omits geometry; retain both registered pipelines.
        {"magical_particles_billboards", "magical_particles.vert", "magical_particles.frag"},
    };
}
