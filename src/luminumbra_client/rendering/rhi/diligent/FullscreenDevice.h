#pragma once

#include "../GraphicsDevice.h"
#include "../Program.h"
#include "ComputeStore.h"
#include "DeviceVk.h"
#include "ImageStore.h"
#include "VulkanGlsl.h"

#include "Buffer.h"
#include "PipelineState.h"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {

// Runs whole fullscreen passes, unchanged, on a Vulkan device. It takes the same
// Draw the OpenGL encoder takes. The handles still come from the caller's registry,
// so each one is first tied to the Vulkan object that stands for it. A handle names
// one generation, so a reloaded program or recreated image must be tied again.
//
// Every fullscreen state is implemented except those that need a window, and so is
// compute. Draws with an index buffer are not. Anything
// else is refused before a command is recorded, and last_refusal() says why.
class FullscreenDevice final : public Device, private CommandEncoder, private UniformReceiver {
public:
    explicit FullscreenDevice(DeviceVk& device);

    // Sources with their includes expanded. False leaves the program unknown.
    bool add_program(ProgramHandle program,
                     std::string_view vertex,
                     std::string_view fragment,
                     std::string& error);
    // Gives the handle an empty image like the one the description makes on OpenGL.
    bool create_texture(TextureHandle handle,
                        const Rendering::TextureDesc& desc,
                        std::uint32_t levels = 1);
    void bind_texture(TextureHandle handle,
                      Diligent::ITexture& texture,
                      Filter filter,
                      Wrap wrap = Wrap::Clamp);
    void bind_target(TargetHandle handle, Diligent::ITexture& texture);
    // Images known by handle. An empty depth handle leaves the target without depth.
    bool bind_target(TargetHandle handle, TextureHandle color, TextureHandle depth = {});
    // The same for a target the resolve pass fills through its named outputs.
    void bind_empty_target(TargetHandle handle);
    // Four corners as a strip: position in three floats, then two for UV.
    bool bind_quad(GeometryHandle handle, std::span<const float, 20> vertices);
    // Twelve triangles around the camera, position only.
    bool bind_dome(GeometryHandle handle, std::span<const float, 108> vertices);

    // Null if the handle was never tied.
    Diligent::ITexture* texture(TextureHandle handle) const;
    ImageStore& images() {
        return images_;
    }
    ComputeStore& compute() {
        return compute_;
    }

    Capabilities capabilities() const override;
    CommandEncoder& graphics() override {
        return *this;
    }
    UniformReceiver* uniforms() override {
        return this;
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

    enum class Blending {
        Replace,
        Additive,
        SourceAlpha
    };
    enum class DepthTest {
        None,
        GreaterEqual,
        Less
    };
    // Fixed state, and the key of a pipeline together with the program.
    struct State {
        std::array<Diligent::TEXTURE_FORMAT, 3> formats{};
        Diligent::TEXTURE_FORMAT depth_format{};
        Blending blending = Blending::Replace;
        DepthTest depth_test = DepthTest::None;
        std::uint8_t color_mask = 0xf; // Of the first output.
        bool masks = false;            // Outputs two and three gather coverage.
        std::uint32_t vertices = 4;    // 4 quad, 36 dome, 3 no vertex buffer.

        bool operator==(const State&) const = default;
    };
    struct Pipeline {
        State key;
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
    struct Geometry {
        GeometryHandle handle;
        Ref<Diligent::IBuffer> vertices;
        std::uint32_t count = 0;
    };
    // One draw or copy with nothing left to decide. Recording it cannot fail.
    struct Step {
        State state;
        std::array<Diligent::ITexture*, 3> outputs{};
        Diligent::ITexture* depth = nullptr;
        std::array<const float*, 3> clears{};
        bool clear_depth = false;
        float furthest_depth = 1;
        Extent extent{};
        Diligent::IBuffer* vertices = nullptr;
        // Filled in by prepare().
        Diligent::IPipelineState* pipeline = nullptr;
        Ref<Diligent::IShaderResourceBinding> resources;
        Diligent::IBuffer* uniforms = nullptr;
        std::vector<std::byte> values;
        // A copy has these and no pipeline. Its extent is the copied region.
        Diligent::ITexture* source = nullptr;
        Diligent::ITexture* destination = nullptr;
    };
    using Views = std::vector<Ref<Diligent::ITextureView>>;
    using Steps = std::vector<Step>;

    static constexpr std::uint32_t quad_vertices = 4;
    static constexpr std::uint32_t dome_vertices = 36;

    bool refuse(std::string reason);
    bool bind_vertices(GeometryHandle handle, std::span<const float> vertices, std::uint32_t count);
    bool link(Program& program, std::string& error);
    void
    set_uniform(ProgramHandle program, std::string_view name, const UniformWrite& value) override;
    Diligent::IPipelineState* pipeline(Program& program, const State& key);
    bool
    resolve_inputs(const Program& program, std::span<const SampledTexture> textures, Views& views);
    bool resolve_masks(const Draw& draw, bool writes, Step& step);
    // Checks the attachments, then makes the pipeline and bindings.
    bool prepare(Program& program, const Views& views, Step step, Steps& steps);
    // A plain copy if size and format allow it, else a draw that scales.
    bool copy_image(Diligent::ITexture* from,
                    Extent from_extent,
                    Diligent::ITexture* to,
                    Extent to_extent,
                    Filter filter,
                    const float* clear,
                    Steps& steps);
    bool
    copy_depth_image(Diligent::ITexture* from, Diligent::ITexture* to, Extent extent, Steps& steps);
    bool plan(const Draw& draw, Program& program, const ImageStore::Target& target, Steps& steps);
    bool plan_resolve(const Draw& draw,
                      Program& program,
                      const Resolve& state,
                      Views views,
                      const Step& base,
                      Steps& steps);
    void record(const Steps& steps);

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
    ImageStore images_;
    ComputeStore compute_;
    std::vector<Program> programs_;
    std::vector<Geometry> geometry_;
    Program scaled_copy_; // Built on first use.
    std::string parameter_error_;
    std::string refusal_;
    std::uint64_t draws_ = 0;
};

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
