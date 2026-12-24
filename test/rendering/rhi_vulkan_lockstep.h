#pragma once

#include "rhi_vulkan_mirror.h"

#include "luminumbra_client/rendering/ShaderSource.h"
#include "luminumbra_client/rendering/rhi/AtlasBake.h"
#include "luminumbra_client/rendering/rhi/Compute.h"
#include "luminumbra_client/rendering/rhi/FoliageDraw.h"
#include "luminumbra_client/rendering/rhi/WaterDraw.h"
#include "luminumbra_client/rendering/rhi/gl/FrameBuffers.h"
#include "luminumbra_client/rendering/rhi/gl/LegacyResources.h"

#include <bit>
#include <filesystem>
#include <functional>
#include <map>

namespace VulkanTest {

// Sits between a pass and OpenGL. Every command goes to OpenGL as usual and then to
// Vulkan with the same inputs, and what the command wrote is compared at once. The
// pass needs no accessor for its private images, buffers or programs, and a
// difference is reported at the first command that causes it.
class VulkanLockstep : public VulkanParity,
                       public Rhi::Device,
                       private Rhi::CommandEncoder,
                       private Rhi::UniformReceiver {
protected:
    void SetUp() override {
        VulkanParity::SetUp();
        opengl_ = &Rhi::current_device();
    }

    // Shader file of each compute program, by the label its pass gives it.
    void compute_source(const std::string& label, const char* file) {
        const auto path = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "res/shaders" / file;
        std::string text, error;
        ASSERT_TRUE(LoadShaderSource(path.string().c_str(), text, error)) << error;
        compute_text(label, std::move(text));
    }
    void compute_text(const std::string& label, std::string text) {
        compute_sources_[label] = std::move(text);
    }

    // Runs a pass. At least one command must have been compared.
    void lockstep(const std::function<void()>& pass) {
        const auto before = compared_;
        {
            const Rhi::DeviceScope scope(*this);
            pass();
        }
        EXPECT_GT(compared_, before) << "no command reached Vulkan";
    }

    float image_tolerance = 0;
    float buffer_tolerance = 0;
    bool expect_accepted = true; // False for tests of commands both must refuse.

    // Puts a buffer whose order the shader leaves open into a fixed order first.
    // The key is the program label and the binding.
    using Arrange = std::function<void(std::vector<std::byte>&)>;
    std::map<std::pair<std::string, unsigned>, Arrange> arrange;

    std::size_t compared() const {
        return compared_;
    }

private:
    Rhi::Capabilities capabilities() const override {
        return opengl_->capabilities();
    }
    Rhi::CommandEncoder& graphics() override {
        return *this;
    }
    Rhi::UniformReceiver* uniforms() override {
        return this;
    }
    // Compute passes keep their parameters in the command, so these are for draws.
    void set_uniform(Rhi::ProgramHandle program,
                     std::string_view name,
                     const Rhi::UniformWrite& value) override {
        const Rhi::DeviceScope scope(*opengl_);
        std::visit([&](const auto& given) { Rhi::set_uniform(program, name, given); }, value);
    }

    static std::string label_of(Rhi::ProgramHandle program) {
        std::array<char, 128> text{};
        glGetObjectLabel(GL_PROGRAM,
                         Rhi::Gl::program_name(program),
                         static_cast<GLsizei>(text.size()),
                         nullptr,
                         text.data());
        return text.data();
    }

    bool know_program(Rhi::ProgramHandle program) {
        if (std::ranges::find(programs_, program) != programs_.end())
            return true;
        const auto* bindings = Rhi::Gl::compute_bindings(program);
        const auto label = label_of(program);
        const auto source = compute_sources_.find(label);
        if (!bindings || source == compute_sources_.end()) {
            ADD_FAILURE() << "no source for compute program '" << label << "'";
            return false;
        }
        std::string error;
        if (!draws->compute().add_program(program, source->second, bindings->layout, error)) {
            ADD_FAILURE() << label << ": " << error;
            return false;
        }
        programs_.push_back(program);
        return true;
    }

    bool know_storage(Rhi::TextureHandle handle) {
        if (draws->images().find(handle))
            return true;
        const auto from = shape(Rhi::Gl::image_name(handle));
        if (!from.format)
            return false;
        Rhi::ImageDesc desc{from.format->internal == GL_R32F ? Rhi::ImageFormat::R32Float
                                                             : Rhi::ImageFormat::Rgba16Float,
                            static_cast<unsigned>(from.width),
                            static_cast<unsigned>(from.height),
                            static_cast<unsigned>(std::max(from.depth, 1)),
                            static_cast<unsigned>(from.levels),
                            from.target == GL_TEXTURE_3D ? Rhi::ViewDimension::Volume3D
                                                         : Rhi::ViewDimension::Image2D};
        return draws->images().create(handle, desc, "Lockstep storage");
    }

    static std::vector<std::byte> gl_buffer(Rhi::BufferHandle handle) {
        const auto name = Rhi::Gl::buffer_name(handle);
        GLint64 size = 0;
        glGetNamedBufferParameteri64v(name, GL_BUFFER_SIZE, &size);
        std::vector<std::byte> result(static_cast<std::size_t>(size));
        glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
        glGetNamedBufferSubData(name, 0, size, result.data());
        return result;
    }

    // The CPU may have written to the buffer since the last command.
    bool send_buffer(Rhi::BufferHandle handle) {
        const auto bytes = gl_buffer(handle);
        if (draws->compute().find(handle))
            return draws->compute().update(handle, 0, bytes);
        // Usage is not visible here. Indirect allows the most for a compute output
        // except vertex, which is told apart when a draw needs it.
        return draws->compute().create_buffer(
            handle, bytes.size(), usage_of(handle), "Lockstep buffer", bytes);
    }
    static Rhi::BufferUsage usage_of(Rhi::BufferHandle handle) {
        using enum Rhi::BufferUsage;
        for (const auto usage : {Storage, ReadbackSource, Vertex, Indirect})
            if (Rhi::Gl::transitioned_buffer(handle, usage, Rhi::NextUse::None, 0))
                return usage;
        return Storage;
    }

    // A word that is no ordinary float is an integer, and must be equal.
    void expect_same_words(std::span<const std::byte> actual,
                           std::span<const std::byte> expected,
                           const std::string& what) {
        ASSERT_GE(actual.size(), expected.size()) << what;
        for (std::size_t at = 0; at + 4 <= expected.size(); at += 4) {
            std::uint32_t one = 0, other = 0;
            std::memcpy(&one, actual.data() + at, 4);
            std::memcpy(&other, expected.data() + at, 4);
            if (one == other)
                continue;
            const auto a = std::bit_cast<float>(one), b = std::bit_cast<float>(other);
            const bool close =
                std::isnormal(a) && std::isnormal(b) &&
                std::abs(a - b) <=
                    buffer_tolerance * std::max(1.f, std::max(std::abs(a), std::abs(b)));
            if (!close) {
                ADD_FAILURE() << what << " word " << at / 4 << ": Vulkan " << one << " (" << a
                              << "), OpenGL " << other << " (" << b << ")";
                return;
            }
        }
    }

    bool dispatch(const Rhi::ComputeDispatch& command) override {
        const auto label = label_of(command.program);
        SCOPED_TRACE(label + " dispatch " + std::to_string(compared_));
        bool ready = know_program(command.program);
        for (const auto& sample : command.samples) {
            if (!sample.texture)
                continue;
            if (Rhi::Gl::image_name(sample.texture)) {
                ready = know_storage(sample.texture) && ready;
            } else if (gl_name(sample.texture)) {
                if (!draws->images().find(sample.texture))
                    mirror(sample.texture, "Lockstep input");
                else
                    refresh(sample.texture);
            }
        }
        for (const auto& image : command.images)
            ready = know_storage(image.texture) && ready;
        for (const auto& buffer : command.buffers)
            ready = send_buffer(buffer.buffer) && ready;
        EXPECT_TRUE(ready) << "the inputs could not be copied";

        const bool accepted = opengl_->graphics().dispatch(command);
        const bool same = draws->graphics().dispatch(command);
        EXPECT_EQ(same, accepted) << draws->last_refusal();
        EXPECT_EQ(accepted, expect_accepted);
        ++compared_;
        const auto* bindings = Rhi::Gl::compute_bindings(command.program);
        if (!accepted || !same || !bindings)
            return accepted;
        glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
        for (std::size_t i = 0; i < command.images.size(); ++i) {
            if (bindings->layout.images[i].access == Rhi::Access::Read)
                continue;
            const auto& view = command.images[i];
            const auto name = Rhi::Gl::image_name(view.texture);
            const auto from = shape(name);
            const auto& layout = from.format->layout;
            expect_same(
                channels(vulkan->read(*draws->texture(view.texture), layout.texel(), view.level),
                         layout),
                channels(gl_bytes(name, from, static_cast<int>(view.level)), layout),
                image_tolerance,
                (label + " image " + std::to_string(i) + " level " + std::to_string(view.level))
                    .c_str());
        }
        for (std::size_t i = 0; i < command.buffers.size(); ++i) {
            const auto& slot = bindings->layout.buffers[i];
            if (slot.access == Rhi::Access::Read)
                continue;
            auto actual = vulkan->read(*draws->compute().find(command.buffers[i].buffer)->buffer);
            auto expected = gl_buffer(command.buffers[i].buffer);
            actual.resize(std::min(actual.size(), expected.size()));
            const auto order = arrange.find({label, static_cast<unsigned>(slot.binding)});
            if (order != arrange.end()) {
                order->second(actual);
                order->second(expected);
            }
            expect_same_words(actual, expected, label + " buffer " + std::to_string(slot.binding));
        }
        return accepted;
    }

    template<class Run>
    auto on_opengl(const Run& run) {
        const Rhi::DeviceScope scope(*opengl_);
        return run(opengl_->graphics());
    }

    // Not compared here. They still run, so a pass that mixes commands works.
    bool draw(const Rhi::Draw& command) override {
        return on_opengl([&](auto& encoder) { return encoder.draw(command); });
    }
    bool draw_ui(const Rhi::UiDraw& command) override {
        return on_opengl([&](auto& encoder) { return encoder.draw_ui(command); });
    }
    bool present(const Rhi::Blit& command) override {
        return on_opengl([&](auto& encoder) { return encoder.present(command); });
    }
    bool copy_depth(const Rhi::Blit& command, bool copied) override {
        return on_opengl([&](auto& encoder) { return encoder.copy_depth(command, copied); });
    }
    bool copy_color(const RenderResourceRegistry& resources,
                    Rhi::TargetHandle from,
                    Rhi::TextureHandle to,
                    Rhi::Extent extent) override {
        return on_opengl(
            [&](auto& encoder) { return encoder.copy_color(resources, from, to, extent); });
    }
    bool draw_shadow(const Rhi::ShadowDraw& command) override {
        return on_opengl([&](auto& encoder) { return encoder.draw_shadow(command); });
    }
    bool draw_static(const Rhi::StaticBatch& command) override {
        return on_opengl([&](auto& encoder) { return encoder.draw_static(command); });
    }
    Rhi::FoliageResult draw_foliage(const Rhi::FoliageDraw& command) override {
        return on_opengl([&](auto& encoder) { return encoder.draw_foliage(command); });
    }
    bool draw_scene(const Rhi::SceneDraw& command) override {
        return on_opengl([&](auto& encoder) { return encoder.draw_scene(command); });
    }
    bool draw_particles(const Rhi::ParticleDraw& command) override {
        return on_opengl([&](auto& encoder) { return encoder.draw_particles(command); });
    }
    bool draw_waterfalls(const Rhi::WaterfallDraw& command) override {
        return on_opengl([&](auto& encoder) { return encoder.draw_waterfalls(command); });
    }
    Rhi::WaterResult draw_water(const Rhi::WaterDraw& command) override {
        return on_opengl([&](auto& encoder) { return encoder.draw_water(command); });
    }
    Rhi::BakedAtlas bake_atlas(const Rhi::AtlasBake& command, std::string& error) override {
        return on_opengl([&](auto& encoder) { return encoder.bake_atlas(command, error); });
    }
    bool begin_gbuffer(const Rhi::GBufferBegin& command) override {
        return on_opengl([&](auto& encoder) { return encoder.begin_gbuffer(command); });
    }
    bool bind_gbuffer(const Rhi::GBufferProgram& command) override {
        return on_opengl([&](auto& encoder) { return encoder.bind_gbuffer(command); });
    }
    bool draw_skinned(const Rhi::SkinnedDraw& command) override {
        return on_opengl([&](auto& encoder) { return encoder.draw_skinned(command); });
    }
    bool draw_skinned_caster(const Rhi::SkinnedCasterDraw& command) override {
        return on_opengl([&](auto& encoder) { return encoder.draw_skinned_caster(command); });
    }
    bool draw_instances(const Rhi::InstanceDraw& command) override {
        return on_opengl([&](auto& encoder) { return encoder.draw_instances(command); });
    }
    bool draw_casters(const Rhi::CasterDraw& command) override {
        return on_opengl([&](auto& encoder) { return encoder.draw_casters(command); });
    }
    bool draw_impostors(const Rhi::ImpostorDraw& command) override {
        return on_opengl([&](auto& encoder) { return encoder.draw_impostors(command); });
    }
    bool draw_glass(const Rhi::GlassAccum& command) override {
        return on_opengl([&](auto& encoder) { return encoder.draw_glass(command); });
    }
    bool resolve_glass(const Rhi::GlassResolve& command) override {
        return on_opengl([&](auto& encoder) { return encoder.resolve_glass(command); });
    }

    Rhi::Device* opengl_ = nullptr;
    std::map<std::string, std::string> compute_sources_;
    std::vector<Rhi::ProgramHandle> programs_;
    std::size_t compared_ = 0;
};
} // namespace VulkanTest
