#pragma once

#include "rhi_vulkan_draw_mirror.h"

#include "luminumbra_client/rendering/GBuffer.h"
#include "luminumbra_client/rendering/ShaderSource.h"
#include "luminumbra_client/rendering/passes/StaticDrawPass.h"
#include "luminumbra_client/rendering/rhi/AsyncReadbackRing.h"
#include "luminumbra_client/rendering/rhi/AtlasBake.h"
#include "luminumbra_client/rendering/rhi/Compute.h"
#include "luminumbra_client/rendering/rhi/DecalBoxDraw.h"
#include "luminumbra_client/rendering/rhi/FoliageDraw.h"
#include "luminumbra_client/rendering/rhi/GBufferDraw.h"
#include "luminumbra_client/rendering/rhi/GlassDraw.h"
#include "luminumbra_client/rendering/rhi/ParticleDraw.h"
#include "luminumbra_client/rendering/rhi/SceneDraw.h"
#include "luminumbra_client/rendering/rhi/ShadowDraw.h"
#include "luminumbra_client/rendering/rhi/TerrainPool.h"
#include "luminumbra_client/rendering/rhi/UiBackend.h"
#include "luminumbra_client/rendering/rhi/WaterDraw.h"
#include "luminumbra_client/rendering/rhi/WaterfallDraw.h"
#include "luminumbra_client/rendering/rhi/gl/FrameBuffers.h"
#include "luminumbra_client/rendering/rhi/gl/LegacyResources.h"

#include <bit>
#include <exception>
#include <filesystem>
#include <functional>
#include <map>
#include <stdexcept>

namespace VulkanTest {

// Sits between a pass and OpenGL. Every command goes to OpenGL as usual and then to
// Vulkan with the same inputs, and what the command wrote is compared at once. The
// pass needs no accessor for its private images, buffers or programs, and a
// difference is reported at the first command that causes it.
class VulkanLockstep : public VulkanDrawMirror,
                       public Rhi::Device,
                       private Rhi::CommandEncoder,
                       private Rhi::UniformReceiver {
protected:
    void SetUp() override {
        VulkanDrawMirror::SetUp();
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

    // The vertex buffers behind a particle handle: instances, then history.
    std::function<std::array<GLuint, 2>(std::size_t ring)> particle_buffers;

    // The plants last uploaded behind a foliage handle. Unused if a compute pass made them.
    std::vector<Rhi::FoliageInstance> blades;
    // Takes the vertices of plants on Vulkan. Without it a draw that asks for them is refused.
    std::optional<Rhi::AsyncReadbackRing> vulkan_vertices;

    std::size_t compared() const {
        return compared_;
    }
    std::size_t skinned() const {
        return skinned_;
    }
    std::size_t instanced() const {
        return instanced_;
    }
    std::size_t impostors() const {
        return impostors_;
    }
    std::size_t shadow_casters() const {
        return shadow_casters_;
    }
    std::size_t local_shadows() const {
        return local_shadows_;
    }
    std::size_t scene_draws() const {
        return scene_draws_;
    }
    std::size_t static_scenes() const {
        return static_scenes_;
    }
    std::size_t decal_draws() const {
        return decal_draws_;
    }
    std::size_t terrain_draws() const {
        return terrain_draws_;
    }
    std::size_t ui_draws() const {
        return ui_draws_;
    }
    std::size_t window_draws() const {
        return window_draws_;
    }

    // Stands in for a window of the size of the OpenGL one. Without it, whatever the UI
    // sends to the window only goes to OpenGL.
    void open_window(unsigned width, unsigned height, bool with_depth = false) {
        window_ = vulkan->create_target(
            "Lockstep window", width, height, Diligent::TEX_FORMAT_RGBA8_UNORM);
        ASSERT_TRUE(window_);
        ASSERT_TRUE(draws->bind_window(*window_, with_depth));
    }
    // Both windows. The OpenGL one always has a depth buffer, which hides nothing yet.
    void clear_windows(const std::array<float, 4>& color) {
        glClearNamedFramebufferfv(0, GL_COLOR, 0, color.data());
        glDepthMask(GL_TRUE);
        const float far_away = 0;
        glClearNamedFramebufferfv(0, GL_DEPTH, 0, &far_away);
        draws->clear_window(color);
    }

    // For the terrain callback of a pass. The stream talks to OpenGL directly, so it is
    // called here once for each device. A stream that leaves out hidden chunks keeps
    // images of its device, so Vulkan then needs one of its own. The last argument has the
    // triangles counted, and hears when each device is done.
    void submit_terrain(Rhi::TerrainPool& pool,
                        Rhi::TerrainStream& stream,
                        const Rhi::TerrainStream::Submission& submission,
                        Rhi::TerrainStream* on_vulkan = nullptr,
                        const std::function<void(bool vulkan)>& submitted = {}) {
        const auto submit = [&](auto&) {
            const bool second = on_vulkan && &Rhi::current_device() == draws.get();
            auto& used = second ? *on_vulkan : stream;
            if (submitted) {
                {
                    const Rhi::TerrainStream::PrimitiveScope counting(used);
                    used.submit(pool, submission);
                }
                submitted(second);
            } else {
                used.submit(pool, submission);
            }
            return true;
        };
        if (&Rhi::current_device() == draws.get()) {
            submit(*this);
            return;
        }
        begin_command();
        for (const auto& block : pool.blocks())
            if (block.geometry)
                mirror_mesh(block.geometry,
                            Resources::terrain_names(pool, block.geometry).vao,
                            false,
                            false,
                            block.vertex_high_water,
                            block.index_high_water);
        ++terrain_draws_;
        if (in_shadow_) { // The shadow draw around it compares the images.
            const Rhi::DeviceScope scope(*opengl_);
            submit(*this);
            return;
        }
        ASSERT_TRUE(terrain_program_) << "no pass is drawing terrain";
        const auto label = "terrain " + std::to_string(compared_);
        SCOPED_TRACE(label);
        const auto written = mirror_gbuffer(*terrain_program_);
        {
            // The images above may be new ones.
            const Rhi::DeviceScope scope(*draws);
            ASSERT_TRUE(draws->graphics().bind_gbuffer(*terrain_program_));
        }
        compare_gbuffer(written, label, submit);
        // The stream does not say whether its draws were accepted.
        EXPECT_EQ(draws->last_refusal(), "");
    }

    // The program of the pass that is drawing terrain.
    Rhi::ProgramHandle terrain_program() const {
        return terrain_program_ ? terrain_program_->program : Rhi::ProgramHandle{};
    }

    // For the distant land callback of a pass. The driver under it draws on both devices.
    template<class Submit>
    auto submit_far_land(const Submit& submit) {
        begin_command();
        const auto label = "distant land " + std::to_string(compared_);
        SCOPED_TRACE(label);
        std::vector<Rhi::TextureHandle> written;
        EXPECT_TRUE(terrain_program_) << "no pass is drawing terrain";
        if (terrain_program_) {
            written = mirror_gbuffer(*terrain_program_);
            const Rhi::DeviceScope scope(*draws);
            EXPECT_TRUE(draws->graphics().bind_gbuffer(*terrain_program_));
        }
        const auto result = submit();
        ++compared_;
        EXPECT_EQ(draws->last_refusal(), "");
        for (std::size_t i = 0; i < written.size(); ++i)
            compare_image(written[i], image_tolerance, label + " scene image " + std::to_string(i));
        return result;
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
        {
            const Rhi::DeviceScope scope(*opengl_);
            std::visit([&](const auto& given) { Rhi::set_uniform(program, name, given); }, value);
        }
        if (mirror_program(program))
            static_cast<Rhi::Device&>(*draws).uniforms()->set_uniform(program, name, value);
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

    template<class Run>
    auto on_both(const Run& run) {
        auto expected = on_opengl(run);
        const Rhi::DeviceScope scope(*draws);
        auto actual = run(draws->graphics());
        ++compared_;
        return std::pair{std::move(expected), std::move(actual)};
    }
    void expect_outcome(bool vulkan_accepted, bool opengl_accepted) {
        EXPECT_EQ(vulkan_accepted, opengl_accepted) << draws->last_refusal();
        EXPECT_EQ(opengl_accepted, expect_accepted);
    }

    // The resolve has tests of its own.
    bool draw(const Rhi::Draw& command) override {
        const auto* shown = std::get_if<Rhi::Presentation>(&command.state);
        const auto run = [&](auto& encoder) {
            return encoder.draw(command);
        };
        const bool window = shown && shown->window;
        if (std::holds_alternative<Rhi::Resolve>(command.state) || (window && !window_))
            return on_opengl(run);
        begin_command();
        const auto label = "draw " + std::to_string(compared_);
        SCOPED_TRACE(label);
        const auto* deferred = std::get_if<Rhi::Deferred>(&command.state);
        const auto* overlay = std::get_if<Rhi::Overlay>(&command.state);
        std::vector<Rhi::TextureHandle> written;
        EXPECT_TRUE(mirror_program(command.program));
        mirror_images(command.textures);
        mirror_mesh(command.geometry, !std::holds_alternative<Rhi::Dome>(command.state));
        if (!window)
            written.push_back(mirror_target(command.target));
        for (const auto mask : {command.transparency.reactive,
                                command.transparency.composition,
                                command.transparency.disocclusion}) {
            mirror_image(mask, "Lockstep mask");
            written.push_back(mask);
        }
        if (deferred) {
            if (deferred->second_output_program) {
                EXPECT_TRUE(mirror_program(deferred->second_output_program));
            }
            if (deferred->copy_depth_from)
                mirror_target(deferred->copy_depth_from);
            mirror_image(deferred->second_color, "Lockstep second color");
            mirror_image(deferred->retained_array, "Lockstep array");
            written.push_back(deferred->second_color);
        }
        if (overlay) {
            mirror_image(overlay->snapshot, "Lockstep snapshot");
            mirror_image(overlay->retained_position, "Lockstep position");
            written.push_back(overlay->snapshot);
        }
        const auto [accepted, same] = on_both(run);
        expect_outcome(same, accepted);
        if (accepted && same)
            for (std::size_t i = 0; i < written.size(); ++i)
                if (written[i])
                    compare_image(
                        written[i], image_tolerance, label + " output " + std::to_string(i));
        if (accepted && same && window)
            compare_window(label);
        return accepted;
    }

    Rhi::WaterResult draw_water(const Rhi::WaterDraw& command) override {
        begin_command();
        const auto label = "water " + std::to_string(compared_);
        SCOPED_TRACE(label);
        EXPECT_TRUE(mirror_program(command.program));
        mirror_images(command.textures);
        for (const auto& item : command.items)
            mirror_mesh(item.geometry);
        const auto color = mirror_target(command.target);
        Rhi::TextureHandle pattern_image;
        if (command.caustics.target) {
            EXPECT_TRUE(mirror_program(command.caustics.program));
            mirror_mesh(command.caustics.quad, true);
            pattern_image = mirror_target(command.caustics.target);
        }
        const auto motion = command.motion.motion_vectors;
        if (motion) {
            EXPECT_TRUE(mirror_program(command.motion.program));
            mirror_images(command.motion.textures);
            mirror_image(motion, "Lockstep motion");
        }
        auto [expected, actual] =
            on_both([&](auto& encoder) { return encoder.draw_water(command); });
        EXPECT_EQ(actual.stats.water_draws, expected.stats.water_draws) << draws->last_refusal();
        EXPECT_EQ(actual.stats.water_indices, expected.stats.water_indices);
        EXPECT_EQ(actual.generated, expected.generated);
        EXPECT_EQ(actual.motion_written, expected.motion_written);
        EXPECT_EQ(actual.visibility.width, expected.visibility.width);
        EXPECT_EQ(actual.visibility.height, expected.visibility.height);
        EXPECT_EQ(actual.visibility.pixels, expected.visibility.pixels);
        compare_image(color, image_tolerance, label + " color");
        if (pattern_image)
            compare_image(pattern_image, 1.5f / 255, label + " caustics");
        if (motion)
            compare_image(motion, image_tolerance, label + " motion");
        return std::move(expected);
    }

    // The caller must already have given Vulkan the geometry.
    bool draw_waterfalls(const Rhi::WaterfallDraw& command) override {
        begin_command();
        const auto label = "waterfalls " + std::to_string(compared_);
        SCOPED_TRACE(label);
        EXPECT_TRUE(mirror_program(command.program));
        Rhi::TextureHandle color; // None when the sheets go to the window.
        if (command.target || !command.window)
            color = mirror_target(command.target);
        std::vector<unsigned char> submitted(command.submitted.begin(), command.submitted.end());
        const auto accepted =
            on_opengl([&](auto& encoder) { return encoder.draw_waterfalls(command); });
        auto again = command;
        again.submitted = submitted;
        const Rhi::DeviceScope scope(*draws);
        const bool same = draws->graphics().draw_waterfalls(again);
        ++compared_;
        expect_outcome(same, accepted);
        EXPECT_TRUE(std::ranges::equal(submitted, command.submitted));
        if (color)
            compare_image(color, image_tolerance, label + " color");
        if (command.window && accepted && same)
            compare_window(label);
        return accepted;
    }

    bool draw_particles(const Rhi::ParticleDraw& command) override {
        begin_command();
        const auto label = "particles " + std::to_string(compared_);
        SCOPED_TRACE(label);
        EXPECT_TRUE(mirror_program(command.program));
        mirror_images(command.textures);
        const auto color = mirror_target(command.target);
        mirror_image(command.motion_target, "Lockstep motion");
        send_particles(command);
        const auto [accepted, same] =
            on_both([&](auto& encoder) { return encoder.draw_particles(command); });
        expect_outcome(same, accepted);
        compare_image(color, image_tolerance, label + " color");
        if (command.motion_target)
            compare_image(command.motion_target, image_tolerance, label + " motion");
        return accepted;
    }
    void send_particles(const Rhi::ParticleDraw& command) {
        ASSERT_TRUE(particle_buffers) << "the test must name the particle buffers";
        const auto names = particle_buffers(command.ring);
        std::vector<Rhi::ParticleInstance> instances(command.count);
        std::vector<Rhi::ParticleMotionHistory> history(command.count);
        const auto fetch = [](GLuint name, auto& records) {
            const auto bytes = buffer_bytes(name, 0);
            const auto wanted = std::as_writable_bytes(std::span(records));
            ASSERT_GE(bytes.size(), wanted.size());
            std::memcpy(wanted.data(), bytes.data(), wanted.size());
        };
        fetch(names[0], instances);
        fetch(names[1], history);
        EXPECT_TRUE(draws->write_particles(command.geometry, command.ring, instances, history));
    }

    // The two images that gather the glass are private, so the resolve is what shows
    // whether they agree.
    bool draw_glass(const Rhi::GlassAccum& command) override {
        begin_command();
        const auto label = "glass " + std::to_string(compared_);
        SCOPED_TRACE(label);
        EXPECT_TRUE(mirror_program(command.program));
        for (const auto image : {command.opaque, command.sampled_depth, command.motion})
            mirror_image(image, "Lockstep glass input");
        mirror_masks(command.transparency);
        mirror_depth(command.depth);
        if (!command.panes.empty())
            mirror_mesh(command.pane);
        for (const auto& batch : command.meshes.runtime)
            mirror_runtime_mesh(batch.geometry);
        const auto [accepted, same] =
            on_both([&](auto& encoder) { return encoder.draw_glass(command); });
        expect_outcome(same, accepted);
        if (accepted && same && command.transparency)
            compare_image(
                command.transparency.disocclusion, image_tolerance, label + " layer count");
        return accepted;
    }
    bool resolve_glass(const Rhi::GlassResolve& command) override {
        begin_command();
        const auto label = "glass resolve " + std::to_string(compared_);
        SCOPED_TRACE(label);
        EXPECT_TRUE(mirror_program(command.program));
        mirror_masks(command.transparency);
        mirror_mesh(command.quad, true);
        const auto color = mirror_target(command.destination);
        const auto [accepted, same] =
            on_both([&](auto& encoder) { return encoder.resolve_glass(command); });
        expect_outcome(same, accepted);
        if (!accepted || !same)
            return accepted;
        compare_image(color, image_tolerance, label + " color");
        if (command.transparency) {
            compare_image(command.transparency.reactive, image_tolerance, label + " reactive");
            compare_image(
                command.transparency.composition, image_tolerance, label + " composition");
        }
        return accepted;
    }
    void mirror_masks(const Rhi::TransparencyMasks& masks) {
        for (const auto mask : {masks.reactive, masks.composition, masks.disocclusion})
            mirror_image(mask, "Lockstep mask");
    }

    // The UI makes its own objects. OpenGL has them already when this hears of them.
    class UiObjects final : public Rhi::UiBackend {
    public:
        explicit UiObjects(VulkanLockstep& owner)
            : owner_(owner) {}
        bool add_ui_program(Rhi::ProgramHandle program,
                            std::string_view vertex,
                            std::string_view fragment,
                            std::string& error) override {
            const bool added = vulkan().add_ui_program(program, vertex, fragment, error);
            EXPECT_TRUE(added) << error;
            return added;
        }
        void set_ui_parameter(Rhi::ProgramHandle program,
                              std::string_view name,
                              std::span<const float> values) override {
            vulkan().set_ui_parameter(program, name, values);
        }
        void
        set_ui_parameter(Rhi::ProgramHandle program, std::string_view name, int value) override {
            vulkan().set_ui_parameter(program, name, value);
        }
        bool create_ui_mesh(Rhi::GeometryHandle mesh,
                            std::span<const std::byte> vertices,
                            std::span<const int> indices) override {
            return made(vulkan().create_ui_mesh(mesh, vertices, indices));
        }
        bool create_ui_texture(Rhi::TextureHandle texture,
                               std::span<const unsigned char> pixels,
                               int width,
                               int height) override {
            return made(vulkan().create_ui_texture(texture, pixels, width, height));
        }
        bool create_ui_layer(const Layer& layer) override {
            owner_.layers_.emplace_back(layer.target, layer.image);
            return made(vulkan().create_ui_layer(layer));
        }
        void release_ui(Rhi::GeometryHandle mesh) override {
            vulkan().release_ui(mesh);
        }
        void release_ui(Rhi::TextureHandle texture) override {
            vulkan().release_ui(texture);
        }
        void release_ui(Rhi::DepthHandle stencil) override {
            vulkan().release_ui(stencil);
        }
        void release_ui(Rhi::TargetHandle target) override {
            std::erase_if(owner_.layers_, [&](const auto& layer) { return layer.first == target; });
            vulkan().release_ui(target);
        }

    private:
        Rhi::UiBackend& vulkan() {
            return *static_cast<Rhi::Device&>(*owner_.draws).ui();
        }
        bool made(bool success) {
            EXPECT_TRUE(success) << owner_.draws->last_refusal();
            return success;
        }
        VulkanLockstep& owner_;
    };
    Rhi::UiBackend* ui() override {
        return &ui_objects_;
    }

    bool draw_ui(const Rhi::UiDraw& command) override {
        const auto accepted = ui_command(
            "UI draw ", command, [&](auto& encoder) { return encoder.draw_ui(command); });
        ui_draws_ += accepted;
        window_draws_ += accepted && command.window && window_;
        return accepted;
    }
    bool clear_ui(const Rhi::UiClear& command) override {
        return ui_command(
            "UI clear ", command, [&](auto& encoder) { return encoder.clear_ui(command); });
    }
    template<class Command, class Run>
    bool ui_command(const char* what, const Command& command, const Run& run) {
        if (command.window && !window_)
            return on_opengl(run);
        const auto label = what + std::to_string(compared_);
        SCOPED_TRACE(label);
        const auto [accepted, same] = on_both(run);
        expect_outcome(same, accepted);
        if (accepted && same) {
            if (command.window)
                compare_window(label);
            else
                compare_ui_image(command.resources, layer_image(command.target), label);
        }
        return accepted;
    }
    bool copy_ui(const Rhi::UiCopy& command) override {
        const auto label = "UI copy " + std::to_string(compared_);
        SCOPED_TRACE(label);
        const auto [accepted, same] =
            on_both([&](auto& encoder) { return encoder.copy_ui(command); });
        expect_outcome(same, accepted);
        if (accepted && same)
            compare_ui_image(command.resources,
                             command.texture ? command.texture : layer_image(command.destination),
                             label);
        return accepted;
    }
    Rhi::TextureHandle layer_image(Rhi::TargetHandle target) const {
        const auto known = std::ranges::find(
            layers_, target, &std::pair<Rhi::TargetHandle, Rhi::TextureHandle>::first);
        return known == layers_.end() ? Rhi::TextureHandle{} : known->second;
    }
    // A layer with several samples has no image. Its resolved copy is compared instead.
    void compare_ui_image(const RenderResourceRegistry& resources,
                          Rhi::TextureHandle image,
                          const std::string& what) {
        if (!image)
            return;
        const auto name = Resources::name(resources, image);
        const auto from = shape(name);
        ASSERT_TRUE(from.format) << what;
        const auto& layout = from.format->layout;
        auto* copy = draws->texture(image);
        ASSERT_NE(copy, nullptr) << what;
        expect_same(channels(vulkan->read(*copy, layout.texel()), layout),
                    channels(gl_bytes(name, from), layout),
                    image_tolerance,
                    what.c_str());
    }
    // OpenGL windows may have no alpha, so it is left out.
    void compare_window(const std::string& what) {
        const auto& size = window_->GetDesc();
        std::vector<std::byte> expected(std::size_t{size.Width} * size.Height * 4);
        GLint reading = 0;
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &reading);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        glReadPixels(0,
                     0,
                     static_cast<GLsizei>(size.Width),
                     static_cast<GLsizei>(size.Height),
                     GL_RGBA,
                     GL_UNSIGNED_BYTE,
                     expected.data());
        glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(reading));
        const auto floats = [](std::span<const std::byte> bytes) {
            std::vector<float> values;
            for (std::size_t i = 0; i < bytes.size(); ++i)
                values.push_back(i % 4 == 3 ? 0.f : std::to_integer<int>(bytes[i]) / 255.f);
            return values;
        };
        expect_same(floats(vulkan->read(*window_, 4)),
                    floats(expected),
                    image_tolerance,
                    (what + " window").c_str());
    }

    bool present(const Rhi::Blit& command) override {
        const auto run = [&](auto& encoder) {
            return encoder.present(command);
        };
        if (command.window) // It has tests of its own.
            return on_opengl(run);
        begin_command();
        mirror_target(command.source);
        const auto shown = mirror_target(command.destination);
        return compare_copy(run, [&] { return shown; }, "present");
    }
    bool copy_depth(const Rhi::Blit& command, bool copied) override {
        begin_command();
        mirror_target(command.source);
        mirror_target(command.destination);
        return compare_copy([&](auto& encoder) { return encoder.copy_depth(command, copied); },
                            [&] { // Again afterwards, as this may be a copy for reading.
                                return attachment(Resources::name(registry, command.destination),
                                                  GL_DEPTH_ATTACHMENT);
                            },
                            "depth copy");
    }
    bool copy_color(const RenderResourceRegistry& resources,
                    Rhi::TargetHandle from,
                    Rhi::TextureHandle to,
                    Rhi::Extent extent) override {
        begin_command();
        mirror_target(from);
        mirror_image(to, "Lockstep copy");
        return compare_copy(
            [&](auto& encoder) { return encoder.copy_color(resources, from, to, extent); },
            [&] { return to; },
            "color copy");
    }
    template<class Run, class Written>
    bool compare_copy(const Run& run, const Written& written, const char* what) {
        const auto label = what + (' ' + std::to_string(compared_));
        SCOPED_TRACE(label);
        const auto [accepted, same] = on_both(run);
        expect_outcome(same, accepted);
        if (accepted && same)
            compare_image(written(), image_tolerance, label);
        return accepted;
    }
    // The callbacks draw through the current device. They first run on OpenGL, where
    // this device stays in between to copy what each caster uses, and then on Vulkan.
    bool draw_shadow(const Rhi::ShadowDraw& command) override {
        begin_command();
        const auto label = "shadow " + std::to_string(compared_);
        SCOPED_TRACE(label);
        EXPECT_TRUE(mirror_program(command.terrain));
        for (const auto program : {command.caster, command.tint}) {
            if (program) {
                EXPECT_TRUE(mirror_program(program));
            }
        }
        if (command.quad)
            mirror_mesh(command.quad);
        const std::array images{command.targets.depth, command.targets.tint};
        for (const auto image : images)
            mirror_image(image, "Lockstep shadow");
        mirror_image(command.background, "Lockstep shadow background");
        in_shadow_ = true;
        const bool accepted = opengl_->graphics().draw_shadow(command);
        in_shadow_ = false;
        const auto casters = std::exchange(casters_, {});
        const Rhi::DeviceScope scope(*draws);
        const bool same = draws->graphics().draw_shadow(command);
        ++compared_;
        expect_outcome(same, accepted);
        shadow_casters_ += casters;
        if (accepted && same) {
            compare_image(images[0], image_tolerance, label + " depth");
            compare_image(images[1], image_tolerance, label + " tint");
        }
        return accepted;
    }
    bool draw_local_shadow(const Rhi::LocalShadowDraw& command) override {
        begin_command();
        const auto label = "local shadow " + std::to_string(compared_);
        SCOPED_TRACE(label);
        for (const auto program : {command.faces.terrain, command.faces.caster}) {
            if (program) {
                EXPECT_TRUE(mirror_program(program));
            }
        }
        mirror_image(command.targets.depth, "Lockstep local shadow");
        in_shadow_ = true;
        const bool accepted = opengl_->graphics().draw_local_shadow(command);
        in_shadow_ = false;
        const auto casters = std::exchange(casters_, {});
        const Rhi::DeviceScope scope(*draws);
        const bool same = draws->graphics().draw_local_shadow(command);
        ++compared_;
        ++local_shadows_;
        expect_outcome(same, accepted);
        shadow_casters_ += casters;
        if (accepted && same)
            compare_image(command.targets.depth, image_tolerance, label);
        return accepted;
    }
    // The encoder throws for a scene it cannot draw, and the pass lets that through.
    bool draw_static(const Rhi::StaticBatch& command) override {
        begin_command();
        const auto label = "static scene " + std::to_string(compared_);
        SCOPED_TRACE(label);
        EXPECT_TRUE(mirror_program(command.program));
        for (const auto image : command.target.images)
            mirror_image(image, "Lockstep scene image");
        auto stats = command.stats;
        const Rhi::StaticBatch again{command.resources,
                                     command.program,
                                     command.diagnostic,
                                     command.view,
                                     command.target,
                                     command.caller,
                                     command.snapshot,
                                     command.write_identity,
                                     stats,
                                     command.prepared};
        bool accepted = false;
        std::exception_ptr refusal;
        try {
            accepted = on_opengl([&](auto& encoder) { return encoder.draw_static(command); });
        } catch (const std::invalid_argument&) {
            refusal = std::current_exception();
        }
        bool same = false;
        {
            const Rhi::DeviceScope scope(*draws);
            same = draws->graphics().draw_static(again);
        }
        ++compared_;
        ++static_scenes_;
        expect_outcome(same, accepted);
        if (refusal)
            std::rethrow_exception(refusal);
        if (!accepted || !same)
            return accepted;
        const auto& expected = command.stats;
        EXPECT_EQ(stats.draws, expected.draws);
        EXPECT_EQ(stats.indices, expected.indices);
        EXPECT_EQ(stats.culled, expected.culled);
        EXPECT_EQ(stats.uploaded_meshes, expected.uploaded_meshes);
        EXPECT_EQ(stats.uploaded_textures, expected.uploaded_textures);
        EXPECT_EQ(stats.residency.bytes, expected.residency.bytes);
        EXPECT_EQ(stats.residency.textures, expected.residency.textures);
        EXPECT_EQ(stats.residency.dropped, expected.residency.dropped);
        EXPECT_EQ(stats.residency.bias, expected.residency.bias);
        EXPECT_EQ(stats.residency.loading_stopped, expected.residency.loading_stopped);
        EXPECT_EQ(stats.glass.draws, expected.glass.draws);
        EXPECT_EQ(stats.glass.indices, expected.glass.indices);
        for (std::size_t i = 0; i < command.target.images.size(); ++i)
            if (command.target.images[i])
                compare_image(command.target.images[i],
                              image_tolerance,
                              label + " scene image " + std::to_string(i));
        return accepted;
    }
    Rhi::FoliageResult draw_foliage(const Rhi::FoliageDraw& command) override {
        begin_command();
        const auto label = "foliage " + std::to_string(compared_);
        SCOPED_TRACE(label);
        EXPECT_TRUE(mirror_program(command.program));
        const auto written = mirror_outputs(command.resources, command.inputs.scene.target);
        const auto motion = command.inputs.motion_vectors;
        mirror_image(motion, "Lockstep motion");
        for (const auto map : command.cover.maps)
            mirror_image(map, "Lockstep cover surface");
        if (!command.indirect) {
            EXPECT_TRUE(draws->write_foliage(command.geometry, blades));
        }
        const auto expected =
            on_opengl([&](auto& encoder) { return encoder.draw_foliage(command); });
        auto again = command;
        if (command.feedback) {
            const auto& asked = *command.feedback;
            EXPECT_TRUE(vulkan_vertices) << "the test must make a ring for Vulkan";
            again.feedback.reset();
            if (vulkan_vertices)
                again.feedback.emplace(*vulkan_vertices, asked.frame, asked.first, asked.total);
        }
        const Rhi::DeviceScope scope(*draws);
        const auto actual = draws->graphics().draw_foliage(again);
        ++compared_;
        expect_outcome(actual.draws != 0, expected.draws != 0);
        EXPECT_EQ(actual.draws, expected.draws);
        EXPECT_EQ(actual.captured, expected.captured);
        for (std::size_t i = 0; i < written.size(); ++i)
            compare_image(written[i], image_tolerance, label + " image " + std::to_string(i));
        if (motion)
            compare_image(motion, image_tolerance, label + " motion");
        return expected;
    }
    bool draw_scene(const Rhi::SceneDraw& command) override {
        begin_command();
        const auto label = "scene draw " + std::to_string(compared_);
        SCOPED_TRACE(label);
        EXPECT_TRUE(mirror_program(command.program));
        for (const auto& sampled : command.textures)
            mirror_image(sampled.texture, "Lockstep scene input");
        if (command.geometry)
            mirror_runtime_mesh(command.geometry);
        if (command.target.destination == Rhi::SceneDestination::Window) {
            const auto [accepted, same] =
                on_both([&](auto& encoder) { return encoder.draw_scene(command); });
            expect_outcome(same, accepted);
            if (accepted && same)
                compare_window(label);
            return accepted;
        }
        const auto& target = command.target.framebuffer;
        const auto written = target == command.resources.fbo("gbuffer_fbo")
                                 ? mirror_scene_images(command.resources)
                                 : mirror_outputs(command.resources, target);
        ++scene_draws_;
        return compare_gbuffer(
            written, label, [&](auto& encoder) { return encoder.draw_scene(command); });
    }
    Rhi::BakedAtlas bake_atlas(const Rhi::AtlasBake& command, std::string& error) override {
        begin_command();
        SCOPED_TRACE("atlas " + std::to_string(compared_));
        for (const auto& part : command.parts) {
            const auto& maps = Rhi::part_maps(command, part);
            for (const auto image : {maps.albedo, maps.normal, maps.surface})
                mirror_image(image, "Lockstep tree material");
        }
        auto expected =
            on_opengl([&](auto& encoder) { return encoder.bake_atlas(command, error); });
        const std::vector<unsigned char> color(command.rgba.begin(), command.rgba.end());
        std::string reason;
        const auto actual = draws->graphics().bake_atlas(command, reason);
        ++compared_;
        expect_outcome(static_cast<bool>(actual), static_cast<bool>(expected));
        EXPECT_EQ(reason.empty(), error.empty()) << reason << " / " << error;
        if (!expected || !actual)
            return expected;
        std::vector<unsigned char> normal(color.size()), other(color.size());
        EXPECT_TRUE(expected.read_normal_rgb(normal, true));
        EXPECT_TRUE(actual.read_normal_rgb(other, true));
        const auto floats = [](std::span<const unsigned char> bytes) {
            std::vector<float> values(bytes.begin(), bytes.end());
            for (auto& value : values)
                value /= 255.f;
            return values;
        };
        expect_same(floats(command.rgba), floats(color), image_tolerance, "atlas color");
        expect_same(floats(other), floats(normal), image_tolerance, "atlas normal");
        std::ranges::copy(color, command.rgba.begin());
        return expected;
    }
    std::uint32_t draw_decal_boxes(const Rhi::DecalBoxes& command) override {
        begin_command();
        const auto label = "decals " + std::to_string(compared_);
        SCOPED_TRACE(label);
        EXPECT_TRUE(mirror_program(command.program));
        const auto& scene = command.gbuffer;
        for (const auto image :
             {scene.position(), scene.normal(), scene.albedo(), scene.depth(), scene.authored()})
            mirror_image(image, "Lockstep decal image");
        const auto [expected, actual] =
            on_both([&](auto& encoder) { return encoder.draw_decal_boxes(command); });
        EXPECT_EQ(actual, expected) << draws->last_refusal();
        EXPECT_EQ(expected != 0, expect_accepted);
        decal_draws_ += expected;
        compare_image(scene.normal(), image_tolerance, label + " normal");
        compare_image(scene.albedo(), image_tolerance, label + " albedo");
        return expected;
    }
    // The images of the scene, in the order the shaders write them.
    std::vector<Rhi::TextureHandle> mirror_scene_images(const RenderResourceRegistry& resources) {
        std::vector<Rhi::TextureHandle> written;
        for (const auto* key : {"gbuffer_position",
                                "gbuffer_normal",
                                "gbuffer_albedo",
                                "gbuffer_material",
                                "gbuffer_motion",
                                "gbuffer_depth",
                                "gbuffer_authored"}) {
            const auto image = resources.texture(key);
            if (!image)
                continue;
            mirror_image(image, key);
            written.push_back(image);
        }
        return written;
    }
    std::vector<Rhi::TextureHandle> mirror_gbuffer(const Rhi::GBufferBegin& stage) {
        auto written = mirror_scene_images(stage.resources);
        for (const auto image : {stage.samples.material,
                                 stage.samples.terrain,
                                 stage.samples.normals,
                                 stage.samples.skin,
                                 stage.samples.roughness})
            mirror_image(image, "Lockstep scene input");
        return written;
    }
    std::vector<Rhi::TextureHandle> mirror_gbuffer(const Rhi::GBufferProgram& pipeline) {
        EXPECT_TRUE(mirror_program(pipeline.program));
        for (const auto image :
             {pipeline.models.albedo, pipeline.models.normal, pipeline.models.surface})
            mirror_image(image, "Lockstep model input");
        return mirror_gbuffer(pipeline.stage);
    }
    template<class Run>
    bool compare_gbuffer(const std::vector<Rhi::TextureHandle>& written,
                         const std::string& label,
                         const Run& run) {
        const auto [accepted, same] = on_both(run);
        expect_outcome(same, accepted);
        if (accepted && same)
            for (std::size_t i = 0; i < written.size(); ++i)
                compare_image(
                    written[i], image_tolerance, label + " scene image " + std::to_string(i));
        return accepted;
    }

    bool begin_gbuffer(const Rhi::GBufferBegin& command) override {
        begin_command();
        const auto label = "scene begin " + std::to_string(compared_);
        SCOPED_TRACE(label);
        return compare_gbuffer(mirror_gbuffer(command), label, [&](auto& encoder) {
            return encoder.begin_gbuffer(command);
        });
    }
    bool bind_gbuffer(const Rhi::GBufferProgram& command) override {
        begin_command();
        const auto label = "scene program " + std::to_string(compared_);
        SCOPED_TRACE(label);
        mirror_gbuffer(command);
        const auto [accepted, same] =
            on_both([&](auto& encoder) { return encoder.bind_gbuffer(command); });
        expect_outcome(same, accepted);
        terrain_program_.reset();
        if (accepted && command.producer == Rhi::GBufferProducer::Terrain)
            terrain_program_.emplace(command);
        return accepted;
    }
    bool draw_skinned(const Rhi::SkinnedDraw& command) override {
        begin_command();
        const auto label = "skinned " + std::to_string(compared_);
        SCOPED_TRACE(label);
        const auto written = mirror_gbuffer(command.pipeline);
        if (command.geometry)
            mirror_runtime_mesh(command.geometry);
        if (const auto history = Resources::palette_history(command.pipeline.stage.resources)) {
            EXPECT_TRUE(draws->bind_palette_history(buffer_bytes(history, 0)));
        }
        for (const auto image : command.maps)
            if (image)
                mirror_image(image, "Lockstep model page");
        ++skinned_;
        return compare_gbuffer(
            written, label, [&](auto& encoder) { return encoder.draw_skinned(command); });
    }
    // The buffers of an indirect draw come from the culling pass, which runs on both.
    bool draw_instances(const Rhi::InstanceDraw& command) override {
        begin_command();
        const auto label = "instances " + std::to_string(compared_);
        SCOPED_TRACE(label);
        const auto written = mirror_gbuffer(command.pipeline);
        if (command.batch.geometry)
            mirror_runtime_mesh(command.batch.geometry);
        if (command.texture)
            for (const auto image : command.texture->maps)
                mirror_image(image, "Lockstep kit page");
        ++instanced_;
        return compare_gbuffer(
            written, label, [&](auto& encoder) { return encoder.draw_instances(command); });
    }
    bool draw_impostors(const Rhi::ImpostorDraw& command) override {
        begin_command();
        const auto label = "impostors " + std::to_string(compared_);
        SCOPED_TRACE(label);
        EXPECT_TRUE(mirror_program(command.program));
        const auto written = mirror_gbuffer(command.stage);
        mirror_image(command.images.albedo, "Lockstep distant color");
        mirror_image(command.images.normal, "Lockstep distant normal");
        ++impostors_;
        return compare_gbuffer(
            written, label, [&](auto& encoder) { return encoder.draw_impostors(command); });
    }

    bool draw_skinned_caster(const Rhi::SkinnedCasterDraw& command) override {
        return draw_caster(command.program, command.geometry, {}, [&](auto& encoder) {
            return encoder.draw_skinned_caster(command);
        });
    }
    bool draw_casters(const Rhi::CasterDraw& command) override {
        return draw_caster(command.program,
                           command.batch.geometry,
                           command.albedo,
                           [&](auto& encoder) { return encoder.draw_casters(command); });
    }
    void prepare_static_casters(const Rhi::StaticPreparation& command) override {
        begin_command();
        std::exception_ptr refusal;
        auto stats = command.stats;
        try {
            on_opengl([&](auto& encoder) { encoder.prepare_static_casters(command); });
        } catch (const std::invalid_argument&) {
            refusal = std::current_exception();
        }
        bool accepted = true;
        try {
            const Rhi::DeviceScope scope(*draws);
            draws->graphics().prepare_static_casters(
                {command.resources, command.view, command.snapshot, command.pool, stats});
        } catch (const std::invalid_argument&) {
            accepted = false;
        }
        ++compared_;
        expect_outcome(accepted, !refusal);
        if (refusal)
            std::rethrow_exception(refusal);
        EXPECT_EQ(stats.uploaded_meshes, command.stats.uploaded_meshes);
        EXPECT_EQ(stats.uploaded_textures, command.stats.uploaded_textures);
        EXPECT_EQ(stats.residency.dropped, command.stats.residency.dropped);
        EXPECT_EQ(stats.residency.bytes, command.stats.residency.bytes);
        EXPECT_EQ(stats.residency.textures, command.stats.residency.textures);
        EXPECT_EQ(stats.residency.bias, command.stats.residency.bias);
        EXPECT_EQ(stats.residency.loading_stopped, command.stats.residency.loading_stopped);
    }
    bool draw_static_casters(const Rhi::StaticCasterBatch& command) override {
        ++static_casters_;
        return draw_caster(command.program, {}, {}, [&](auto& encoder) {
            return encoder.draw_static_casters(command);
        });
    }
    // Only the shadow draw around it can compare the outcome.
    template<class Run>
    bool draw_caster(Rhi::ProgramHandle program,
                     Rhi::GeometryHandle geometry,
                     Rhi::TextureHandle albedo,
                     const Run& run) {
        EXPECT_TRUE(in_shadow_) << "a caster outside a shadow draw";
        if (program) {
            EXPECT_TRUE(mirror_program(program));
        }
        if (geometry)
            mirror_runtime_mesh(geometry);
        mirror_image(albedo, "Lockstep caster image");
        const bool accepted = on_opengl(run);
        casters_ += accepted;
        return accepted;
    }

    Rhi::Device* opengl_ = nullptr;
    std::map<std::string, std::string> compute_sources_;
    std::vector<Rhi::ProgramHandle> programs_;
    std::size_t compared_ = 0;
    bool in_shadow_ = false;
    std::size_t casters_ = 0, shadow_casters_ = 0, local_shadows_ = 0, static_casters_ = 0;
    std::size_t skinned_ = 0, instanced_ = 0, impostors_ = 0, scene_draws_ = 0, terrain_draws_ = 0,
                static_scenes_ = 0, decal_draws_ = 0, ui_draws_ = 0, window_draws_ = 0;
    UiObjects ui_objects_{*this};
    std::vector<std::pair<Rhi::TargetHandle, Rhi::TextureHandle>> layers_;
    Diligent::RefCntAutoPtr<Diligent::ITexture> window_;
    std::optional<Rhi::GBufferProgram> terrain_program_; // Good while its pass runs.
};
} // namespace VulkanTest
