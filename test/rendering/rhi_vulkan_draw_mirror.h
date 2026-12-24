#pragma once

#include "rhi_vulkan_mirror.h"

#include "luminumbra_client/rendering/rhi/gl/LegacyResources.h"

#include <map>

namespace VulkanTest {

// Finds out from OpenGL itself what a draw command uses, and gives Vulkan the same
// programs, meshes, images and targets. A command only has handles, and the pass keeps
// most of what they name to itself.
class VulkanDrawMirror : public VulkanParity {
protected:
    // Everything is copied again for each command, so nothing can be out of date.
    void begin_command() {
        shared_.clear();
    }

    // False for a program that is not made of a vertex and a fragment shader.
    static bool
    program_sources(Rhi::ProgramHandle handle, std::string& vertex, std::string& fragment) {
        const auto name = Rhi::Gl::program_name(handle);
        if (!name)
            return false;
        std::array<GLuint, 4> shaders{};
        GLsizei count = 0;
        glGetAttachedShaders(name, static_cast<GLsizei>(shaders.size()), &count, shaders.data());
        for (GLsizei i = 0; i < count; ++i) {
            const auto shader = shaders[static_cast<std::size_t>(i)];
            GLint type = 0, length = 0;
            glGetShaderiv(shader, GL_SHADER_TYPE, &type);
            glGetShaderiv(shader, GL_SHADER_SOURCE_LENGTH, &length);
            std::string text(static_cast<std::size_t>(std::max(length, 1)), '\0');
            glGetShaderSource(shader, length, nullptr, text.data());
            text.resize(text.find('\0'));
            (type == GL_VERTEX_SHADER ? vertex : fragment) = std::move(text);
        }
        return count == 2 && !vertex.empty() && !fragment.empty();
    }

    bool mirror_program(Rhi::ProgramHandle handle) {
        if (std::ranges::find(programs_, handle) != programs_.end())
            return true;
        std::string vertex, fragment, error;
        if (!program_sources(handle, vertex, fragment))
            return false;
        const bool added = draws->add_program(handle, vertex, fragment, error);
        EXPECT_TRUE(added) << error;
        if (added)
            programs_.push_back(handle);
        return added;
    }

    void mirror_image(Rhi::TextureHandle handle, const char* label) {
        if (!handle)
            return;
        const auto name = gl_name(handle);
        ASSERT_NE(name, 0u) << label;
        const auto [known, first] = shared_.try_emplace(name, handle);
        if (!first) {
            if (known->second != handle) {
                ASSERT_TRUE(draws->images().share(handle, known->second)) << label;
            }
            return;
        }
        // An image that compute writes must stay the one the compute commands know.
        if (const auto* image = draws->images().find(handle); image && image->storage)
            refresh(handle);
        else
            mirror(handle, label);
    }
    void mirror_images(std::span<const Rhi::SampledTexture> textures) {
        for (const auto& sampled : textures)
            mirror_image(sampled.texture, std::string(sampled.name).c_str());
    }

    // The first color image and the depth of a framebuffer. Returns the color image.
    Rhi::TextureHandle mirror_target(Rhi::TargetHandle target) {
        const auto framebuffer_name = Resources::name(registry, target);
        EXPECT_NE(framebuffer_name, 0u);
        const auto color = attachment(framebuffer_name, GL_COLOR_ATTACHMENT0);
        const auto depth = attachment(framebuffer_name, GL_DEPTH_ATTACHMENT);
        mirror_image(color, "Lockstep color");
        mirror_image(depth, "Lockstep depth");
        draws->images().bind(target, draws->texture(color), draws->texture(depth));
        return color;
    }

    // Every color image of a framebuffer. Returns them with the depth at the end.
    std::vector<Rhi::TextureHandle> mirror_outputs(const RenderResourceRegistry& resources,
                                                   Rhi::TargetHandle target) {
        const auto name = Resources::name(resources, target);
        EXPECT_NE(name, 0u);
        std::vector<Rhi::TextureHandle> images;
        std::vector<Diligent::ITexture*> colors;
        for (GLenum i = 0; i < 8; ++i) {
            const auto color =
                name ? attachment(name, GL_COLOR_ATTACHMENT0 + i) : decltype(images)::value_type{};
            if (!color)
                break;
            mirror_image(color, "Lockstep color");
            images.push_back(color);
            colors.push_back(draws->texture(color));
        }
        const auto depth = name ? attachment(name, GL_DEPTH_ATTACHMENT) : Rhi::TextureHandle{};
        if (depth) {
            mirror_image(depth, "Lockstep depth");
            images.push_back(depth);
        }
        draws->images().bind(target, colors, draws->texture(depth));
        return images;
    }

    // The layout and contents that a vertex array records.
    void mirror_mesh(Rhi::GeometryHandle handle, bool strip = false) {
        mirror_mesh(handle, Resources::name(registry, handle), strip);
    }
    // A mesh that owns its buffers, with the images it brings along. OpenGL leaves the
    // instance streams of the last draw on it, which are not part of the mesh.
    void mirror_runtime_mesh(Rhi::GeometryHandle handle) {
        const auto mesh = Resources::mesh_names(handle);
        ASSERT_NO_FATAL_FAILURE(
            mirror_mesh(handle, mesh.vao, false, false, mesh.vertices, mesh.indices));
        const auto base = tracked(mesh.base), emission = tracked(mesh.emission);
        mirror_image(base, "Lockstep base map");
        mirror_image(emission, "Lockstep emission map");
        ASSERT_TRUE(draws->bind_mesh_maps(handle, base, emission));
    }
    // A depth image that a command names on its own.
    void mirror_depth(Rhi::DepthHandle handle) {
        const auto name = Resources::name(registry, handle);
        ASSERT_NE(name, 0u);
        const auto copy = tracked(readable(name));
        mirror_image(copy, "Lockstep shared depth");
        ASSERT_TRUE(draws->bind_depth(handle, copy));
    }
    // A buffer may have room for more than the mesh uses. The limits cut that off, and
    // give the number of vertices to a mesh that has no buffers at all.
    void mirror_mesh(Rhi::GeometryHandle handle,
                     GLuint name,
                     bool strip,
                     bool instances = true,
                     std::size_t vertex_limit = 0,
                     std::size_t index_limit = 0) {
        ASSERT_NE(name, 0u);
        GLint before = 0, elements = 0, limit = 0;
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &before);
        glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &limit);
        glBindVertexArray(name);
        glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &elements);
        Vk::VertexLayout layout;
        layout.strip = strip;
        std::vector<GLuint> bindings;
        std::vector<std::vector<std::byte>> contents;
        for (GLuint index = 0; index < static_cast<GLuint>(limit); ++index) {
            const auto attribute = [index](GLenum key) {
                GLint value = 0;
                glGetVertexAttribiv(index, key, &value);
                return value;
            };
            if (!attribute(GL_VERTEX_ATTRIB_ARRAY_ENABLED))
                continue;
            if (!instances && attribute(GL_VERTEX_ATTRIB_ARRAY_DIVISOR))
                continue;
            const auto binding = static_cast<GLuint>(attribute(GL_VERTEX_ATTRIB_BINDING));
            auto slot =
                static_cast<std::size_t>(std::ranges::find(bindings, binding) - bindings.begin());
            if (slot == bindings.size()) {
                GLint buffer = 0, stride = 0, divisor = 0;
                GLint64 offset = 0;
                glGetIntegeri_v(GL_VERTEX_BINDING_BUFFER, binding, &buffer);
                glGetIntegeri_v(GL_VERTEX_BINDING_STRIDE, binding, &stride);
                glGetIntegeri_v(GL_VERTEX_BINDING_DIVISOR, binding, &divisor);
                glGetInteger64i_v(GL_VERTEX_BINDING_OFFSET, binding, &offset);
                bindings.push_back(binding);
                contents.push_back(buffer_bytes(static_cast<GLuint>(buffer), offset));
                layout.slots.push_back({static_cast<std::uint32_t>(stride), divisor != 0});
                const auto used = vertex_limit * static_cast<std::size_t>(stride);
                if (used && !divisor && used < contents.back().size())
                    contents.back().resize(used);
            }
            layout.attributes.push_back(
                {index,
                 static_cast<std::uint32_t>(slot),
                 static_cast<std::uint32_t>(attribute(GL_VERTEX_ATTRIB_ARRAY_SIZE)),
                 value_type(attribute(GL_VERTEX_ATTRIB_ARRAY_TYPE)),
                 attribute(GL_VERTEX_ATTRIB_ARRAY_NORMALIZED) != 0,
                 static_cast<std::uint32_t>(attribute(GL_VERTEX_ATTRIB_RELATIVE_OFFSET))});
        }
        glBindVertexArray(static_cast<GLuint>(before));
        std::vector<std::uint32_t> indices;
        if (elements) {
            const auto raw = buffer_bytes(static_cast<GLuint>(elements), 0);
            indices.resize(raw.size() / sizeof(std::uint32_t));
            std::memcpy(indices.data(), raw.data(), indices.size() * sizeof(std::uint32_t));
            if (index_limit && index_limit < indices.size())
                indices.resize(index_limit);
        }
        if (contents.empty() && vertex_limit) {
            ASSERT_TRUE(draws->bind_generated(handle, static_cast<std::uint32_t>(vertex_limit)));
            return;
        }
        const std::vector<std::span<const std::byte>> buffers(contents.begin(), contents.end());
        ASSERT_TRUE(draws->bind_mesh(handle, std::move(layout), buffers, indices));
    }

    void compare_image(Rhi::TextureHandle handle, float tolerance, const std::string& what) {
        auto actual = vulkan_values(handle), expected = gl_values(handle);
        // The fourth value of a three-channel image only exists on Vulkan.
        GLint internal = 0;
        glGetTextureLevelParameteriv(gl_name(handle), 0, GL_TEXTURE_INTERNAL_FORMAT, &internal);
        if (internal == GL_RGB16F || internal == GL_RGB32F || internal == GL_RGB8)
            for (auto* values : {&actual, &expected})
                for (std::size_t i = 3; i < values->size(); i += 4)
                    (*values)[i] = 0;
        // Distances of hundreds of meters have coarse steps at half precision.
        if (relative_tolerance > 0)
            for (std::size_t i = 0; i < std::min(actual.size(), expected.size()); ++i)
                if (std::abs(actual[i] - expected[i]) <= relative_tolerance * std::abs(expected[i]))
                    actual[i] = expected[i];
        expect_same(actual, expected, tolerance, what.c_str());
    }
    float relative_tolerance = 0;

    static std::vector<std::byte> buffer_bytes(GLuint name, GLint64 offset) {
        GLint64 size = 0;
        glGetNamedBufferParameteri64v(name, GL_BUFFER_SIZE, &size);
        std::vector<std::byte> result(
            static_cast<std::size_t>(std::max<GLint64>(size - offset, 0)));
        glGetNamedBufferSubData(
            name, offset, static_cast<GLsizeiptr>(result.size()), result.data());
        return result;
    }

    // A handle for an attachment, which often has none that a test can reach.
    Rhi::TextureHandle attachment(GLuint framebuffer_name, GLenum point) {
        GLint type = 0, found = 0;
        glGetNamedFramebufferAttachmentParameteriv(
            framebuffer_name, point, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &type);
        if (type == GL_NONE)
            return {};
        glGetNamedFramebufferAttachmentParameteriv(
            framebuffer_name, point, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &found);
        auto name = static_cast<GLuint>(found);
        if (type == GL_RENDERBUFFER)
            name = readable(name);
        return tracked(name);
    }

private:
    static Diligent::VALUE_TYPE value_type(GLint type) {
        switch (type) {
            case GL_FLOAT:
                return Diligent::VT_FLOAT32;
            case GL_UNSIGNED_BYTE:
                return Diligent::VT_UINT8;
            case GL_UNSIGNED_INT:
                return Diligent::VT_UINT32;
            default:
                ADD_FAILURE() << "no mirror for vertex type " << type;
                return Diligent::VT_FLOAT32;
        }
    }

    Rhi::TextureHandle tracked(GLuint name) {
        if (!name)
            return {};
        auto& handle = attachments_[name];
        if (gl_name(handle) != name)
            handle = Resources::track<Rhi::ResourceKind::Texture>(registry, name);
        return handle;
    }

    // A renderbuffer cannot be read as a texture, so this returns a copy that can.
    GLuint readable(GLuint renderbuffer) {
        GLint format = 0, wide = 0, high = 0;
        glGetNamedRenderbufferParameteriv(renderbuffer, GL_RENDERBUFFER_INTERNAL_FORMAT, &format);
        glGetNamedRenderbufferParameteriv(renderbuffer, GL_RENDERBUFFER_WIDTH, &wide);
        glGetNamedRenderbufferParameteriv(renderbuffer, GL_RENDERBUFFER_HEIGHT, &high);
        auto& copy = copies_[{format, wide, high}];
        if (!copy) {
            glCreateTextures(GL_TEXTURE_2D, 1, &copy);
            names.push_back(copy);
            glTextureStorage2D(copy, 1, static_cast<GLenum>(format), wide, high);
            glTextureParameteri(copy, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTextureParameteri(copy, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }
        glCopyImageSubData(renderbuffer,
                           GL_RENDERBUFFER,
                           0,
                           0,
                           0,
                           0,
                           copy,
                           GL_TEXTURE_2D,
                           0,
                           0,
                           0,
                           0,
                           wide,
                           high,
                           1);
        return copy;
    }

    std::map<GLuint, Rhi::TextureHandle> shared_; // Within one command.
    std::map<GLuint, Rhi::TextureHandle> attachments_;
    std::map<std::array<GLint, 3>, GLuint> copies_;
    std::vector<Rhi::ProgramHandle> programs_;
};
} // namespace VulkanTest
