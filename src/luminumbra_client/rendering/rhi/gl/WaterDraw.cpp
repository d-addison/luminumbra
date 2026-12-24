#include "../WaterDraw.h"
#include "../../AttributedGl.h"
#include "../DrawResources.h"
#include "../PassResources.h"
#include "../Program.h"
#include "../ReadPixels.h"
#include "LegacyLabels.h"
#include "Resources.h"

#include <array>
#include <glad/glad.h>
#include <limits>

namespace Luminumbra::Rendering::Rhi {
namespace {
using Gl::Resources;

TextureHandle
solid(RenderResourceRegistry& registry, std::array<unsigned char, 4> rgba, const char* label) {
    if (auto* device = PassResources::current()) {
        TextureDesc desc;
        desc.width = desc.height = 1;
        desc.format = StorageFormat::RGBA8Unorm;
        desc.min_filter = desc.mag_filter = SamplerFilter::Linear;
        desc.wrap_s = desc.wrap_t = SamplerWrap::Repeat;
        const auto image = device->create_texture(desc, label);
        if (image)
            (void)device->write(image, 0, 0, std::as_bytes(std::span(rgba)));
        return image;
    }
    GLuint texture = 0;
    glGenTextures(1, &texture);
    if (!texture)
        return {};
    glBindTexture(GL_TEXTURE_2D, texture);
    Gl::label_gl_object(GL_TEXTURE, texture, label);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glBindTexture(GL_TEXTURE_2D, 0);
    return Resources::track<ResourceKind::Texture>(registry, texture);
}

GLsizei WaterElementCount(u32 count) {
    static_assert(std::numeric_limits<GLsizei>::max() == std::numeric_limits<std::int32_t>::max());
    if (count > static_cast<u32>(std::numeric_limits<GLsizei>::max())) {
        return 0;
    }
    return static_cast<GLsizei>(count);
}

// WaterRenderData still owns the vertex and element buffers. Validate the
// borrowed VAO and index range without binding it or reading back mesh data.
bool valid_mesh(const RenderResourceRegistry& registry, const WaterDrawItem& item) {
    const auto vao = Resources::name(registry, item.geometry);
    if (!glIsVertexArray(vao))
        return false;
    // Position is a float3, either tightly packed or the first member of
    // the pipeline's interleaved vertex. Direct hosts may use a constant normal.
    const auto position = [&](GLenum key) {
        GLint value = 0;
        glGetVertexArrayIndexediv(vao, 0, key, &value);
        return value;
    };
    if (!position(GL_VERTEX_ATTRIB_ARRAY_ENABLED) || position(GL_VERTEX_ATTRIB_ARRAY_SIZE) != 3 ||
        position(GL_VERTEX_ATTRIB_ARRAY_TYPE) != GL_FLOAT || !position(GL_VERTEX_BINDING_BUFFER) ||
        position(GL_VERTEX_BINDING_STRIDE) < 12)
        return false;
    GLint elements = 0;
    glGetVertexArrayiv(vao, GL_ELEMENT_ARRAY_BUFFER_BINDING, &elements);
    if (!elements)
        return false;
    GLint64 bytes = 0;
    glGetNamedBufferParameteri64v(static_cast<GLuint>(elements), GL_BUFFER_SIZE, &bytes);
    return bytes >= static_cast<GLint64>(item.element_count) * 4;
}

bool valid_image(GLuint image, Extent size, GLint format) {
    if (!glIsTexture(image))
        return false;
    GLint target = 0;
    glGetTextureParameteriv(image, GL_TEXTURE_TARGET, &target);
    if (target != GL_TEXTURE_2D)
        return false;
    const auto level = [&](GLenum key) {
        GLint value = 0;
        glGetTextureLevelParameteriv(image, 0, key, &value);
        return value;
    };
    return level(GL_TEXTURE_INTERNAL_FORMAT) == format &&
           level(GL_TEXTURE_WIDTH) == static_cast<GLint>(size.width) &&
           level(GL_TEXTURE_HEIGHT) == static_cast<GLint>(size.height);
}

bool valid_scene(GLuint scene,
                 GLuint depth,
                 Extent extent,
                 std::span<const Gl::TextureBinding> inputs,
                 bool inherited) {
    Extent actual{};
    GLuint color = 0;
    if (!Gl::color_attachment(scene, 0, actual, color) || !color || extent.width != actual.width ||
        extent.height != actual.height)
        return false;
    for (const auto& binding : inputs)
        if (binding.image == color)
            return false;
    if ((inputs[0].image && !valid_image(inputs[0].image, extent, GL_RGBA16F)) ||
        (inputs[1].image && !valid_image(inputs[1].image, extent, GL_DEPTH_COMPONENT32F)))
        return false;
    if (depth) {
        GLint kind = 0, name = 0;
        glGetNamedFramebufferAttachmentParameteriv(
            scene, GL_DEPTH_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &kind);
        if (kind != GL_RENDERBUFFER)
            return false;
        glGetNamedFramebufferAttachmentParameteriv(
            scene, GL_DEPTH_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &name);
        if (static_cast<GLuint>(name) != depth)
            return false;
    }
    if (inherited) {
        GLint current = 0, buffer = 0;
        std::array<GLint, 4> viewport{};
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &current);
        glGetIntegerv(GL_DRAW_BUFFER0, &buffer);
        glGetIntegerv(GL_VIEWPORT, viewport.data());
        if (static_cast<GLuint>(current) != scene || buffer != GL_COLOR_ATTACHMENT0 ||
            viewport[0] || viewport[1] || viewport[2] != static_cast<GLint>(extent.width) ||
            viewport[3] != static_cast<GLint>(extent.height))
            return false;
    }
    return true;
}

void generate_caustics(
    const CausticsDraw& draw, GLuint target, GLuint quad, GLuint scene, Extent extent) {
    glBindFramebuffer(GL_FRAMEBUFFER, target);
    const auto size = static_cast<GLsizei>(draw.resolution);
    glViewport(0, 0, size, size);
    glDisable(GL_DEPTH_TEST);
    bind_program(draw.program);
    set_uniform(draw.program, "u_time", draw.time);
    set_uniform(draw.program, "u_resolution", glm::vec2(draw.resolution, draw.resolution));
    glBindVertexArray(quad);
    AttributedGl::Submit(glDrawArrays, GLenum{GL_TRIANGLE_STRIP}, 0, 4);
    glBindVertexArray(0);
    glEnable(GL_DEPTH_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, scene);
    glViewport(0, 0, static_cast<GLsizei>(extent.width), static_cast<GLsizei>(extent.height));
}

WaterDrawStats submit(const RenderResourceRegistry& registry,
                      std::span<const WaterDrawItem> items,
                      GLint model_location,
                      void (*attribute)(const WaterDrawItem&)) {
    WaterDrawStats stats;
    for (const auto& item : items) {
        const GLsizei count = WaterElementCount(item.element_count);
        if (count == 0) {
            continue;
        }
        glUniformMatrix4fv(model_location, 1, GL_FALSE, &item.model[0][0]);
        if (attribute)
            attribute(item);
        glBindVertexArray(Resources::name(registry, item.geometry));
        AttributedGl::Submit(
            glDrawElements, GLenum{GL_TRIANGLES}, count, GLenum{GL_UNSIGNED_INT}, nullptr);
        ++stats.water_draws;
        stats.water_indices += item.element_count;
    }
    return stats;
}

WaterVisibilityMask capture_visibility(const WaterDraw& draw, GLuint depth, GLint model_location) {
    const auto [w, h] = draw.extent;
    if (!depth || !WaterVisibilityMask::valid_extent(w, h))
        return {};
    const auto width = static_cast<GLsizei>(w);
    const auto height = static_cast<GLsizei>(h);
    std::vector<unsigned char> rgba(static_cast<std::size_t>(w) * h * 4u);
    auto target = create_dynamic_target(draw.resources, "water_pass.fbo");
    const auto fbo = Resources::name(draw.resources, target);
    if (!fbo)
        return {};
    GLuint color = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &color);
    bool complete = false;
    if (color) {
        Gl::label_gl_object(GL_TEXTURE, color, "water_pass.color");
        glTextureStorage2D(color, 1, GL_RGBA8, width, height);
        glTextureParameteri(color, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTextureParameteri(color, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glNamedFramebufferTexture(fbo, GL_COLOR_ATTACHMENT0, color, 0);
        glNamedFramebufferRenderbuffer(fbo, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
        if (glCheckNamedFramebufferStatus(fbo, GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
            // Clear outside scissor and color masks, then replay the selected
            // program and exact shared depth, with depth writes still disabled.
            GLint previous = 0;
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
            constexpr GLfloat zero[4]{};
            glClearTexImage(color, 0, GL_RGBA, GL_FLOAT, zero);
            glDisable(GL_BLEND);
            submit(draw.resources, draw.items, model_location, nullptr);
            complete = read_pixels(ColorAttachment{draw.resources, target},
                                   {0, 0, draw.extent},
                                   PixelFormat::RGBA8,
                                   rgba);
            glEnable(GL_BLEND);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previous));
        }
    }
    destroy_dynamic_target(draw.resources, target);
    glDeleteTextures(1, &color);
    return complete ? WaterVisibilityMask::FromRgba(width, height, rgba) : WaterVisibilityMask{};
}

bool emit_water_motion(const WaterDraw& draw,
                       GLuint depth,
                       GLuint motion_fbo,
                       GLuint motion_tex,
                       GLint motion_model_location,
                       std::span<const Gl::TextureBinding> motion_inputs) {
    GLint previous_fbo = 0;
    GLint previous_active = GL_TEXTURE0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_fbo);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &previous_active);

    glNamedFramebufferTexture(motion_fbo, GL_COLOR_ATTACHMENT0, motion_tex, 0);
    glNamedFramebufferRenderbuffer(motion_fbo, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
    constexpr GLenum color0 = GL_COLOR_ATTACHMENT0;
    glNamedFramebufferDrawBuffers(motion_fbo, 1, &color0);

    bool complete = false;
    if (glCheckNamedFramebufferStatus(motion_fbo, GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, motion_fbo);
        glViewport(0,
                   0,
                   static_cast<GLsizei>(draw.extent.width),
                   static_cast<GLsizei>(draw.extent.height));
        glDisable(GL_BLEND);
        bind_program(draw.motion.program);
        draw.motion.write(draw.motion.program);
        for (std::size_t i = 0; i < motion_inputs.size(); ++i) {
            const auto& binding = motion_inputs[i];
            glActiveTexture(GL_TEXTURE0 + binding.unit);
            glBindTexture(binding.target, binding.image);
            set_uniform(
                draw.motion.program, draw.motion.textures[i].name, static_cast<int>(binding.unit));
        }
        (void)submit(draw.resources, draw.items, motion_model_location, nullptr);
        glEnable(GL_BLEND);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previous_fbo));
        complete = true;
    }
    glNamedFramebufferTexture(motion_fbo, GL_COLOR_ATTACHMENT0, 0, 0);
    glNamedFramebufferRenderbuffer(motion_fbo, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, 0);
    glActiveTexture(static_cast<GLenum>(previous_active));
    return complete;
}

void begin_water() {
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_GREATER);
    glEnable(GL_BLEND);
    // Keep the fraction of uncovered dome in HDR alpha. Zero-opacity shores
    // leave the grade decision untouched, including any earlier coverage.
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE_MINUS_SRC_ALPHA);
    glDepthMask(GL_FALSE);
    glDisable(GL_CULL_FACE);
}
void end_water() {
    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);
    glEnable(GL_CULL_FACE);
}
} // namespace

WaterTextures create_water_textures(RenderResourceRegistry& registry, u32 resolution) {
    WaterTextures result;
    result.normal = solid(registry, {128, 128, 255, 255}, "water.fallback.flat_normal");
    result.flow = solid(registry, {128, 128, 0, 0}, "water.fallback.neutral_flow");
    result.black = solid(registry, {0, 0, 0, 255}, "water.fallback.black");
    result.underwater = solid(registry, {5, 28, 48, 255}, "water.fallback.underwater");
    result.motion_target = create_dynamic_target(registry, "water.motion.fbo");

    TextureDesc caustics;
    caustics.width = caustics.height = resolution;
    caustics.format = StorageFormat::RGBA8Unorm;
    caustics.min_filter = caustics.mag_filter = SamplerFilter::Linear;
    caustics.wrap_s = caustics.wrap_t = SamplerWrap::MirroredRepeat;
    caustics.debug_label = "water.caustics.texture";
    result.pattern = registry.create_texture("water_caustics", caustics);
    if (!result.pattern)
        return result;
    result.generator =
        create_color_target(registry, "water_caustics_fbo", "water_caustics", "water.caustics.fbo");
    if (!result.generator) {
        (void)registry.release(result.pattern);
        result.pattern = {};
        return result;
    }
    if (auto* device = PassResources::owner(result.pattern)) {
        (void)device->clear(result.pattern, 0);
        return result;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, Resources::name(registry, result.generator));
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return result;
}

WaterInventory water_inventory(const RenderResourceRegistry& registry,
                               const WaterTextures& textures) {
    return {Resources::name(registry, textures.normal),
            Resources::name(registry, textures.flow),
            Resources::name(registry, textures.black),
            Resources::name(registry, textures.underwater),
            Resources::name(registry, textures.pattern),
            Resources::name(registry, textures.generator)};
}

void destroy_water_textures(RenderResourceRegistry& registry, WaterTextures& textures) {
    for (auto handle : {textures.normal, textures.flow, textures.black, textures.underwater}) {
        if (auto* device = PassResources::owner(handle)) {
            device->release(handle);
            continue;
        }
        const auto name = Resources::name(registry, handle);
        if (name && registry.release(handle))
            glDeleteTextures(1, &name);
    }
    (void)registry.release(textures.generator);
    (void)registry.release(textures.pattern);
    destroy_dynamic_target(registry, textures.motion_target);
    textures = {};
}

void water_shader_unavailable() {
    if (without_opengl())
        return;
    begin_water();
    end_water();
}

WaterResult Gl::draw_water(const WaterDraw& draw,
                           std::span<const TextureBinding> inputs,
                           std::span<const TextureBinding> motion_inputs) {
    const auto scene = Resources::name(draw.resources, draw.target);
    const auto depth = Resources::name(draw.resources, draw.depth);
    const auto& generation = draw.caustics;
    const auto generator = Resources::name(draw.resources, generation.target);
    const auto quad = Resources::name(draw.resources, generation.quad);
    const auto program = program_name(draw.program);
    if (!program || inputs.size() != 6 || (draw.target && !scene) || (draw.depth && !depth))
        return {};
    bool active = false;
    for (const auto& item : draw.items) {
        if (WaterElementCount(item.element_count)) {
            if (!valid_mesh(draw.resources, item))
                return {};
            active = true;
        }
    }
    if (active && !valid_scene(scene, depth, draw.extent, inputs, !generator))
        return {};
    if (generation.target) {
        Extent size{};
        GLuint pattern = 0;
        if (!program_name(generation.program) || !quad || !glIsVertexArray(quad) ||
            !color_attachment(generator, 0, size, pattern) || pattern != inputs[4].image ||
            !valid_image(pattern, size, GL_RGBA8) || generator == scene ||
            size.width != generation.resolution || size.height != generation.resolution)
            return {};
    }
    GLuint motion_fbo = 0;
    GLuint motion_tex = 0;
    GLint motion_model_location = -1;
    if (draw.motion.program || draw.motion.motion_vectors) {
        motion_fbo = Resources::name(draw.resources, draw.motion.target);
        motion_tex = Resources::name(draw.resources, draw.motion.motion_vectors);
        const auto motion_program = program_name(draw.motion.program);
        if (!motion_program || !motion_fbo || !motion_tex || motion_fbo == scene ||
            motion_inputs.size() != 2 || !valid_image(motion_tex, draw.extent, GL_RG16F))
            return {};
        for (const auto& binding : motion_inputs) {
            if (binding.image == motion_tex)
                return {};
        }
        static thread_local ProgramHandle previous_motion;
        static thread_local GLint cached_motion_model = -1;
        if (previous_motion != draw.motion.program) {
            cached_motion_model = glGetUniformLocation(motion_program, "u_model");
            previous_motion = draw.motion.program;
        }
        motion_model_location = cached_motion_model;
        if (motion_model_location < 0)
            return {};
    }
    // Cache against the selected generation, including a diagnostic variant.
    static thread_local ProgramHandle previous;
    static thread_local GLint model_location = -1;
    if (previous != draw.program) {
        model_location = glGetUniformLocation(program, "u_model");
        previous = draw.program;
    }
    if (model_location < 0)
        return {};

    WaterResult result;
    if (generator) {
        generate_caustics(generation, generator, quad, scene, draw.extent);
        result.generated = true;
    }
    begin_water();
    bind_program(draw.program);
    draw.write(draw.program);
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        const auto& binding = inputs[i];
        glActiveTexture(GL_TEXTURE0 + binding.unit);
        glBindTexture(binding.target, binding.image);
        set_uniform(draw.program, draw.textures[i].name, static_cast<int>(binding.unit));
    }
    result.stats = submit(draw.resources, draw.items, model_location, draw.attribute);
    if (draw.capture_visibility)
        result.visibility = capture_visibility(draw, depth, model_location);
    if (active && motion_tex)
        result.motion_written = emit_water_motion(
            draw, depth, motion_fbo, motion_tex, motion_model_location, motion_inputs);
    glBindVertexArray(0);
    end_water();
    return result;
}
} // namespace Luminumbra::Rendering::Rhi
