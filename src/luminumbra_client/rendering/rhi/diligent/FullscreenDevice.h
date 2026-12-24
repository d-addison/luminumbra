#pragma once

#include "../GraphicsDevice.h"
#include "DeviceVk.h"
#include "VulkanGlsl.h"

#include "Buffer.h"
#include "PipelineState.h"
#include "Sampler.h"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {

enum class Filter {
    Nearest,
    Linear
};

// What a read outside the image returns. Repeat is the OpenGL default.
enum class Wrap {
    Clamp,
    Repeat
};

// Runs whole fullscreen passes, unchanged, on a Vulkan device. It takes the same
// Draw the OpenGL encoder takes. The handles still come from the caller's registry,
// so each one is first tied to the Vulkan object that stands for it. A handle names
// one generation, so a reloaded program or recreated image must be tied again.
//
// Only the Blend and ClearColor states are implemented. Everything else is refused
// before any command is recorded, and last_refusal() says why.
class FullscreenDevice final : public Device, private CommandEncoder {
public:
    explicit FullscreenDevice(DeviceVk& device);

    // Sources with their includes expanded. False leaves the program unknown.
    bool add_program(ProgramHandle program,
                     std::string_view vertex,
                     std::string_view fragment,
                     std::string& error);
    void bind_texture(TextureHandle handle,
                      Diligent::ITexture& texture,
                      Filter filter,
                      Wrap wrap = Wrap::Clamp);
    void bind_target(TargetHandle handle, Diligent::ITexture& texture);
    // Four corners as a strip: position in three floats, then two for UV.
    bool bind_quad(GeometryHandle handle, std::span<const float, 20> vertices);

    Capabilities capabilities() const override;
    CommandEncoder& graphics() override {
        return *this;
    }
    const std::string& last_refusal() const {
        return refusal_;
    }
    std::uint64_t draws() const {
        return draws_;
    }

private:
    template<class T>
    using Ref = Diligent::RefCntAutoPtr<T>;

    struct Pipeline {
        std::array<Diligent::TEXTURE_FORMAT, 3> formats{};
        int blend = 0;
        Ref<Diligent::IPipelineState> state;
    };
    struct Program {
        ProgramHandle handle;
        VulkanProgram source;
        Ref<Diligent::IShader> vertex, fragment;
        Ref<Diligent::IBuffer> uniforms;
        // OpenGL programs keep uniform values between draws, so this does too.
        std::vector<std::byte> values;
        std::vector<Pipeline> pipelines;
    };
    struct Image {
        TextureHandle handle;
        Ref<Diligent::ITexture> texture;
        Ref<Diligent::ITextureView> view;
    };
    struct Target {
        TargetHandle handle;
        Ref<Diligent::ITexture> texture;
    };
    struct Quad {
        GeometryHandle handle;
        Ref<Diligent::IBuffer> vertices;
    };

    bool refuse(std::string reason);
    Diligent::ITextureView* empty_view(ViewDimension dimension);
    Diligent::IPipelineState*
    pipeline(Program& program, const std::array<Diligent::TEXTURE_FORMAT, 3>& formats, int blend);

    bool draw(const Draw& draw) override;
    bool draw_ui(const UiDraw&) override;
    bool dispatch(const ComputeDispatch&) override;
    bool present(const Blit&) override;
    bool copy_depth(const Blit&, bool) override;
    bool copy_color(const RenderResourceRegistry&, TargetHandle, TextureHandle, Extent) override;
    bool draw_shadow(const ShadowDraw&) override;
    bool draw_static(const StaticBatch&) override;
    FoliageResult draw_foliage(const FoliageDraw&) override;
    bool draw_scene(const SceneDraw&) override;
    bool draw_particles(const ParticleDraw&) override;
    bool draw_waterfalls(const WaterfallDraw&) override;
    WaterResult draw_water(const WaterDraw&) override;
    BakedAtlas bake_atlas(const AtlasBake&, std::string& error) override;
    bool begin_gbuffer(const GBufferBegin&) override;
    bool bind_gbuffer(const GBufferProgram&) override;
    bool draw_skinned(const SkinnedDraw&) override;
    bool draw_skinned_caster(const SkinnedCasterDraw&) override;
    bool draw_instances(const InstanceDraw&) override;
    bool draw_casters(const CasterDraw&) override;
    bool draw_impostors(const ImpostorDraw&) override;
    bool draw_glass(const GlassAccum&) override;
    bool resolve_glass(const GlassResolve&) override;

    DeviceVk& device_;
    std::vector<Program> programs_;
    std::vector<Image> images_;
    std::vector<Target> targets_;
    std::vector<Quad> quads_;
    std::array<Ref<Diligent::ISampler>, 4> samplers_; // By filter, then wrap.
    std::array<Ref<Diligent::ITexture>, 3> empty_;    // By dimension: 2D, 3D, 2D array.
    std::string refusal_;
    std::uint64_t draws_ = 0;
};

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
