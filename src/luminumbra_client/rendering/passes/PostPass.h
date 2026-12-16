#pragma once
#include "../PassShaderLayouts.h"
#include "../Shader.h"
#include "../rhi/DrawResources.h"
#include "FinalBlitPass.h"
#include "PassGlHelpers.h"
#include <stdexcept>
namespace Luminumbra::Rendering {
// The ungraded path uses a filtered blit. Grading samples the same lit
// image with a 3D look table and the shared screen quad.
class PostPass {
public:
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

    void execute(const RenderContext& ctx, Rhi::TargetHandle destination, bool enabled) const {
        if (!enabled) {
            FinalBlitPass{}.execute(ctx, destination);
            return;
        }
        LUMIN_PROFILE_ZONE_N("GL PostPass.execute");
        PassGl::ScopedDebugMarker group("post");
        if (!ctx.registry || !m_shader)
            return;
        const auto inputs = ctx.fullscreen_inputs();
        const Rhi::SampledTexture textures[] = {{"u_scene", inputs.scene.color},
                                                {"u_lookLut", m_lut, Rhi::ViewDimension::Volume3D}};
        (void)Rhi::current_device().graphics().draw_fullscreen(
            {.program = m_shader->handle(),
             .resources = *ctx.registry,
             .target = destination,
             .width = ctx.dest_width(),
             .height = ctx.dest_height(),
             .geometry = inputs.quad,
             .state = Rhi::Presentation{!ctx.offscreen_active},
             .binding_exit = Rhi::BindingExit::Unbind,
             .textures = textures});
    }

private:
    std::unique_ptr<Shader> m_shader;
    Rhi::TextureHandle m_lut = {};
};

} // namespace Luminumbra::Rendering
