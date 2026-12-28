#pragma once

#include "rhi_vulkan_pass_fixture.h"

#include "luminumbra_client/rendering/RenderResourceRegistry.h"
#include "luminumbra_client/rendering/rhi/gl/Compute.h"

#include <glm/gtc/packing.hpp>

#include <cmath>
#include <cstring>
#include <functional>

// Gives the Vulkan device a copy of what a pass owns on OpenGL, so the same pass
// object can run on both and its results be compared.
namespace VulkanTest {

struct PixelLayout {
    GLenum gl_format, gl_type;
    unsigned channels, channel_bytes;
    std::size_t texel() const {
        return std::size_t{channels} * channel_bytes;
    }
};

struct MirroredFormat {
    GLenum internal;
    Rhi::StorageFormat storage;
    PixelLayout layout;  // Of the Vulkan image, so three channels become four.
    bool blocks = false; // Copied as the 16 bytes of each 4x4 block, never as values.
};

inline const MirroredFormat* mirrored_format(GLint internal) {
    using enum Rhi::StorageFormat;
    constexpr PixelLayout bytes{GL_RGBA, GL_UNSIGNED_BYTE, 4, 1};
    static constexpr MirroredFormat known[] = {
        {GL_R8, R8Unorm, {GL_RED, GL_UNSIGNED_BYTE, 1, 1}},
        {GL_RG8, RG8Unorm, {GL_RG, GL_UNSIGNED_BYTE, 2, 1}},
        {GL_RGB8, RGB8Unorm, {GL_RGBA, GL_UNSIGNED_BYTE, 4, 1}},
        {GL_RGBA8, RGBA8Unorm, {GL_RGBA, GL_UNSIGNED_BYTE, 4, 1}},
        {GL_SRGB8, RGB8Srgb, {GL_RGBA, GL_UNSIGNED_BYTE, 4, 1}},
        {GL_SRGB8_ALPHA8, RGBA8Srgb, {GL_RGBA, GL_UNSIGNED_BYTE, 4, 1}},
        {GL_R16F, R16F, {GL_RED, GL_HALF_FLOAT, 1, 2}},
        {GL_RG16F, RG16F, {GL_RG, GL_HALF_FLOAT, 2, 2}},
        {GL_RGB16F, RGB16F, {GL_RGBA, GL_HALF_FLOAT, 4, 2}},
        {GL_RGBA16F, RGBA16F, {GL_RGBA, GL_HALF_FLOAT, 4, 2}},
        {GL_R32F, R32F, {GL_RED, GL_FLOAT, 1, 4}},
        {GL_RG32F, RG32F, {GL_RG, GL_FLOAT, 2, 4}},
        {GL_RGB32F, RGB32F, {GL_RGBA, GL_FLOAT, 4, 4}},
        {GL_RGBA32F, RGBA32F, {GL_RGBA, GL_FLOAT, 4, 4}},
        {GL_DEPTH_COMPONENT32F, Depth32F, {GL_DEPTH_COMPONENT, GL_FLOAT, 1, 4}},
        {GL_DEPTH_COMPONENT24, Depth24, {GL_DEPTH_COMPONENT, GL_FLOAT, 1, 4}},
        {GL_COMPRESSED_RG_RGTC2, BC5Unorm, bytes, true},
        {GL_COMPRESSED_RGBA_BPTC_UNORM, BC7Unorm, bytes, true},
        {GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM, BC7Unorm, bytes, true},
    };
    for (const auto& format : known)
        if (format.internal == static_cast<GLenum>(internal))
            return &format;
    return nullptr;
}

inline std::vector<float> channels(std::span<const std::byte> pixels, const PixelLayout& layout) {
    std::vector<float> result(pixels.size() / layout.channel_bytes);
    for (std::size_t i = 0; i < result.size(); ++i) {
        const auto* at = pixels.data() + i * layout.channel_bytes;
        if (layout.channel_bytes == 1) {
            result[i] = static_cast<float>(std::to_integer<unsigned>(*at)) / 255;
        } else if (layout.channel_bytes == 2) {
            glm::uint16 half = 0;
            std::memcpy(&half, at, sizeof(half));
            result[i] = glm::unpackHalf1x16(half);
        } else {
            std::memcpy(&result[i], at, sizeof(float));
        }
    }
    return result;
}

class VulkanParity : public RhiVulkanPass {
protected:
    struct Shape {
        const MirroredFormat* format = nullptr;
        GLint width = 0, height = 0, depth = 0, levels = 0, target = 0;
    };

    // Of a registry image, or of one a compute pass owns.
    GLuint gl_name(Rhi::TextureHandle handle) const {
        const auto name = Resources::name(registry, handle);
        return name ? name : Rhi::Gl::image_name(handle);
    }

    Shape shape(GLuint name) const {
        Shape result;
        GLint internal = 0;
        glGetTextureLevelParameteriv(name, 0, GL_TEXTURE_INTERNAL_FORMAT, &internal);
        glGetTextureLevelParameteriv(name, 0, GL_TEXTURE_WIDTH, &result.width);
        glGetTextureLevelParameteriv(name, 0, GL_TEXTURE_HEIGHT, &result.height);
        glGetTextureLevelParameteriv(name, 0, GL_TEXTURE_DEPTH, &result.depth);
        glGetTextureParameteriv(name, GL_TEXTURE_TARGET, &result.target);
        for (GLint level_width = 1; level_width && result.levels < 16; ++result.levels) {
            glGetTextureLevelParameteriv(name, result.levels, GL_TEXTURE_WIDTH, &level_width);
            if (!level_width)
                break;
        }
        result.format = mirrored_format(internal);
        EXPECT_TRUE(result.format) << "no mirror for internal format " << internal;
        return result;
    }

    std::vector<std::byte> gl_bytes(GLuint name, const Shape& from, int level = 0) const {
        const auto size = [level](GLint value) {
            return static_cast<std::size_t>(std::max(value >> level, 1));
        };
        const std::size_t slices = from.target == GL_TEXTURE_3D
                                       ? size(from.depth)
                                       : static_cast<std::size_t>(std::max(from.depth, 1));
        if (from.format->blocks) {
            const auto across = [&](GLint value) {
                return (size(value) + 3) / 4;
            };
            std::vector<std::byte> packed(across(from.width) * across(from.height) * slices * 16);
            glGetCompressedTextureImage(
                name, level, static_cast<GLsizei>(packed.size()), packed.data());
            return packed;
        }
        std::vector<std::byte> result(size(from.width) * size(from.height) * slices *
                                      from.format->layout.texel());
        GLint alignment = 0;
        glGetIntegerv(GL_PACK_ALIGNMENT, &alignment);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glGetTextureImage(name,
                          level,
                          from.format->layout.gl_format,
                          from.format->layout.gl_type,
                          static_cast<GLsizei>(result.size()),
                          result.data());
        glPixelStorei(GL_PACK_ALIGNMENT, alignment);
        return result;
    }

    // The same size, format, filtering, edges and contents on Vulkan.
    void mirror(Rhi::TextureHandle handle, const char* label) {
        SCOPED_TRACE(label);
        const auto name = gl_name(handle);
        ASSERT_NE(name, 0u);
        const auto from = shape(name);
        ASSERT_TRUE(from.format);
        // The game makes its material layers as layered images, which stay arrays even with one
        // layer. A plain image with one layer would refuse to be sampled as an array.
        GLint minify = 0;
        GLfloat anisotropy = 1.0f;
        glGetTextureParameteriv(name, GL_TEXTURE_MIN_FILTER, &minify);
        // Asking a driver without the extension is an error that would fail every comparison.
        if (glfwExtensionSupported("GL_ARB_texture_filter_anisotropic") == GLFW_TRUE ||
            glfwExtensionSupported("GL_EXT_texture_filter_anisotropic") == GLFW_TRUE)
            glGetTextureParameterfv(name, GL_TEXTURE_MAX_ANISOTROPY, &anisotropy);
        const bool single_layer = from.target == GL_TEXTURE_2D_ARRAY && from.depth <= 1 &&
                                  from.width == from.height && minify == GL_LINEAR_MIPMAP_LINEAR;
        if (from.format->blocks || single_layer) {
            // Layered images always repeat and blend their levels.
            ASSERT_EQ(from.width, from.height);
            Rhi::LayeredImage layered;
            layered.side = static_cast<unsigned>(from.width);
            layered.layers = static_cast<unsigned>(std::max(from.depth, 1));
            layered.levels = static_cast<unsigned>(from.levels);
            layered.format = from.format->storage;
            layered.srgb_blocks = from.format->internal == GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM;
            layered.anisotropic = anisotropy > 1.0f;
            ASSERT_TRUE(draws->images().create(handle, layered, label));
            refresh(handle);
            return;
        }
        const auto parameter = [name](GLenum key) {
            GLint value = 0;
            glGetTextureParameteriv(name, key, &value);
            return value;
        };
        const auto wrap = [&](GLenum key) {
            switch (parameter(key)) {
                case GL_CLAMP_TO_EDGE:
                    return Rhi::SamplerWrap::ClampToEdge;
                case GL_CLAMP_TO_BORDER:
                    return Rhi::SamplerWrap::ClampToBorder;
                case GL_MIRRORED_REPEAT:
                    return Rhi::SamplerWrap::MirroredRepeat;
                default:
                    return Rhi::SamplerWrap::Repeat;
            }
        };
        TextureDesc desc;
        desc.width = static_cast<unsigned>(from.width);
        desc.height = static_cast<unsigned>(from.height);
        if (from.target == GL_TEXTURE_3D)
            desc.depth = static_cast<unsigned>(from.depth);
        else
            desc.layers = static_cast<unsigned>(std::max(from.depth, 1));
        desc.format = from.format->storage;
        // The default filter without levels is incomplete on OpenGL. A pass that
        // only fetches or draws to such an image does not care, so read it plainly.
        desc.min_filter =
            minify == GL_LINEAR                 ? Rhi::SamplerFilter::Linear
            : minify == GL_LINEAR_MIPMAP_LINEAR ? Rhi::SamplerFilter::LinearMipmapLinear
            : minify == GL_NEAREST_MIPMAP_LINEAR && from.levels > 1 ? Rhi::SamplerFilter::Default
                                                                    : Rhi::SamplerFilter::Nearest;
        desc.mag_filter = parameter(GL_TEXTURE_MAG_FILTER) == GL_NEAREST
                              ? Rhi::SamplerFilter::Nearest
                              : Rhi::SamplerFilter::Linear;
        desc.wrap_s = wrap(GL_TEXTURE_WRAP_S);
        desc.wrap_t = wrap(GL_TEXTURE_WRAP_T);
        desc.wrap_r = wrap(GL_TEXTURE_WRAP_R);
        if (desc.wrap_s == Rhi::SamplerWrap::ClampToBorder) {
            desc.has_border_color = true;
            glGetTextureParameterfv(name, GL_TEXTURE_BORDER_COLOR, desc.border_color.data());
        }
        desc.debug_label = label;
        ASSERT_TRUE(draws->create_texture(handle, desc, static_cast<unsigned>(from.levels)));
        refresh(handle);
    }

    // Copies the current OpenGL contents again, so both start a pass alike.
    void refresh(Rhi::TextureHandle handle) {
        const auto name = gl_name(handle);
        const auto from = shape(name);
        ASSERT_TRUE(from.format);
        for (int level = 0; level < from.levels; ++level)
            ASSERT_TRUE(
                draws->images().upload(handle, gl_bytes(name, from, level), unsigned(level)));
    }

    std::vector<float> gl_values(Rhi::TextureHandle handle) const {
        const auto name = gl_name(handle);
        const auto from = shape(name);
        return from.format ? channels(gl_bytes(name, from), from.format->layout)
                           : std::vector<float>{};
    }
    std::vector<float> vulkan_values(Rhi::TextureHandle handle) {
        const auto from = shape(gl_name(handle));
        auto* image = draws->texture(handle);
        EXPECT_TRUE(image);
        if (!image || !from.format)
            return {};
        const auto texel = from.format->layout.texel();
        std::vector<std::byte> bytes;
        const auto& desc = image->GetDesc();
        const auto layers = desc.Type == Diligent::RESOURCE_DIM_TEX_2D_ARRAY ? desc.ArraySize : 1u;
        for (std::uint32_t layer = 0; layer < layers; ++layer) {
            const auto part = vulkan->read(*image, texel, 0, layer);
            bytes.insert(bytes.end(), part.begin(), part.end());
        }
        return channels(bytes, from.format->layout);
    }

    // Runs the pass with the Vulkan device current.
    void on_vulkan(const std::function<void()>& pass) {
        const auto before = draws->draws();
        {
            const Rhi::DeviceScope scope(*draws);
            pass();
        }
        ASSERT_GT(draws->draws(), before) << draws->last_refusal();
        ASSERT_EQ(draws->last_refusal(), "");
    }

    static void expect_same(const std::vector<float>& actual,
                            const std::vector<float>& expected,
                            float tolerance,
                            const char* what) {
        ASSERT_EQ(actual.size(), expected.size()) << what;
        float worst = 0;
        std::size_t where = 0, count = 0;
        std::string places; // The first few, to tell an edge from a whole wrong image.
        for (std::size_t i = 0; i < actual.size(); ++i) {
            const float difference = std::abs(actual[i] - expected[i]);
            // A value that is not a number on one side only must fail as well.
            if (std::isnan(actual[i]) != std::isnan(expected[i])) {
                ADD_FAILURE() << what << " value " << i << ": " << actual[i] << " against "
                              << expected[i];
                return;
            }
            if (difference > tolerance && ++count <= 12)
                places += " " + std::to_string(i);
            if (difference > worst) {
                worst = difference;
                where = i;
            }
        }
        RecordProperty(std::string(what) + "_worst", std::to_string(worst));
        if (actual.empty())
            return;
        EXPECT_LE(worst, tolerance) << what << " value " << where << ": Vulkan " << actual[where]
                                    << ", OpenGL " << expected[where] << "; " << count << " of "
                                    << actual.size() << " values differ, at" << places;
    }

    // Guards against two blank images agreeing.
    static void expect_detail(const std::vector<float>& values, float least, const char* what) {
        ASSERT_FALSE(values.empty()) << what;
        const auto [low, high] = std::ranges::minmax_element(values);
        EXPECT_GT(*high - *low, least) << what << " must not be blank";
    }

    // Imports an OpenGL image with these contents and mirrors it.
    Rhi::TextureHandle input(const char* name,
                             int image_width,
                             int image_height,
                             GLenum internal,
                             GLenum format,
                             const std::vector<float>& values,
                             GLint filter = GL_NEAREST) {
        GLuint texture = 0;
        glCreateTextures(GL_TEXTURE_2D, 1, &texture);
        names.push_back(texture);
        glTextureStorage2D(texture, 1, internal, image_width, image_height);
        glTextureSubImage2D(
            texture, 0, 0, 0, image_width, image_height, format, GL_FLOAT, values.data());
        glTextureParameteri(texture, GL_TEXTURE_MIN_FILTER, filter);
        glTextureParameteri(texture, GL_TEXTURE_MAG_FILTER, filter);
        glTextureParameteri(texture, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTextureParameteri(texture, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        const auto handle = Resources::import_texture(registry, name, texture);
        mirror(handle, name);
        return handle;
    }
};
} // namespace VulkanTest
