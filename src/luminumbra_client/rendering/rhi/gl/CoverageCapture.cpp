#include "../CoverageCapture.h"
#include "../../AttributedGl.h"
#include "../../GBuffer.h"
#include "../../RenderContext.h"
#include "../PassResources.h"
#include "../Program.h"
#include "../ReadPixels.h"
#include "Compute.h"
#include "LegacyLabels.h"
#include "ReadPixels.h"
#include "Resources.h"

#include <algorithm>
#include <array>
#include <glm/gtc/type_ptr.hpp>
#include <nlohmann/json.hpp>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering::Rhi {
namespace {
using Json = nlohmann::json;
using Gl::Resources;

GLuint depth_target(const GBuffer& gbuffer, Extent extent) {
    if (!gbuffer.owner || !extent.width || !extent.height)
        return 0;
    const auto& resources = *gbuffer.owner;
    const auto target = Resources::name(resources, gbuffer.target);
    const auto depth =
        Resources::sampled_name(resources, gbuffer.images[5], ViewDimension::Image2D);
    if (!target || !depth || !glIsFramebuffer(target) || !glIsTexture(depth) ||
        glCheckNamedFramebufferStatus(target, GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return 0;
    const auto property = [&](GLenum key) {
        GLint value = 0;
        glGetNamedFramebufferAttachmentParameteriv(target, GL_DEPTH_ATTACHMENT, key, &value);
        return value;
    };
    if (property(GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE) != GL_TEXTURE ||
        static_cast<GLuint>(property(GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME)) != depth ||
        property(GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL) != 0)
        return 0;
    GLint width = 0, height = 0;
    glGetTextureLevelParameteriv(depth, 0, GL_TEXTURE_WIDTH, &width);
    glGetTextureLevelParameteriv(depth, 0, GL_TEXTURE_HEIGHT, &height);
    return width > 0 && height > 0 && static_cast<u32>(width) == extent.width &&
                   static_cast<u32>(height) == extent.height
               ? target
               : 0;
}

// Read existing pass inputs without rebinding textures or rerunning the scene.
// One plane at a time: at most 16M pixels / 256 MiB and 64 volume slices.
bool CaptureTexture(
    const CoverageSink& write, const char* name, GLuint texture, GLenum format, int channels) {
    if (texture == 0) {
        return write({name});
    }
    if (!glIsTexture(texture)) {
        return false;
    }
    GLint width = 0, height = 0, layers = 0;
    glGetTextureLevelParameteriv(texture, 0, GL_TEXTURE_WIDTH, &width);
    glGetTextureLevelParameteriv(texture, 0, GL_TEXTURE_HEIGHT, &height);
    glGetTextureLevelParameteriv(texture, 0, GL_TEXTURE_DEPTH, &layers);
    if (glGetError() != GL_NO_ERROR || width <= 0 || height <= 0 || layers < 1)
        return false;
    const Extent extent{static_cast<u32>(width), static_cast<u32>(height)};
    if (!coverage_extent_supported(extent, static_cast<u32>(layers)))
        return false;
    if ((channels != 1 && channels != 3 && channels != 4) || (channels == 4 && format != GL_RGBA)) {
        return false;
    }
    const auto count = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) *
                       static_cast<std::size_t>(channels);
    std::vector<float> values(count);
    const int output_channels = format == GL_RGBA ? 1 : channels;
    for (int layer = 0; layer < layers; ++layer) {
        values.resize(count);
        glGetTextureSubImage(texture,
                             0,
                             0,
                             0,
                             layer,
                             width,
                             height,
                             1,
                             format,
                             GL_FLOAT,
                             static_cast<GLsizei>(count * sizeof(float)),
                             values.data());
        if (format == GL_RGBA) {
            const auto plane_pixels = count / 4u;
            for (std::size_t pixel = 0; pixel < plane_pixels; ++pixel) {
                values[pixel] = values[pixel * 4u + 3u];
            }
            values.resize(plane_pixels);
        }
        if (glGetError() != GL_NO_ERROR || !write({name,
                                                   texture,
                                                   extent,
                                                   static_cast<u32>(layers),
                                                   static_cast<u32>(layer),
                                                   output_channels,
                                                   values}))
            return false;
    }
    return true;
}

// Replay only the existing fog fragment program into private storage, using
// its unchanged uploaded uniforms and current-frame inputs. No scene advancement.
struct FogReadback {
    static constexpr HistoryClass history_class = HistoryClass::Other;
    static_assert(history_class == HistoryClass::Other);

    GLint draw_fbo = 0, program = 0, vao = 0, active = 0;
    std::array<GLint, 4> viewport{}, texture_2d{}, texture_3d{};
    std::array<GLboolean, 4> mask{};
    std::array<GLint, 2> polygon_mode{};
    static constexpr std::array<GLenum, 4> capabilities{
        GL_DEPTH_TEST, GL_SCISSOR_TEST, GL_CULL_FACE, GL_RASTERIZER_DISCARD};
    std::array<GLboolean, capabilities.size()> enabled{};
    GLboolean blend = GL_FALSE;
    GLuint texture = 0, fbo = 0;
    FogReadback(const FogReadback&) = delete;
    FogReadback& operator=(const FogReadback&) = delete;
    FogReadback() {
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_fbo);
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        glGetIntegerv(GL_VIEWPORT, viewport.data());
        glGetBooleani_v(GL_COLOR_WRITEMASK, 0, mask.data());
        blend = glIsEnabledi(GL_BLEND, 0);
        glDisablei(GL_BLEND, 0);
        glGetIntegerv(GL_POLYGON_MODE, polygon_mode.data());
        glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        for (std::size_t unit = 0; unit < texture_2d.size(); ++unit) {
            glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(unit));
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture_2d[unit]);
            glGetIntegerv(GL_TEXTURE_BINDING_3D, &texture_3d[unit]);
        }
        for (std::size_t index = 0; index < capabilities.size(); ++index) {
            enabled[index] = glIsEnabled(capabilities[index]);
            glDisable(capabilities[index]);
        }
        glColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    }
    ~FogReadback() {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(draw_fbo));
        AttributedGl::UseProgram(glUseProgram, static_cast<GLuint>(program));
        glBindVertexArray(static_cast<GLuint>(vao));
        glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        glColorMaski(0, mask[0], mask[1], mask[2], mask[3]);
        if (blend) {
            glEnablei(GL_BLEND, 0);
        }
        glPolygonMode(GL_FRONT_AND_BACK, static_cast<GLenum>(polygon_mode[0]));
        for (std::size_t index = 0; index < capabilities.size(); ++index) {
            if (enabled[index]) {
                glEnable(capabilities[index]);
            }
        }
        for (std::size_t unit = 0; unit < texture_2d.size(); ++unit) {
            glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(unit));
            glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(texture_2d[unit]));
            glBindTexture(GL_TEXTURE_3D, static_cast<GLuint>(texture_3d[unit]));
        }
        glActiveTexture(static_cast<GLenum>(active));
        glDeleteFramebuffers(1, &fbo);
        glDeleteTextures(1, &texture);
    }
};

bool HasTextureStorage(GLuint texture) {
    if (texture == 0 || glIsTexture(texture) != GL_TRUE) {
        return false;
    }
    GLint width = 0, height = 0, depth = 0;
    glGetTextureLevelParameteriv(texture, 0, GL_TEXTURE_WIDTH, &width);
    glGetTextureLevelParameteriv(texture, 0, GL_TEXTURE_HEIGHT, &height);
    glGetTextureLevelParameteriv(texture, 0, GL_TEXTURE_DEPTH, &depth);
    return glGetError() == GL_NO_ERROR && width > 0 && height > 0 && depth > 0;
}

bool CaptureFog(const CoverageSink& write,
                GLuint program,
                const RenderContext& context,
                GLuint froxel) {
    const auto quad = Resources::name(context.registry, context.fullscreen.quad);
    if (!quad || glIsVertexArray(quad) != GL_TRUE) {
        return false;
    }
    const std::array<GLuint, 3> inputs{
        Resources::name(context.registry, context.fullscreen.sampled_depth),
        Resources::name(context.registry, context.sky_view),
        Resources::name(context.registry, context.transmittance)};
    for (const auto input : inputs) {
        if (!HasTextureStorage(input)) {
            return false;
        }
    }
    // Use the mode already uploaded by the aerial pass, including frozen replay.
    // A volume is required only when the fragment program will sample it.
    GLint volumetric_mode = 0;
    const auto location = glGetUniformLocation(program, "u_volumetricMode");
    if (location < 0)
        return false;
    glGetUniformiv(program, location, &volumetric_mode);
    if (glGetError() != GL_NO_ERROR || (volumetric_mode != 0 && !HasTextureStorage(froxel))) {
        return false;
    }
    FogReadback restore;
    // The caller has admitted at most 16M pixels. Private RGBA32F <= 256 MiB.
    glCreateTextures(GL_TEXTURE_2D, 1, &restore.texture);
    if (!restore.texture)
        return false;
    Gl::label_gl_object(GL_TEXTURE, restore.texture, "terrain_coverage_capture.restore.texture");
    glTextureStorage2D(restore.texture,
                       1,
                       GL_RGBA32F,
                       static_cast<GLsizei>(context.internal_w()),
                       static_cast<GLsizei>(context.internal_h()));
    glCreateFramebuffers(1, &restore.fbo);
    if (!restore.fbo)
        return false;
    Gl::label_gl_object(GL_FRAMEBUFFER, restore.fbo, "terrain_coverage_capture.restore.fbo");
    glNamedFramebufferTexture(restore.fbo, GL_COLOR_ATTACHMENT0, restore.texture, 0);
    glNamedFramebufferDrawBuffer(restore.fbo, GL_COLOR_ATTACHMENT0);
    if (glGetError() != GL_NO_ERROR ||
        glCheckNamedFramebufferStatus(restore.fbo, GL_DRAW_FRAMEBUFFER) !=
            GL_FRAMEBUFFER_COMPLETE) {
        return false;
    }
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, restore.fbo);
    glViewport(0,
               0,
               static_cast<GLsizei>(context.internal_w()),
               static_cast<GLsizei>(context.internal_h()));
    for (std::size_t unit = 0; unit < inputs.size(); ++unit) {
        glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(unit));
        glBindTexture(GL_TEXTURE_2D, inputs[unit]);
    }
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_3D, froxel);
    AttributedGl::UseProgram(glUseProgram, program);
    glBindVertexArray(quad);
    AttributedGl::Submit(glDrawArrays, GLenum{GL_TRIANGLE_STRIP}, 0, 4);
    return glGetError() == GL_NO_ERROR &&
           CaptureTexture(write, "aerial-inscatter", restore.texture, GL_RGB, 3) &&
           CaptureTexture(write, "aerial-opacity", restore.texture, GL_RGBA, 4);
}

// The same reads on a device without OpenGL.
constexpr auto kDepthImage = std::size_t{5};

bool device_plane(const GBuffer& gbuffer, Extent extent, std::size_t index) {
    // A target never changes its images there, so both live or neither does.
    const auto* device = PassResources::current();
    return gbuffer.owner && extent.width && extent.height &&
           PassResources::owner(gbuffer.target) == device &&
           device->size(gbuffer.images[index], 0) == std::pair(extent.width, extent.height);
}

struct DevicePlane {
    const char* name;
    TextureHandle texture;
    int channels; // Three colors, or one value.
    PixelFormat format = PixelFormat::RGBA32F;
    int first = 0; // The channel in the format.
};

bool capture_plane(const CoverageSink& write,
                   const RenderResourceRegistry& resources,
                   const DevicePlane& plane,
                   u32 identity) {
    if (!plane.texture)
        return write({plane.name});
    const auto shape = PassResources::current()->shape(plane.texture);
    const Extent extent{shape.width, shape.height};
    if (!coverage_extent_supported(extent, shape.layers))
        return false;
    const std::size_t stored = plane.format == PixelFormat::RGBA32F ? 4 : 1;
    const auto channels = static_cast<std::size_t>(plane.channels);
    const auto pixels = std::size_t{shape.width} * shape.height;
    std::vector<float> texels(pixels * stored);
    std::vector<float> values(pixels * channels);
    for (u32 layer = 0; layer < shape.layers; ++layer) {
        if (!read_pixels(TextureSlice{resources, plane.texture, 0, layer},
                         {0, 0, extent},
                         plane.format,
                         std::as_writable_bytes(std::span(texels))))
            return false;
        for (std::size_t pixel = 0; pixel < pixels; ++pixel)
            for (std::size_t channel = 0; channel < channels; ++channel)
                values[pixel * channels + channel] =
                    texels[pixel * stored + static_cast<std::size_t>(plane.first) + channel];
        if (!write({plane.name, identity, extent, shape.layers, layer, plane.channels, values}))
            return false;
    }
    return true;
}

bool capture_device_fog(const CoverageSink& write,
                        ProgramHandle program,
                        const RenderContext& context,
                        TextureHandle froxel,
                        u32 identity) {
    auto& device = *PassResources::current();
    const auto& resources = *context.registry;
    const auto [scene, depth, quad] = context.fullscreen_inputs();
    if (!quad || !device.shape(depth) || !device.shape(context.sky_view) ||
        !device.shape(context.transmittance))
        return false;
    const auto* receiver = current_device().uniforms();
    const auto uniforms = receiver ? receiver->read_uniforms(program) : std::vector<UniformRead>{};
    const auto mode = std::ranges::find(uniforms, "u_volumetricMode", &UniformRead::name);
    if (mode == uniforms.end() || !std::holds_alternative<int>(mode->value))
        return false;
    const bool volumetric = std::get<int>(mode->value) != 0;
    if (volumetric && !device.shape(froxel))
        return false;

    const Extent extent{context.internal_w(), context.internal_h()};
    TextureDesc desc;
    desc.width = extent.width;
    desc.height = extent.height;
    desc.format = StorageFormat::RGBA32F;
    desc.min_filter = desc.mag_filter = SamplerFilter::Nearest;
    const auto image = device.create_texture(desc, "terrain_coverage_capture.restore.texture");
    if (!image)
        return false;
    const auto target = device.create_target({{&image, 1}, {}, {}});
    const SampledTexture inputs[] = {
        {"gDepth", depth},
        {"u_skyViewLut", context.sky_view},
        {"u_transmittanceLut", context.transmittance},
        {"u_froxelIntegrated",
         volumetric ? froxel : TextureHandle{},
         ViewDimension::Volume3D,
         !volumetric},
    };
    // No parameters, so the program keeps those of the frame.
    const bool captured =
        target &&
        current_device().graphics().draw_fullscreen({
            .program = program,
            .resources = resources,
            .target = target,
            .width = extent.width,
            .height = extent.height,
            .geometry = quad,
            .state = Presentation{.window = false},
            .binding_exit = BindingExit::Keep,
            .textures = inputs,
        }) &&
        capture_plane(write, resources, {"aerial-inscatter", image, 3}, identity) &&
        capture_plane(
            write, resources, {"aerial-opacity", image, 1, PixelFormat::RGBA32F, 3}, identity);
    if (target)
        device.release(target);
    device.release(image);
    return captured;
}

bool capture_device_sources(const RenderContext& context,
                            TextureHandle integrated,
                            ProgramHandle aerial,
                            const CoverageSink& write) {
    auto& device = *PassResources::current();
    const auto& scene = context.fullscreen.scene;
    if (aerial && PassResources::owner(aerial) != &device)
        return false;
    if (integrated) {
        const auto shape = device.shape(integrated);
        if (!shape.volume || shape.channels != 4)
            return false;
    }
    const auto planes = std::to_array<DevicePlane>({
        {"lit-scene", scene.color, 3},
        {"opaque-scene", scene.opaque, 3},
        {"sky-view", context.sky_view, 3},
        {"transmittance", context.transmittance, 3},
        {"ambient-ssao", context.ssao_blur, 1},
        {"shadow-depth", context.shadow_depth_array, 1, PixelFormat::Depth32F},
        {"shadow-tint", context.shadow_tint_array, 3},
        {"fog-inscatter", integrated, 3},
        {"fog-transmittance", integrated, 1, PixelFormat::RGBA32F, 3},
    });
    // There are no names to tell the images apart, so each gets the place where it comes first.
    for (const auto& plane : planes) {
        const auto first = std::ranges::find(planes, plane.texture, &DevicePlane::texture);
        if (!capture_plane(
                write, *context.registry, plane, static_cast<u32>(first - planes.begin()) + 1))
            return false;
    }
    return (!aerial ||
            capture_device_fog(
                write, aerial, context, integrated, static_cast<u32>(planes.size()) + 1)) &&
           current_device().loss().empty();
}

Json device_uniforms(ProgramHandle program) {
    const auto* receiver = current_device().uniforms();
    if (!receiver || PassResources::owner(program) != PassResources::current())
        return {{"status", "invalid_program"}};
    Json uniforms = Json::object();
    for (const auto& read : receiver->read_uniforms(program))
        std::visit(
            [&]<class T>(const T& value) {
                if constexpr (std::is_same_v<T, int> || std::is_same_v<T, bool>)
                    uniforms[read.name] = static_cast<int>(value);
                else if constexpr (std::is_same_v<T, float>)
                    uniforms[read.name] = std::vector{value};
                else {
                    const auto* first = glm::value_ptr(value);
                    uniforms[read.name] =
                        std::vector<float>(first, first + sizeof(T) / sizeof(float));
                }
            },
            read.value);
    return uniforms;
}

} // namespace

void read_coverage_peak(const GBuffer& gbuffer, Extent extent, float& depth) {
    if (without_opengl()) {
        float value = 0;
        if (device_plane(gbuffer, extent, kDepthImage) &&
            read_pixels(TextureSlice{*gbuffer.owner, gbuffer.images[kDepthImage]},
                        {extent.width / 2u, extent.height / 2u, {1, 1}},
                        PixelFormat::Depth32F,
                        std::as_writable_bytes(std::span(&value, 1))))
            depth = value;
        return;
    }
    const auto target = depth_target(gbuffer, extent);
    if (!target)
        return;
    const Gl::ScopedPack pack;
    const Gl::ScopedReadBuffer read(target, GL_NONE);
    glReadPixels(static_cast<GLint>(extent.width / 2u),
                 static_cast<GLint>(extent.height / 2u),
                 1,
                 1,
                 GL_DEPTH_COMPONENT,
                 GL_FLOAT,
                 &depth);
}

bool coverage_target_valid(const GBuffer& gbuffer, Extent extent) {
    if (without_opengl())
        return coverage_extent_supported(extent) &&
               std::ranges::all_of(
                   std::array<std::size_t, 4>{0, 1, 2, kDepthImage},
                   [&](std::size_t image) { return device_plane(gbuffer, extent, image); });
    const auto target = depth_target(gbuffer, extent);
    if (!target || !coverage_extent_supported(extent))
        return false;
    for (u32 i = 0; i < 3; ++i) {
        Extent actual{};
        u32 texture = 0;
        if (!Gl::color_attachment(target, i, actual, texture) || !texture ||
            texture != Resources::name(*gbuffer.owner, gbuffer.images[i]) ||
            actual.width != extent.width || actual.height != extent.height)
            return false;
    }
    return true;
}

bool capture_coverage_sources(const RenderContext& context,
                              TextureHandle integrated,
                              ProgramHandle aerial,
                              const CoverageSink& write) {
    if (!context.registry || !write ||
        !coverage_extent_supported({context.internal_w(), context.internal_h()}))
        return false;
    const auto& resources = *context.registry;
    const auto& scene = context.fullscreen.scene;
    if (resources.texture("shadow_depth_cascades") != context.shadow_depth_array ||
        resources.texture("shadow_tint_cascades") != context.shadow_tint_array ||
        resources.texture("ssao_blur") != context.ssao_blur)
        return false;
    if (without_opengl())
        return capture_device_sources(context, integrated, aerial, write);
    const auto program = Gl::program_name(aerial);
    if (aerial && (!program || !glIsProgram(program)))
        return false;
    const auto froxel =
        Gl::copy_image_name(integrated, ViewDimension::Volume3D, ImageFormat::Rgba16Float);
    if (integrated && !froxel)
        return false;
    {
        const Gl::ScopedPack pack;
        if (!CaptureTexture(
                write, "lit-scene", Resources::name(resources, scene.color), GL_RGB, 3) ||
            !CaptureTexture(
                write, "opaque-scene", Resources::name(resources, scene.opaque), GL_RGB, 3) ||
            !CaptureTexture(
                write, "sky-view", Resources::name(resources, context.sky_view), GL_RGB, 3) ||
            !CaptureTexture(write,
                            "transmittance",
                            Resources::name(resources, context.transmittance),
                            GL_RGB,
                            3) ||
            !CaptureTexture(
                write, "ambient-ssao", Resources::name(resources, context.ssao_blur), GL_RED, 1) ||
            !CaptureTexture(write,
                            "shadow-depth",
                            Resources::name(resources, context.shadow_depth_array),
                            GL_DEPTH_COMPONENT,
                            1) ||
            !CaptureTexture(write,
                            "shadow-tint",
                            Resources::name(resources, context.shadow_tint_array),
                            GL_RGB,
                            3) ||
            !CaptureTexture(write, "fog-inscatter", froxel, GL_RGB, 3) ||
            !CaptureTexture(write, "fog-transmittance", froxel, GL_RGBA, 4))
            return false;
        if (program && !CaptureFog(write, program, context, froxel))
            return false;
    }
    return glGetError() == GL_NO_ERROR;
}

// Values are the uniforms already uploaded for this frame, including optional
// canopy controls and fog defaults. Sampler values identify units, not images.
Json capture_coverage_uniforms(ProgramHandle handle) {
    Json uniforms = Json::object();
    if (!handle) {
        return uniforms;
    }
    if (without_opengl())
        return device_uniforms(handle);
    const auto program = Gl::program_name(handle);
    if (!program || !glIsProgram(program))
        return {{"status", "invalid_program"}};
    GLint count = 0;
    glGetProgramiv(program, GL_ACTIVE_UNIFORMS, &count);
    // Production programs are small; refuse oversized reflection explicitly.
    if (count < 0 || count > 512) {
        return {{"status", "reflection_limit"}};
    }
    for (GLint index = 0; index < count; ++index) {
        std::array<char, 256> name{};
        GLsizei length = 0;
        GLint size = 0;
        GLenum type = 0;
        glGetActiveUniform(program,
                           static_cast<GLuint>(index),
                           static_cast<GLsizei>(name.size()),
                           &length,
                           &size,
                           &type,
                           name.data());
        if (length <= 0 || length >= static_cast<GLsizei>(name.size() - 1) || size < 1 ||
            size > 64) {
            uniforms["status"] = "reflection_limit";
            return uniforms;
        }
        const int components = type == GL_FLOAT_MAT4   ? 16
                               : type == GL_FLOAT_VEC4 ? 4
                               : type == GL_FLOAT_VEC3 ? 3
                               : type == GL_FLOAT_VEC2 ? 2
                               : type == GL_FLOAT      ? 1
                                                       : 0;
        const std::string base(name.data(), static_cast<std::size_t>(length));
        for (GLint element = 0; element < size; ++element) {
            std::string key = base;
            if (size > 1) {
                const auto bracket = key.find("[0]");
                if (bracket == std::string::npos) {
                    continue;
                }
                key.replace(bracket, 3, "[" + std::to_string(element) + "]");
            }
            const GLint location = glGetUniformLocation(program, key.c_str());
            if (location < 0) {
                continue; // Uniform-block members have no default-block location.
            }
            if (components != 0) {
                std::array<float, 16> values{};
                glGetUniformfv(program, location, values.data());
                uniforms[key] = std::vector<float>(values.begin(), values.begin() + components);
            } else if (type == GL_INT || type == GL_BOOL || type == GL_SAMPLER_2D ||
                       type == GL_SAMPLER_3D || type == GL_SAMPLER_2D_ARRAY) {
                GLint value = 0;
                glGetUniformiv(program, location, &value);
                uniforms[key] = value;
            }
        }
    }
    if (glGetError() != GL_NO_ERROR)
        return {{"status", "read_error"}};
    return uniforms;
}
} // namespace Luminumbra::Rendering::Rhi
