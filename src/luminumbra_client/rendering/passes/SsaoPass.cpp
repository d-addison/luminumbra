#include "SsaoPass.h"
#include "../PerfLeverEnvironment.h"
#include "core/Profiler.h"
#include "rendering/rhi/DrawResources.h"

#include "../PassShaderLayouts.h" // enumerable ExpectedLayout registry
#include "../RenderResourceRegistry.h"

#include "rendering/Camera.h"
#include "rendering/Shader.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <glm/gtc/matrix_transform.hpp>
#include <random>
#include <string>
#include <vector>

namespace Luminumbra::Rendering {

SsaoPass::SsaoPass() = default;
SsaoPass::~SsaoPass() = default;

void SsaoPass::init_shaders(const std::filesystem::path& root_path) {
    m_ssao.ssaoShader =
        std::make_unique<Shader>((root_path / "res/shaders/ssao.vert").string().c_str(),
                                 (root_path / "res/shaders/ssao.frag").string().c_str());
    m_ssao.blurShader =
        std::make_unique<Shader>((root_path / "res/shaders/ssao.vert").string().c_str(),
                                 (root_path / "res/shaders/ssao_blur.frag").string().c_str());
    // Render-optimization (ssao-gtao): GTAO horizon-slice variant, used when
    // ssao_quality > 0. Same fullscreen-quad vertex stage + same FBO target.
    m_ssao.gtaoShader =
        std::make_unique<Shader>((root_path / "res/shaders/ssao.vert").string().c_str(),
                                 (root_path / "res/shaders/ssao_gtao.frag").string().c_str());
    // ssao_quality 3: joint-bilateral depth-aware upsample of the half-res GTAO.
    m_ssao.upsampleShader = std::make_unique<Shader>(
        (root_path / "res/shaders/ssao.vert").string().c_str(),
        (root_path / "res/shaders/ssao_bilateral_upsample.frag").string().c_str());

    // validate each AO program's sampler bindings against the registry.
    const auto validate = [](std::unique_ptr<Shader>& s, const char* name) {
        if (s && s->IsValid()) {
            if (const ExpectedLayout* layout = FindPassExpectedLayout(name);
                layout && !s->ValidateLayout(*layout)) {
                s.reset();
            }
        }
    };
    validate(m_ssao.ssaoShader, "ssao");
    validate(m_ssao.blurShader, "ssao_blur");
    validate(m_ssao.gtaoShader, "ssao_gtao");
    validate(m_ssao.upsampleShader, "ssao_bilateral_upsample");
}

void SsaoPass::init_ssao(RenderResourceRegistry& registry, u32 width, u32 height) {
    m_registry = &registry;
    const Rhi::Extent extent{width, height};
    Rhi::create_color(
        registry, "ssao_raw", extent, Rhi::ColorFormat::R16, Rhi::Sampling::Nearest, "ssao.raw");
    Rhi::create_color_target(registry, "ssao_fbo", "ssao_raw", "ssao.fbo");
    Rhi::create_color(
        registry, "ssao_blur", extent, Rhi::ColorFormat::R16, Rhi::Sampling::Nearest, "ssao.blur");
    Rhi::create_color_target(registry, "ssao_blur_fbo", "ssao_blur", "ssao.blur_fbo");
    m_ssao.halfW = std::max(1u, width / 2u);
    m_ssao.halfH = std::max(1u, height / 2u);
    Rhi::create_color(registry,
                      "ssao_half",
                      {m_ssao.halfW, m_ssao.halfH},
                      Rhi::ColorFormat::R16,
                      Rhi::Sampling::LinearClamp,
                      "ssao.half");
    Rhi::create_color_target(registry, "ssao_half_fbo", "ssao_half", "ssao.half_fbo");

    // Preserve the exact default-seeded stream and the order of its draws.
    std::uniform_real_distribution<float> randomFloats(0.0, 1.0);
    std::default_random_engine generator;
    m_ssao.kernel.clear();
    for (unsigned int i = 0; i < 64; ++i) {
        glm::vec3 sample(randomFloats(generator) * 2.0 - 1.0,
                         randomFloats(generator) * 2.0 - 1.0,
                         randomFloats(generator));
        sample = glm::normalize(sample);
        sample *= randomFloats(generator);
        float scale = (float)i / 64.0f;
        scale = std::lerp(0.1f, 1.0f, scale * scale);
        sample *= scale;
        m_ssao.kernel.push_back(sample);
    }
    std::array<float, 48> ssaoNoise{};
    for (std::size_t i = 0; i < ssaoNoise.size(); i += 3) {
        // Keep the constructor evaluation order of the reference pass.
        const glm::vec3 sample(
            randomFloats(generator) * 2.0 - 1.0, randomFloats(generator) * 2.0 - 1.0, 0.0f);
        ssaoNoise[i] = sample.x;
        ssaoNoise[i + 1] = sample.y;
    }
    const auto noise = Rhi::create_color(registry,
                                         "ssao_noise",
                                         {4, 4},
                                         Rhi::ColorFormat::RGB16,
                                         Rhi::Sampling::NearestRepeat,
                                         "ssao.noise",
                                         Rhi::ColorUse::Sampled);
    if (!Rhi::upload_color(registry, "ssao_noise", noise, ssaoNoise))
        throw std::runtime_error("SSAO noise upload failed");
    m_noise = noise;
    Rhi::publish_occlusion(registry, m_ssao);
}

void SsaoPass::destroy_ssao(RenderResourceRegistry& registry) {
    // Ownership contract: the registry deletes the owned AO render targets.
    registry.destroy_owned("ssao_fbo");
    registry.destroy_owned("ssao_blur_fbo");
    registry.destroy_owned("ssao_half_fbo");
    registry.destroy_owned("ssao_raw");
    registry.destroy_owned("ssao_blur");
    registry.destroy_owned("ssao_half");
    m_ssao.fbo = 0;
    m_ssao.blurFBO = 0;
    m_ssao.halfFBO = 0;
    m_ssao.ssaoColorBuffer = 0;
    m_ssao.ssaoColorBufferBlur = 0;
    m_ssao.halfTex = 0;
    m_noise = {};
    registry.destroy_owned("ssao_noise");
    m_ssao.noiseTexture = 0;
    m_registry = nullptr;
    m_ssao.halfW = 0;
    m_ssao.halfH = 0;
}

void SsaoPass::reset_shaders() {
    m_ssao.ssaoShader.reset();
    m_ssao.blurShader.reset();
    m_ssao.gtaoShader.reset();
    m_ssao.upsampleShader.reset();
}

void SsaoPass::execute_ssao(const RenderContext& ctx) {
    LUMIN_PROFILE_ZONE_N("GL SsaoPass.execute_ssao");
    const int quality = ctx.ssao_quality;
    const bool use_gtao = quality > 0 && m_ssao.gtaoShader && m_ssao.gtaoShader->IsValid();
    if (!use_gtao && (!m_ssao.ssaoShader || !m_ssao.ssaoShader->IsValid()))
        return;
    const Camera& camera = *ctx.camera;
    // quality 3 = half-res GTAO: render into the 1/2-per-axis FBO (1/4 the fragments),
    // then execute_blur does the depth-aware upsample to full res.
    const bool halfres = (quality == 3) && m_ssao.halfFBO != 0 && m_ssao.upsampleShader &&
                         m_ssao.upsampleShader->IsValid();
    if (!m_registry)
        return;
    const auto inputs = Rhi::draw_inputs(ctx, *m_registry);
    const glm::mat4 projection =
        ctx.far_world_ladder
            ? ctx.gbuffer_projection
            : ReversedZPerspective(glm::radians(camera.Zoom),
                                   (float)ctx.screen_width / (float)ctx.screen_height,
                                   camera.GetNearPlane(),
                                   camera.GetFarPlane());
    // the G-buffer position/normal are the INTERNAL (scaled) extent, so the AO
    // march metric + noise tiling must use the internal size (at scale 1.0 internal==screen,
    // byte-identical). The half-res GTAO sub-scaling composes on top of this.
    const glm::vec2 screen_size(ctx.internal_w(), ctx.internal_h());

    const auto& [scene, depth, quad] = inputs.shared;
    const Rhi::SampledTexture textures[] = {
        {"gPosition", inputs.position},
        {"gDepth", depth, Rhi::ViewDimension::Image2D, false, use_gtao ? 2 : 3},
        {"gNormalMaterial", inputs.normal, Rhi::ViewDimension::Image2D, false, 1},
        {"u_noiseTexture", m_noise, Rhi::ViewDimension::Image2D, false, 2}};
    const auto& kernel = m_ssao.kernel;
    const int fast_filter = PerformanceLevers().Enabled(PerfLever::SsaoFastFilter) ? 1 : 0;
    const Rhi::Parameter parameters[] = {
        {"u_farWorldLadder", ctx.far_world_ladder ? 1 : 0},
        {"u_gbufferInverseProjection", ctx.gbuffer_inverse_projection},
        {"u_projection", projection},
        {"u_screenSize", screen_size},
        {"u_sliceCount", quality == 2 ? 3 : 2},
        {"u_stepsPerSlice", quality == 2 ? 6 : 4},
        {"u_radius", 0.8f},
        {"u_fastFilter", fast_filter}};
    const Rhi::Parameter legacy[] = {
        parameters[0],
        parameters[1],
        parameters[2],
        parameters[3],
        {"u_samples[0]",
         std::span<const Vec3>(kernel.data(), std::min<std::size_t>(kernel.size(), 64))}};
    const Rhi::Extent full{ctx.internal_w(), ctx.internal_h()};
    const auto& shader = use_gtao ? m_ssao.gtaoShader : m_ssao.ssaoShader;
    (void)Rhi::current_device().graphics().draw_fullscreen(
        {.program = shader->handle(),
         .resources = *m_registry,
         .target = m_registry->fbo(halfres ? "ssao_half_fbo" : "ssao_fbo"),
         .width = halfres ? m_ssao.halfW : full.width,
         .height = halfres ? m_ssao.halfH : full.height,
         .geometry = quad,
         .state = Rhi::ClearColor{halfres, halfres ? full : Rhi::Extent{}, use_gtao ? 1u : 2u},
         .binding_exit = Rhi::BindingExit::Keep,
         .textures = {textures, use_gtao ? 3u : 4u},
         .parameters = use_gtao ? std::span<const Rhi::Parameter>(parameters)
                                : std::span<const Rhi::Parameter>(legacy)});
}

void SsaoPass::execute_blur(const RenderContext& ctx) {
    LUMIN_PROFILE_ZONE_N("GL SsaoPass.execute_blur");
    const bool upsample = ctx.ssao_quality == 3 && m_ssao.halfFBO && m_ssao.upsampleShader &&
                          m_ssao.upsampleShader->IsValid();
    const auto& shader = upsample ? m_ssao.upsampleShader : m_ssao.blurShader;
    if (!m_registry || !shader || !shader->IsValid())
        return;
    const auto inputs = Rhi::draw_inputs(ctx, *m_registry);
    const Rhi::SampledTexture textures[] = {
        {upsample ? "u_aoHalf" : "u_ssaoInput",
         m_registry->texture(upsample ? "ssao_half" : "ssao_raw")},
        {"gPosition", inputs.position},
        {"gDepth", inputs.shared.sampled_depth}};
    // u_fastFilter leads so the box blur (1 parameter) and the upsample (all 4) share it.
    const Rhi::Parameter parameters[] = {
        {"u_fastFilter", PerformanceLevers().Enabled(PerfLever::SsaoFastFilter) ? 1 : 0},
        {"u_farWorldLadder", ctx.far_world_ladder ? 1 : 0},
        {"u_gbufferInverseProjection", ctx.gbuffer_inverse_projection},
        {"u_halfTexel",
         Vec2(1.0f / static_cast<float>(m_ssao.halfW), 1.0f / static_cast<float>(m_ssao.halfH))}};
    (void)Rhi::current_device().graphics().draw_fullscreen(
        {.program = shader->handle(),
         .resources = *m_registry,
         .target = m_registry->fbo("ssao_blur_fbo"),
         .width = ctx.internal_w(),
         .height = ctx.internal_h(),
         .geometry = inputs.shared.quad,
         .state = Rhi::ClearColor{upsample, {}, upsample ? 1u : 0u},
         .binding_exit = Rhi::BindingExit::Keep,
         .textures = {textures, upsample ? 3u : 1u},
         .parameters = {parameters, upsample ? 4u : 1u}});
}
} // namespace Luminumbra::Rendering
