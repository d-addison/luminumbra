#pragma once
#include "../PassShaderLayouts.h"
#include "../RenderContext.h"
#include "../RenderingDefaults.h"
#include "../Shader.h"
#include "../rhi/DrawResources.h"
#include "BloomTargets.h"
#include "PassGlHelpers.h"
#include "core/Profiler.h"
#include "luminumbra_common/core/Environment.h"
#include <algorithm>
#include <filesystem>
#include <stdexcept>
namespace Luminumbra::Rendering {
// Both presentation paths leave the scene and temporal history in linear HDR.
class PostPass {
public:
    struct Grade {
        float exposure = 1.f;
        float saturation = 1.f;
        float contrast = 1.f;
        Vec3 warmth{1.f};
        Vec3 shadow_tint{1.f};
        Vec3 highlight_tint{1.f};
        float split_tone_strength = 0.f;
    };

    static constexpr float kBloomGain = .08f;

    // The shipped grade before any process-local LUMIN_GRADE override.
    static Grade cinematic_defaults() {
        return {1.12f,
                1.30f,
                1.42f,
                Vec3(1.06f, 1.f, .92f),
                Vec3(.88f, .96f, 1.14f),
                Vec3(1.14f, 1.04f, .84f),
                .55f};
    }

    void init(const std::filesystem::path& root, RenderResourceRegistry& registry) {
        m_shader = std::make_unique<Shader>((root / "res/shaders/ssao.vert").string().c_str(),
                                            (root / "res/shaders/post.frag").string().c_str());
        const auto* layout = FindPassExpectedLayout("post");
        if (!m_shader->IsValid() || !layout || !m_shader->ValidateLayout(*layout))
            throw std::runtime_error("Post shader initialization failed");

        // Fixed bound: 32^3 RGBA texels (512 KiB of CPU float upload data).
        constexpr u32 size = 32;
        std::vector<float> texels(size * size * size * 4u);
        for (u32 blue = 0; blue < size; ++blue)
            for (u32 green = 0; green < size; ++green)
                for (u32 red = 0; red < size; ++red) {
                    const auto offset = ((blue * size + green) * size + red) * 4u;
                    texels[offset] = static_cast<float>(red) / (size - 1u);
                    texels[offset + 1u] = static_cast<float>(green) / (size - 1u);
                    texels[offset + 2u] = static_cast<float>(blue) / (size - 1u);
                    texels[offset + 3u] = 1.0f;
                }
        m_lut = Rhi::create_color(registry,
                                  "post_look_lut",
                                  {size, size},
                                  Rhi::ColorFormat::RGBA16,
                                  Rhi::Sampling::LinearClamp,
                                  "post_look_lut",
                                  Rhi::ColorUse::Sampled,
                                  size);
        if (!m_lut)
            throw std::runtime_error("Post LUT allocation failed");
        if (!Rhi::upload_color(registry, "post_look_lut", m_lut, texels))
            throw std::runtime_error("Post LUT upload failed");
    }

    void destroy(RenderResourceRegistry& registry) {
        m_bloom.destroy(registry);
        registry.destroy_owned("post_look_lut");
        m_lut = {};
        m_shader.reset();
    }

    Shader* shader() const {
        return m_shader.get();
    }
    Rhi::TextureHandle lut() const {
        return m_lut;
    }

    bool execute(const RenderContext& ctx,
                 Rhi::TargetHandle destination,
                 bool lut_enabled,
                 int quality = 0) {
        LUMIN_PROFILE_ZONE_N("GL PostPass.execute");
        PassGl::ScopedDebugMarker group("post");
        if (!ctx.registry || !m_shader)
            return false;
        auto& registry = *ctx.registry;
        const auto inputs = ctx.fullscreen_inputs();
        if (!registry.valid(inputs.scene.target) || !registry.valid(inputs.scene.color) ||
            !registry.valid(inputs.quad) || destination != ctx.presentation ||
            (inputs.sampled_depth && !registry.valid(inputs.sampled_depth)) ||
            !ctx.presentation_valid())
            return false;

        const auto draw = [&](const BloomTargets::Level& level,
                              Rhi::TextureHandle source,
                              Rhi::TextureHandle secondary,
                              int stage,
                              std::span<const Rhi::Parameter> parameters = {}) {
            const Rhi::SampledTexture textures[] = {
                {"u_scene", source},
                {"u_bloom", secondary},
                {"u_lookLut", m_lut, Rhi::ViewDimension::Volume3D},
                {"u_sceneDepth", inputs.sampled_depth, Rhi::ViewDimension::Image2D, true}};
            const Rhi::Parameter filter_parameters[] = {{"u_bloomStage", stage}};
            return Rhi::current_device().graphics().draw_fullscreen(
                {.program = m_shader->handle(),
                 .resources = registry,
                 .target = level.target,
                 .width = level.extent.width,
                 .height = level.extent.height,
                 .geometry = inputs.quad,
                 .state = Rhi::Presentation{stage == 0 && !ctx.offscreen_active},
                 .binding_exit = Rhi::BindingExit::Unbind,
                 .textures = textures,
                 .parameters =
                     stage ? std::span<const Rhi::Parameter>(filter_parameters) : parameters});
        };
        const auto scene = inputs.scene.color;
        const auto bloom =
            m_bloom.filter(registry, scene, {ctx.internal_w(), ctx.internal_h()}, quality, draw);
        // The studio keeps its neutral reference picture whatever look is set.
        const auto look = ctx.static_studio ? RuntimeLighting{} : ctx.lighting;
        const auto grade =
            ctx.static_studio ? Grade{} : graded_for(cinematic_grade(), ctx.lighting);
        const Rhi::Parameter parameters[] = {
            {"u_bloomStage", 0},
            {"u_bloomGain", bloom ? look.bloom_intensity : 0.f},
            {"u_lutEnabled", lut_enabled ? 1 : 0},
            {"u_staticStudio", ctx.static_studio ? 1 : 0},
            // The cleared sky dome skips the cinematic grade (post.frag).
            {"u_skyDomeUngraded",
             !ctx.static_studio && registry.valid(inputs.sampled_depth) ? 1 : 0},
            // Sky and haze divide out presented_exposure(). The requested bias is
            // left out of it so it moves the whole picture, sky included.
            {"u_exposure", presented_exposure(ctx) * look.exposure_scale},
            {"u_saturation", grade.saturation},
            {"u_contrast", grade.contrast},
            {"u_lightWarmth", grade.warmth},
            {"u_shadowTint", grade.shadow_tint},
            {"u_highlightTint", grade.highlight_tint},
            {"u_splitToneStrength", grade.split_tone_strength},
            {"u_lookEnabled", look.has_display_look() ? 1 : 0},
            {"u_lookToneCurve", look.tone_curve},
            {"u_lookRampLow", to_vec3(look.ramp_low)},
            {"u_lookRampHigh", to_vec3(look.ramp_high)},
            {"u_lookQuantization", look.quantization},
            {"u_lookBanding", look.banding}};
        return draw({{}, destination, {ctx.dest_width(), ctx.dest_height()}},
                    scene,
                    bloom ? bloom : scene,
                    0,
                    parameters);
    }

    // Fold the requested contrast and shadow tint into the shipped grade. The
    // split tone is a lerp from white, so moving its strength into the tints
    // first keeps the shipped look exact under the extra tint.
    static Grade graded_for(Grade grade, const RuntimeLighting& lighting) {
        grade.contrast *= lighting.contrast;
        if (lighting.shadow_tint != RuntimeLighting::kUnit) {
            const float strength = std::clamp(grade.split_tone_strength, 0.f, 1.f);
            grade.shadow_tint =
                glm::mix(Vec3(1.f), grade.shadow_tint, strength) * to_vec3(lighting.shadow_tint);
            grade.highlight_tint = glm::mix(Vec3(1.f), grade.highlight_tint, strength);
            grade.split_tone_strength = 1.f;
        }
        return grade;
    }

    // The exposure post.frag applies. Sky light divides it out (ExposureModel.h).
    static float presented_exposure(const RenderContext& ctx) {
        if (ctx.exposure > 0.f)
            return ctx.exposure;
        return ctx.static_studio ? 1.f : cinematic_grade().exposure;
    }

private:
    static Vec3 to_vec3(const RuntimeLighting::Rgb& color) {
        return {color[0], color[1], color[2]};
    }

    static Grade cinematic_grade() {
        static const Grade grade = [] {
            Grade g = cinematic_defaults();
            if (const auto env = Core::ReadEnvironment("LUMIN_GRADE"))
                ParseCommaSeparatedPrefix(
                    *env, g.exposure, g.saturation, g.contrast, g.warmth.r, g.warmth.g, g.warmth.b);
            return g;
        }();
        return grade;
    }

    BloomTargets m_bloom;
    std::unique_ptr<Shader> m_shader;
    Rhi::TextureHandle m_lut = {};
};

} // namespace Luminumbra::Rendering
