/*
 * This source file is part of RmlUi, the HTML/CSS Interface Middleware
 *
 * For the latest information, see http://github.com/mikke89/RmlUi
 *
 * Copyright (c) 2008-2010 CodePoint Ltd, Shift Technology Ltd
 * Copyright (c) 2019-2023 The RmlUi Team, and contributors
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 *
 */

#include "app/FrameAttribution.h"

#include <array>
#include <cstddef>
#include <cstdint>

#include "../TgaTexture.h"
#include "RmlUi_Renderer_GL3.h"
#include "UiFilterCache.h"
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/DecorationTypes.h>
#include <RmlUi/Core/FileInterface.h>
#include <RmlUi/Core/Geometry.h>
#include <RmlUi/Core/Log.h>
#include <RmlUi/Core/Math.h>
#include <RmlUi/Core/MeshUtilities.h>
#include <RmlUi/Core/Platform.h>
#include <RmlUi/Core/SystemInterface.h>
#include <algorithm>
#include <string.h>

// Determines the anti-aliasing quality when creating layers. Enables better-looking visuals,
// especially when transforms are applied.
#ifndef RMLUI_NUM_MSAA_SAMPLES
#define RMLUI_NUM_MSAA_SAMPLES 2
#endif

using RmlGfx::UniformId;

enum class ShaderGradientFunction {
    Linear,
    Radial,
    Conic,
    RepeatingLinear,
    RepeatingRadial,
    RepeatingConic
}; // Matches the gradient shader in the adapter.

RenderInterface_GL3::RenderInterface_GL3() {
    if (programs) {
        Rml::Mesh mesh;
        Rml::MeshUtilities::GenerateQuad(mesh, Rml::Vector2f(-1), Rml::Vector2f(2), {});
        fullscreen_quad_geometry =
            RenderInterface_GL3::CompileGeometry(mesh.vertices, mesh.indices);
    }
}

RenderInterface_GL3::~RenderInterface_GL3() {
    for (const auto& entry : filter_quad_cache.entries())
        if (entry.valid && entry.value)
            RenderInterface_GL3::ReleaseGeometry(entry.value);
    if (fullscreen_quad_geometry) {
        RenderInterface_GL3::ReleaseGeometry(fullscreen_quad_geometry);
        fullscreen_quad_geometry = {};
    }
}

void RenderInterface_GL3::SetViewport(int width, int height, int offset_x, int offset_y) {
    viewport_width = Rml::Math::Max(width, 1);
    viewport_height = Rml::Math::Max(height, 1);
    viewport_offset_x = offset_x;
    viewport_offset_y = offset_y;
    projection = Rml::Matrix4f::ProjectOrtho(
        0, (float)viewport_width, (float)viewport_height, 0, -10000, 10000);
}

void RenderInterface_GL3::BeginFrame() {
    RMLUI_ASSERT(viewport_width >= 1 && viewport_height >= 1);

    canvas.begin(viewport_width, viewport_height);
    SetTransform(nullptr);

    render_layers.BeginFrame(viewport_width, viewport_height);
    canvas.bind(render_layers.GetLayerFramebuffer(render_layers.GetTopLayerHandle()));
    if (render_layers.IsLayerUsable(render_layers.GetTopLayerHandle())) {
        canvas.clear();
    }

    UseProgram(ProgramId::None);
    program_transform_dirty.set();
    scissor_state = Rml::Rectanglei::MakeInvalid();
}

void RenderInterface_GL3::EndFrame() {
    if (render_layers.IsLayerUsable(render_layers.GetTopLayerHandle()) &&
        render_layers.HasPostprocessTargets(1)) {
        const RmlGfx::Target& fb_active = render_layers.GetTopLayer();
        const RmlGfx::Target& fb_postprocess = render_layers.GetPostprocessPrimary();

        const bool resolved = canvas.resolve(fb_active, fb_postprocess);
        canvas.window();
        if (resolved) {
            canvas.viewport(viewport_offset_x, viewport_offset_y, viewport_width, viewport_height);
            filter_image = fb_postprocess.image;
            UseProgram(ProgramId::Passthrough);
            DrawFullscreenQuad();
        }
    } else {
        canvas.window();
    }

    render_layers.EndFrame();

    canvas.end();
}

void RenderInterface_GL3::Clear() {
    canvas.clear(true);
}

Rml::CompiledGeometryHandle
RenderInterface_GL3::CompileGeometry(Rml::Span<const Rml::Vertex> vertices,
                                     Rml::Span<const int> indices) {
    static_assert(sizeof(Rml::Vertex) == 20 && offsetof(Rml::Vertex, position) == 0 &&
                  offsetof(Rml::Vertex, colour) == 8 && offsetof(Rml::Vertex, tex_coord) == 12);
    return canvas.compile(std::as_bytes(std::span(vertices.data(), vertices.size())),
                          {indices.data(), indices.size()});
}

void RenderInterface_GL3::RenderGeometry(Rml::CompiledGeometryHandle handle,
                                         Rml::Vector2f translation,
                                         Rml::TextureHandle texture) {
    // Failed layers must not draw content into their cached fallback target.
    if (texture != TexturePostprocess && render_layers.HasUnusableTopLayer()) {
        return;
    }
    const auto* geometry = canvas.geometry(handle);
    if (!geometry)
        return;
    if (texture == TexturePostprocess) {
        canvas.draw(program, *geometry, filter_image, filter_mask);
        filter_mask = {};
        return;
    }
    const bool keep_image = texture == TextureEnableWithoutBinding;
    const auto image = canvas.texture(texture);
    if (texture && !keep_image && !image)
        return;
    UseProgram(texture ? ProgramId::Texture : ProgramId::Color);
    SubmitTransformUniform(translation);
    canvas.draw(program, *geometry, image, {}, keep_image);
}

void RenderInterface_GL3::ReleaseGeometry(Rml::CompiledGeometryHandle handle) {
    canvas.release_geometry(handle);
}

/// Flip the vertical axis of the rectangle, and move its origin to the vertically opposite side of
/// the viewport.
/// @note Changes the coordinate system from RmlUi to framebuffer coordinates, or equivalently in
/// reverse.
/// @note The Rectangle::Top and Rectangle::Bottom members will have reverse meaning in the returned
/// rectangle.
static Rml::Rectanglei VerticallyFlipped(Rml::Rectanglei rect, int viewport_height) {
    RMLUI_ASSERT(rect.Valid());
    Rml::Rectanglei flipped_rect = rect;
    flipped_rect.p0.y = viewport_height - rect.p1.y;
    flipped_rect.p1.y = viewport_height - rect.p0.y;
    return flipped_rect;
}

void RenderInterface_GL3::SetScissor(Rml::Rectanglei region, bool vertically_flip) {
    if (region.Valid() != scissor_state.Valid()) {
        canvas.scissor(region.Valid());
    }

    if (region.Valid() && vertically_flip)
        region = VerticallyFlipped(region, viewport_height);

    if (region.Valid() && region != scissor_state) {
        // Some render APIs don't like offscreen positions (WebGL in particular), so clamp them to
        // the viewport.
        const int x = Rml::Math::Clamp(region.Left(), 0, viewport_width);
        const int y = Rml::Math::Clamp(viewport_height - region.Bottom(), 0, viewport_height);

        canvas.scissor(x, y, region.Width(), region.Height());
    }

    scissor_state = region;
}

void RenderInterface_GL3::EnableScissorRegion(bool enable) {
    // Assume enable is immediately followed by a SetScissorRegion call, and ignore it here.
    if (!enable)
        SetScissor(Rml::Rectanglei::MakeInvalid(), false);
}

void RenderInterface_GL3::SetScissorRegion(Rml::Rectanglei region) {
    SetScissor(region);
}

void RenderInterface_GL3::EnableClipMask(bool enable) {
    canvas.clip(enable);
}

void RenderInterface_GL3::RenderToClipMask(Rml::ClipMaskOperation operation,
                                           Rml::CompiledGeometryHandle geometry,
                                           Rml::Vector2f translation) {
    if (render_layers.HasUnusableTopLayer()) {
        return;
    }
    if (!canvas.geometry(geometry))
        return;
    using Rml::ClipMaskOperation;
    using RmlGfx::Clip;
    canvas.begin_clip(operation == ClipMaskOperation::Set          ? Clip::Set
                      : operation == ClipMaskOperation::SetInverse ? Clip::SetInverse
                                                                   : Clip::Intersect);
    RenderGeometry(geometry, translation, {});
    canvas.end_clip();
}

Rml::TextureHandle RenderInterface_GL3::LoadTexture(Rml::Vector2i& texture_dimensions,
                                                    const Rml::String& source) {
    const Luminumbra::Client::Attribution::PhaseScope phase_scope(
        Luminumbra::Client::Attribution::Phase::TextureLoad);
    auto image = Luminumbra::Client::UiTexture::LoadTga(*Rml::GetFileInterface(), source);
    if (image.pixels.empty()) {
        Rml::Log::Message(Rml::Log::LT_ERROR, "Invalid or incomplete 24/32-bit TGA texture.");
        return {};
    }
    const Rml::Vector2i dimensions(image.width, image.height);
    const auto texture = GenerateTexture({image.pixels.data(), image.pixels.size()}, dimensions);
    if (texture) {
        texture_dimensions = dimensions;
    }
    return texture;
}

bool RenderInterface_GL3::UpdateTexture(Rml::TextureHandle texture_handle,
                                        Rml::Span<const Rml::byte> source_data,
                                        Rml::Vector2i source_dimensions) {
    return canvas.update_texture(texture_handle,
                                 {source_data.data(), source_data.size()},
                                 source_dimensions.x,
                                 source_dimensions.y);
}

Rml::TextureHandle RenderInterface_GL3::GenerateTexture(Rml::Span<const Rml::byte> source_data,
                                                        Rml::Vector2i source_dimensions) {
    const Luminumbra::Client::Attribution::PhaseScope texture_phase(
        Luminumbra::Client::Attribution::Phase::TextureLoad);
    if (!Luminumbra::Client::UiTexture::ValidRgbaData(
            source_data.data(), source_data.size(), source_dimensions.x, source_dimensions.y)) {
        return {};
    }

    const auto texture_id = canvas.create_texture(
        {source_data.data(), source_data.size()}, source_dimensions.x, source_dimensions.y);
    if (texture_id == 0) {
        Rml::Log::Message(Rml::Log::LT_ERROR, "Failed to generate texture.");
        return {};
    }
    return texture_id;
}

void RenderInterface_GL3::DrawFullscreenQuad() {
    RenderGeometry(fullscreen_quad_geometry, {}, RenderInterface_GL3::TexturePostprocess);
}

void RenderInterface_GL3::DrawFullscreenQuad(Rml::Vector2f uv_offset, Rml::Vector2f uv_scaling) {
    if (uv_offset == Rml::Vector2f() && uv_scaling == Rml::Vector2f(1.f)) {
        DrawFullscreenQuad();
        return;
    }
    const Luminumbra::Client::FilterQuadKey key{.offset_x = uv_offset.x,
                                                .offset_y = uv_offset.y,
                                                .scale_x = uv_scaling.x,
                                                .scale_y = uv_scaling.y};
    if (const auto* cached = filter_quad_cache.find(key)) {
        RenderGeometry(*cached, {}, RenderInterface_GL3::TexturePostprocess);
        return;
    }
    Rml::Mesh mesh;
    Rml::MeshUtilities::GenerateQuad(mesh, Rml::Vector2f(-1), Rml::Vector2f(2), {});
    if (uv_offset != Rml::Vector2f() || uv_scaling != Rml::Vector2f(1.f)) {
        for (Rml::Vertex& vertex : mesh.vertices)
            vertex.tex_coord = (vertex.tex_coord * uv_scaling) + uv_offset;
    }
    const Rml::CompiledGeometryHandle geometry = CompileGeometry(mesh.vertices, mesh.indices);
    RenderGeometry(geometry, {}, RenderInterface_GL3::TexturePostprocess);
    const auto replaced = filter_quad_cache.store(key, geometry);
    if (replaced)
        ReleaseGeometry(replaced);
}

static Rml::Colourf ConvertToColorf(Rml::ColourbPremultiplied c0) {
    Rml::Colourf result;
    for (int i = 0; i < 4; i++)
        result[i] = (1.f / 255.f) * float(c0[i]);
    return result;
}

static void SigmaToParameters(const float desired_sigma, int& out_pass_level, float& out_sigma) {
    constexpr int max_num_passes = 10;
    static_assert(max_num_passes < 31, "");
    constexpr float max_single_pass_sigma = 3.0f;
    out_pass_level = Rml::Math::Clamp(
        Rml::Math::Log2(int(desired_sigma * (2.f / max_single_pass_sigma))), 0, max_num_passes);
    out_sigma =
        Rml::Math::Clamp(desired_sigma / float(1 << out_pass_level), 0.0f, max_single_pass_sigma);
}

static void SetTexCoordLimits(const RmlGfx::Programs& programs,
                              Rml::Rectanglei rectangle_flipped,
                              Rml::Vector2i framebuffer_size) {
    // Offset by half-texel values so that texture lookups are clamped to fragment centers, thereby
    // avoiding color bleeding from neighboring texels due to bilinear interpolation.
    const Rml::Vector2f min = (Rml::Vector2f(rectangle_flipped.p0) + Rml::Vector2f(0.5f)) /
                              Rml::Vector2f(framebuffer_size);
    const Rml::Vector2f max = (Rml::Vector2f(rectangle_flipped.p1) - Rml::Vector2f(0.5f)) /
                              Rml::Vector2f(framebuffer_size);

    programs.set(UniformId::TexCoordMin, min.x, min.y);
    programs.set(UniformId::TexCoordMax, max.x, max.y);
}

static void SetBlurWeights(const RmlGfx::Programs& programs, float sigma) {
    constexpr int num_weights = RmlGfx::BlurWeights;
    // Only sigma determines the normalized kernel. Eight exact entries avoid
    // repeated exponentials for the shipped blur/shadow radii, with no GL state
    // assumptions and no change to the shader's uniform upload.
    using Weights = std::array<float, num_weights>;
    thread_local Luminumbra::Client::UiFilterCache<Luminumbra::Client::BlurKernelKey, Weights>
        kernels;
    const Luminumbra::Client::BlurKernelKey key{.sigma = sigma};
    if (const auto* cached = kernels.find(key)) {
        programs.set(UniformId::Weights, *cached);
        return;
    }
    Weights weights{};
    float normalization = 0.0f;
    for (int i = 0; i < num_weights; i++) {
        float& weight = weights[static_cast<std::size_t>(i)];
        if (Rml::Math::Absolute(sigma) < 0.1f)
            weight = float(i == 0);
        else
            weight = Rml::Math::Exp(-float(i * i) / (2.0f * sigma * sigma)) /
                     (Rml::Math::SquareRoot(2.f * Rml::Math::RMLUI_PI) * sigma);

        normalization += (i == 0 ? 1.f : 2.0f) * weight;
    }
    for (int i = 0; i < num_weights; i++)
        weights[static_cast<std::size_t>(i)] /= normalization;

    kernels.store(key, weights);
    programs.set(UniformId::Weights, weights);
}

void RenderInterface_GL3::RenderBlur(float sigma,
                                     const RmlGfx::Target& source_destination,
                                     const RmlGfx::Target& temp,
                                     const Rml::Rectanglei window_flipped) {
    RMLUI_ASSERT(&source_destination != &temp && source_destination.width == temp.width &&
                 source_destination.height == temp.height);
    RMLUI_ASSERT(window_flipped.Valid());

    int pass_level = 0;
    SigmaToParameters(sigma, pass_level, sigma);

    const Rml::Rectanglei original_scissor = scissor_state;

    // Begin by downscaling so that the blur pass can be done at a reduced resolution for large
    // sigma.
    Rml::Rectanglei scissor = window_flipped;

    UseProgram(ProgramId::Passthrough);
    SetScissor(scissor, true);

    // Downscale by iterative half-scaling with bilinear filtering, to reduce aliasing.
    canvas.viewport(0, 0, source_destination.width / 2, source_destination.height / 2);

    // Scale UVs if we have even dimensions, such that texture fetches align perfectly between
    // texels, thereby producing a 50% blend of neighboring texels.
    const Rml::Vector2f uv_scaling = {
        (source_destination.width % 2 == 1) ? (1.f - 1.f / float(source_destination.width)) : 1.f,
        (source_destination.height % 2 == 1) ? (1.f - 1.f / float(source_destination.height))
                                             : 1.f};

    for (int i = 0; i < pass_level; i++) {
        scissor.p0 = (scissor.p0 + Rml::Vector2i(1)) / 2;
        scissor.p1 = Rml::Math::Max(scissor.p1 / 2, scissor.p0);
        const bool from_source = (i % 2 == 0);
        filter_image = (from_source ? source_destination : temp).image;
        canvas.bind((from_source ? temp : source_destination).framebuffer);
        SetScissor(scissor, true);

        DrawFullscreenQuad({}, uv_scaling);
    }

    canvas.viewport(0, 0, source_destination.width, source_destination.height);

    // Ensure texture data end up in the temp buffer. Depending on the last downscaling, we might
    // need to move it from the source_destination buffer.
    const bool transfer_to_temp_buffer = (pass_level % 2 == 0);
    if (transfer_to_temp_buffer) {
        filter_image = source_destination.image;
        canvas.bind(temp.framebuffer);
        DrawFullscreenQuad();
    }

    // Set up uniforms.
    UseProgram(ProgramId::Blur);
    SetBlurWeights(programs, sigma);
    SetTexCoordLimits(programs, scissor, {source_destination.width, source_destination.height});

    auto SetTexelOffset = [this](Rml::Vector2f blur_direction, int texture_dimension) {
        const Rml::Vector2f texel_offset = blur_direction * (1.0f / float(texture_dimension));
        programs.set(UniformId::TexelOffset, texel_offset.x, texel_offset.y);
    };

    // Blur render pass - vertical.
    filter_image = temp.image;
    canvas.bind(source_destination.framebuffer);

    SetTexelOffset({0.f, 1.f}, temp.height);
    DrawFullscreenQuad();

    // Blur render pass - horizontal.
    filter_image = source_destination.image;
    canvas.bind(temp.framebuffer);

    // Add a 1px transparent border around the blur region by first clearing with a padded scissor.
    // This helps prevent artifacts when upscaling the blur result in the later step. On Intel and
    // AMD, we have observed that during blitting with linear filtering, pixels outside the 'src'
    // region can be blended into the output. On the other hand, it looks like Nvidia clamps the
    // pixels to the source edge, which is what we really want. Regardless, we work around the issue
    // with this extra step.
    SetScissor(scissor.Extend(1), true);
    canvas.clear();
    SetScissor(scissor, true);

    SetTexelOffset({1.f, 0.f}, source_destination.width);
    DrawFullscreenQuad();

    // Blit the blurred image to the scissor region with upscaling.
    SetScissor(window_flipped, true);
    const Rml::Vector2i src_min = scissor.p0;
    const Rml::Vector2i src_max = scissor.p1;
    const Rml::Vector2i dst_min = window_flipped.p0;
    const Rml::Vector2i dst_max = window_flipped.p1;
    const RmlGfx::Rect source_rect{src_min.x, src_min.y, src_max.x, src_max.y};
    canvas.blit(temp,
                source_destination,
                source_rect,
                {dst_min.x, dst_min.y, dst_max.x, dst_max.y},
                RmlGfx::Sampling::Linear);

    // The above upscale blit might be jittery at low resolutions (large pass levels). This is
    // especially noticeable when moving an element with backdrop blur around or when trying to
    // click/hover an element within a blurred region since it may be rendered at an offset. For
    // more stable and accurate rendering we next upscale the blur image by an exact power-of-two.
    // However, this may not fill the edges completely so we need to do the above first. Note that
    // this strategy may sometimes result in visible seams. Alternatively, we could try to enlarge
    // the window to the next power-of-two size and then downsample and blur that.
    const Rml::Vector2i target_min = src_min * (1 << pass_level);
    const Rml::Vector2i target_max = src_max * (1 << pass_level);
    if (target_min != dst_min || target_max != dst_max) {
        canvas.blit(temp,
                    source_destination,
                    source_rect,
                    {target_min.x, target_min.y, target_max.x, target_max.y},
                    RmlGfx::Sampling::Linear);
    }

    // Restore render state.
    SetScissor(original_scissor);
}

void RenderInterface_GL3::ReleaseTexture(Rml::TextureHandle texture_handle) {
    canvas.release_texture(texture_handle);
}

void RenderInterface_GL3::SetTransform(const Rml::Matrix4f* new_transform) {
    transform = (new_transform ? (projection * (*new_transform)) : projection);
    program_transform_dirty.set();
}

enum class FilterType {
    Invalid = 0,
    Passthrough,
    Blur,
    DropShadow,
    ColorMatrix,
    MaskImage
};
struct CompiledFilter {
    FilterType type;

    // Passthrough
    float blend_factor;

    // Blur
    float sigma;

    // Drop shadow
    Rml::Vector2f offset;
    Rml::ColourbPremultiplied color;

    // ColorMatrix
    Rml::Matrix4f color_matrix;
};

Rml::CompiledFilterHandle RenderInterface_GL3::CompileFilter(const Rml::String& name,
                                                             const Rml::Dictionary& parameters) {
    CompiledFilter filter = {};

    if (name == "opacity") {
        filter.type = FilterType::Passthrough;
        filter.blend_factor = Rml::Get(parameters, "value", 1.0f);
    } else if (name == "blur") {
        filter.type = FilterType::Blur;
        filter.sigma = Rml::Get(parameters, "sigma", 1.0f);
    } else if (name == "drop-shadow") {
        filter.type = FilterType::DropShadow;
        filter.sigma = Rml::Get(parameters, "sigma", 0.f);
        filter.color = Rml::Get(parameters, "color", Rml::Colourb()).ToPremultiplied();
        filter.offset = Rml::Get(parameters, "offset", Rml::Vector2f(0.f));
    } else if (name == "brightness") {
        filter.type = FilterType::ColorMatrix;
        const float value = Rml::Get(parameters, "value", 1.0f);
        filter.color_matrix = Rml::Matrix4f::Diag(value, value, value, 1.f);
    } else if (name == "contrast") {
        filter.type = FilterType::ColorMatrix;
        const float value = Rml::Get(parameters, "value", 1.0f);
        const float grayness = 0.5f - 0.5f * value;
        filter.color_matrix = Rml::Matrix4f::Diag(value, value, value, 1.f);
        filter.color_matrix.SetColumn(3, Rml::Vector4f(grayness, grayness, grayness, 1.f));
    } else if (name == "invert") {
        filter.type = FilterType::ColorMatrix;
        const float value = Rml::Math::Clamp(Rml::Get(parameters, "value", 1.0f), 0.f, 1.f);
        const float inverted = 1.f - 2.f * value;
        filter.color_matrix = Rml::Matrix4f::Diag(inverted, inverted, inverted, 1.f);
        filter.color_matrix.SetColumn(3, Rml::Vector4f(value, value, value, 1.f));
    } else if (name == "grayscale") {
        filter.type = FilterType::ColorMatrix;
        const float value = Rml::Get(parameters, "value", 1.0f);
        const float rev_value = 1.f - value;
        const Rml::Vector3f gray = value * Rml::Vector3f(0.2126f, 0.7152f, 0.0722f);
        // clang-format off
		filter.color_matrix = Rml::Matrix4f::FromRows(
			{gray.x + rev_value, gray.y,             gray.z,             0.f},
			{gray.x,             gray.y + rev_value, gray.z,             0.f},
			{gray.x,             gray.y,             gray.z + rev_value, 0.f},
			{0.f,                0.f,                0.f,                1.f}
		);
        // clang-format on
    } else if (name == "sepia") {
        filter.type = FilterType::ColorMatrix;
        const float value = Rml::Get(parameters, "value", 1.0f);
        const float rev_value = 1.f - value;
        const Rml::Vector3f r_mix = value * Rml::Vector3f(0.393f, 0.769f, 0.189f);
        const Rml::Vector3f g_mix = value * Rml::Vector3f(0.349f, 0.686f, 0.168f);
        const Rml::Vector3f b_mix = value * Rml::Vector3f(0.272f, 0.534f, 0.131f);
        // clang-format off
		filter.color_matrix = Rml::Matrix4f::FromRows(
			{r_mix.x + rev_value, r_mix.y,             r_mix.z,             0.f},
			{g_mix.x,             g_mix.y + rev_value, g_mix.z,             0.f},
			{b_mix.x,             b_mix.y,             b_mix.z + rev_value, 0.f},
			{0.f,                 0.f,                 0.f,                 1.f}
		);
        // clang-format on
    } else if (name == "hue-rotate") {
        // Hue-rotation and saturation values based on:
        // https://www.w3.org/TR/filter-effects-1/#attr-valuedef-type-huerotate
        filter.type = FilterType::ColorMatrix;
        const float value = Rml::Get(parameters, "value", 1.0f);
        const float s = Rml::Math::Sin(value);
        const float c = Rml::Math::Cos(value);
        // clang-format off
		filter.color_matrix = Rml::Matrix4f::FromRows(
			{0.213f + 0.787f * c - 0.213f * s,  0.715f - 0.715f * c - 0.715f * s,  0.072f - 0.072f * c + 0.928f * s,  0.f},
			{0.213f - 0.213f * c + 0.143f * s,  0.715f + 0.285f * c + 0.140f * s,  0.072f - 0.072f * c - 0.283f * s,  0.f},
			{0.213f - 0.213f * c - 0.787f * s,  0.715f - 0.715f * c + 0.715f * s,  0.072f + 0.928f * c + 0.072f * s,  0.f},
			{0.f,                               0.f,                               0.f,                               1.f}
		);
        // clang-format on
    } else if (name == "saturate") {
        filter.type = FilterType::ColorMatrix;
        const float value = Rml::Get(parameters, "value", 1.0f);
        // clang-format off
		filter.color_matrix = Rml::Matrix4f::FromRows(
			{0.213f + 0.787f * value,  0.715f - 0.715f * value,  0.072f - 0.072f * value,  0.f},
			{0.213f - 0.213f * value,  0.715f + 0.285f * value,  0.072f - 0.072f * value,  0.f},
			{0.213f - 0.213f * value,  0.715f - 0.715f * value,  0.072f + 0.928f * value,  0.f},
			{0.f,                      0.f,                      0.f,                      1.f}
		);
        // clang-format on
    }

    if (filter.type != FilterType::Invalid)
        return reinterpret_cast<Rml::CompiledFilterHandle>(new CompiledFilter(std::move(filter)));

    Rml::Log::Message(Rml::Log::LT_WARNING, "Unsupported filter type '%s'.", name.c_str());
    return {};
}

void RenderInterface_GL3::ReleaseFilter(Rml::CompiledFilterHandle filter) {
    delete reinterpret_cast<CompiledFilter*>(filter);
}

enum class CompiledShaderType {
    Invalid = 0,
    Gradient,
    Creation
};
struct CompiledShader {
    CompiledShaderType type;

    // Gradient
    ShaderGradientFunction gradient_function;
    Rml::Vector2f p;
    Rml::Vector2f v;
    Rml::Vector<float> stop_positions;
    Rml::Vector<Rml::Colourf> stop_colors;

    // Shader
    Rml::Vector2f dimensions;
};

Rml::CompiledShaderHandle RenderInterface_GL3::CompileShader(const Rml::String& name,
                                                             const Rml::Dictionary& parameters) {
    auto ApplyColorStopList = [](CompiledShader& shader, const Rml::Dictionary& shader_parameters) {
        auto it = shader_parameters.find("color_stop_list");
        RMLUI_ASSERT(it != shader_parameters.end() &&
                     it->second.GetType() == Rml::Variant::COLORSTOPLIST);
        const Rml::ColorStopList& color_stop_list = it->second.GetReference<Rml::ColorStopList>();
        const int num_stops = Rml::Math::Min((int)color_stop_list.size(), RmlGfx::MaxGradientStops);

        const std::size_t num_stop_slots = static_cast<std::size_t>(num_stops);
        shader.stop_positions.resize(num_stop_slots);
        shader.stop_colors.resize(num_stop_slots);
        for (std::size_t i = 0; i < num_stop_slots; i++) {
            const Rml::ColorStop& stop = color_stop_list[i];
            RMLUI_ASSERT(stop.position.unit == Rml::Unit::NUMBER);
            shader.stop_positions[i] = stop.position.number;
            shader.stop_colors[i] = ConvertToColorf(stop.color);
        }
    };

    CompiledShader shader = {};

    if (name == "linear-gradient") {
        shader.type = CompiledShaderType::Gradient;
        const bool repeating = Rml::Get(parameters, "repeating", false);
        shader.gradient_function =
            (repeating ? ShaderGradientFunction::RepeatingLinear : ShaderGradientFunction::Linear);
        shader.p = Rml::Get(parameters, "p0", Rml::Vector2f(0.f));
        shader.v = Rml::Get(parameters, "p1", Rml::Vector2f(0.f)) - shader.p;
        ApplyColorStopList(shader, parameters);
    } else if (name == "radial-gradient") {
        shader.type = CompiledShaderType::Gradient;
        const bool repeating = Rml::Get(parameters, "repeating", false);
        shader.gradient_function =
            (repeating ? ShaderGradientFunction::RepeatingRadial : ShaderGradientFunction::Radial);
        shader.p = Rml::Get(parameters, "center", Rml::Vector2f(0.f));
        shader.v = Rml::Vector2f(1.f) / Rml::Get(parameters, "radius", Rml::Vector2f(1.f));
        ApplyColorStopList(shader, parameters);
    } else if (name == "conic-gradient") {
        shader.type = CompiledShaderType::Gradient;
        const bool repeating = Rml::Get(parameters, "repeating", false);
        shader.gradient_function =
            (repeating ? ShaderGradientFunction::RepeatingConic : ShaderGradientFunction::Conic);
        shader.p = Rml::Get(parameters, "center", Rml::Vector2f(0.f));
        const float angle = Rml::Get(parameters, "angle", 0.f);
        shader.v = {Rml::Math::Cos(angle), Rml::Math::Sin(angle)};
        ApplyColorStopList(shader, parameters);
    } else if (name == "shader") {
        const Rml::String value = Rml::Get(parameters, "value", Rml::String());
        if (value == "creation") {
            shader.type = CompiledShaderType::Creation;
            shader.dimensions = Rml::Get(parameters, "dimensions", Rml::Vector2f(0.f));
        }
    }

    if (shader.type != CompiledShaderType::Invalid)
        return reinterpret_cast<Rml::CompiledShaderHandle>(new CompiledShader(std::move(shader)));

    Rml::Log::Message(Rml::Log::LT_WARNING, "Unsupported shader type '%s'.", name.c_str());
    return {};
}

void RenderInterface_GL3::RenderShader(Rml::CompiledShaderHandle shader_handle,
                                       Rml::CompiledGeometryHandle geometry_handle,
                                       Rml::Vector2f translation,
                                       Rml::TextureHandle /*texture*/) {
    RMLUI_ASSERT(shader_handle && geometry_handle);
    if (render_layers.HasUnusableTopLayer()) {
        return;
    }
    const CompiledShader& shader = *reinterpret_cast<CompiledShader*>(shader_handle);
    const CompiledShaderType type = shader.type;
    const auto* geometry = canvas.geometry(geometry_handle);
    if (!geometry)
        return;

    switch (type) {
        case CompiledShaderType::Gradient: {
            RMLUI_ASSERT(shader.stop_positions.size() == shader.stop_colors.size());
            const int num_stops = (int)shader.stop_positions.size();

            UseProgram(ProgramId::Gradient);
            programs.set(UniformId::Func, static_cast<int>(shader.gradient_function));
            programs.set(UniformId::P, shader.p.x, shader.p.y);
            programs.set(UniformId::V, shader.v.x, shader.v.y);
            programs.set(UniformId::NumStops, num_stops);
            programs.set(UniformId::StopPositions, shader.stop_positions);
            if (num_stops > 0)
                programs.colors(UniformId::StopColors, num_stops, shader.stop_colors[0]);

            SubmitTransformUniform(translation);
            canvas.draw(program, *geometry);
        } break;
        case CompiledShaderType::Creation: {
            const double time = Rml::GetSystemInterface()->GetElapsedTime();

            UseProgram(ProgramId::Creation);
            programs.set(UniformId::Value, (float)time);
            programs.set(UniformId::Dimensions, shader.dimensions.x, shader.dimensions.y);

            SubmitTransformUniform(translation);
            canvas.draw(program, *geometry);
        } break;
        case CompiledShaderType::Invalid: {
            Rml::Log::Message(Rml::Log::LT_WARNING, "Unhandled render shader %d.", (int)type);
        } break;
    }
}

void RenderInterface_GL3::ReleaseShader(Rml::CompiledShaderHandle shader_handle) {
    delete reinterpret_cast<CompiledShader*>(shader_handle);
}

bool RenderInterface_GL3::BlitLayerToPostprocessPrimary(Rml::LayerHandle layer_handle) {
    if (!render_layers.IsLayerUsable(layer_handle) || !render_layers.HasPostprocessTargets(1)) {
        return false;
    }
    const RmlGfx::Target& source = render_layers.GetLayer(layer_handle);
    const RmlGfx::Target& destination = render_layers.GetPostprocessPrimary();
    return canvas.resolve(source, destination);
}

bool RenderInterface_GL3::RenderFilters(Rml::Span<const Rml::CompiledFilterHandle> filter_handles) {
    const Luminumbra::Client::Attribution::PhaseScope phase_scope(
        Luminumbra::Client::Attribution::Phase::UiFilters);
    for (const Rml::CompiledFilterHandle filter_handle : filter_handles) {
        const CompiledFilter& filter = *reinterpret_cast<const CompiledFilter*>(filter_handle);
        const FilterType type = filter.type;

        switch (type) {
            case FilterType::Passthrough: {
                if (!render_layers.HasPostprocessTargets(2)) {
                    return false;
                }
                UseProgram(ProgramId::Passthrough);
                canvas.opacity(filter.blend_factor);

                const RmlGfx::Target& source = render_layers.GetPostprocessPrimary();
                const RmlGfx::Target& destination = render_layers.GetPostprocessSecondary();
                filter_image = source.image;
                canvas.bind(destination.framebuffer);

                DrawFullscreenQuad();

                render_layers.SwapPostprocessPrimarySecondary();
                canvas.premultiplied();
            } break;
            case FilterType::Blur: {
                if (!render_layers.HasPostprocessTargets(2)) {
                    return false;
                }
                canvas.blend(false);

                const RmlGfx::Target& source_destination = render_layers.GetPostprocessPrimary();
                const RmlGfx::Target& temp = render_layers.GetPostprocessSecondary();

                const Rml::Rectanglei window_flipped =
                    VerticallyFlipped(scissor_state, viewport_height);
                RenderBlur(filter.sigma, source_destination, temp, window_flipped);

                canvas.blend(true);
            } break;
            case FilterType::DropShadow: {
                if (!render_layers.HasPostprocessTargets(filter.sigma >= 0.5f ? 3 : 2)) {
                    return false;
                }
                UseProgram(ProgramId::DropShadow);
                canvas.blend(false);

                Rml::Colourf color = ConvertToColorf(filter.color);
                programs.colors(UniformId::Color, 1, &color[0]);

                const RmlGfx::Target& primary = render_layers.GetPostprocessPrimary();
                const RmlGfx::Target& secondary = render_layers.GetPostprocessSecondary();
                filter_image = primary.image;
                canvas.bind(secondary.framebuffer);

                const Rml::Rectanglei window_flipped =
                    VerticallyFlipped(scissor_state, viewport_height);
                SetTexCoordLimits(programs, window_flipped, {primary.width, primary.height});

                const Rml::Vector2f uv_offset =
                    filter.offset / Rml::Vector2f(-(float)viewport_width, (float)viewport_height);
                DrawFullscreenQuad(uv_offset);

                if (filter.sigma >= 0.5f) {
                    const RmlGfx::Target& tertiary = render_layers.GetPostprocessTertiary();
                    RenderBlur(filter.sigma, secondary, tertiary, window_flipped);
                }

                UseProgram(ProgramId::Passthrough);
                filter_image = primary.image;
                canvas.blend(true);
                DrawFullscreenQuad();

                render_layers.SwapPostprocessPrimarySecondary();
            } break;
            case FilterType::ColorMatrix: {
                if (!render_layers.HasPostprocessTargets(2)) {
                    return false;
                }
                UseProgram(ProgramId::ColorMatrix);
                canvas.blend(false);

                constexpr bool transpose =
                    std::is_same<decltype(filter.color_matrix), Rml::RowMajorMatrix4f>::value;
                programs.matrix(UniformId::ColorMatrix, filter.color_matrix.data(), transpose);

                const RmlGfx::Target& source = render_layers.GetPostprocessPrimary();
                const RmlGfx::Target& destination = render_layers.GetPostprocessSecondary();
                filter_image = source.image;
                canvas.bind(destination.framebuffer);

                DrawFullscreenQuad();

                render_layers.SwapPostprocessPrimarySecondary();
                canvas.blend(true);
            } break;
            case FilterType::MaskImage: {
                if (!render_layers.HasPostprocessTargets(2) || !render_layers.HasBlendMask()) {
                    return false;
                }
                UseProgram(ProgramId::BlendMask);
                canvas.blend(false);

                const RmlGfx::Target& source = render_layers.GetPostprocessPrimary();
                const RmlGfx::Target& blend_mask = render_layers.GetBlendMask();
                const RmlGfx::Target& destination = render_layers.GetPostprocessSecondary();

                filter_image = source.image;
                filter_mask = blend_mask.image;
                canvas.bind(destination.framebuffer);

                DrawFullscreenQuad();

                render_layers.SwapPostprocessPrimarySecondary();
                canvas.blend(true);
            } break;
            case FilterType::Invalid: {
                Rml::Log::Message(Rml::Log::LT_WARNING, "Unhandled render filter %d.", (int)type);
            } break;
        }
    }

    return true;
}

Rml::LayerHandle RenderInterface_GL3::PushLayer() {
    const Rml::LayerHandle layer_handle = render_layers.PushLayer();

    canvas.bind(render_layers.GetLayerFramebuffer(layer_handle));
    if (render_layers.IsLayerUsable(layer_handle)) {
        canvas.clear();
    }

    return layer_handle;
}

void RenderInterface_GL3::CompositeLayers(Rml::LayerHandle source_handle,
                                          Rml::LayerHandle destination_handle,
                                          Rml::BlendMode blend_mode,
                                          Rml::Span<const Rml::CompiledFilterHandle> filters) {
    using Rml::BlendMode;

    // Blit source layer to postprocessing buffer. Do this regardless of whether we actually have
    // any filters to be applied, because we need to resolve the multi-sampled framebuffer in any
    // case.
    // @performance If we have BlendMode::Replace and no filters or mask then we can just blit
    // directly to the destination.
    if (!render_layers.IsLayerUsable(source_handle) ||
        !render_layers.IsLayerUsable(destination_handle) ||
        !BlitLayerToPostprocessPrimary(source_handle) || !RenderFilters(filters)) {
        canvas.bind(render_layers.GetLayerFramebuffer(render_layers.GetTopLayerHandle()));
        return;
    }

    // Render to the destination layer.
    canvas.bind(render_layers.GetLayerFramebuffer(destination_handle));
    filter_image = render_layers.GetPostprocessPrimary().image;

    UseProgram(ProgramId::Passthrough);

    if (blend_mode == BlendMode::Replace)
        canvas.blend(false);

    DrawFullscreenQuad();

    if (blend_mode == BlendMode::Replace)
        canvas.blend(true);

    if (destination_handle != render_layers.GetTopLayerHandle()) {
        canvas.bind(render_layers.GetLayerFramebuffer(render_layers.GetTopLayerHandle()));
    }
}

void RenderInterface_GL3::PopLayer() {
    render_layers.PopLayer();
    canvas.bind(render_layers.GetLayerFramebuffer(render_layers.GetTopLayerHandle()));
}

Rml::TextureHandle RenderInterface_GL3::SaveLayerAsTexture() {
    RMLUI_ASSERT(scissor_state.Valid());
    const Rml::Rectanglei bounds = scissor_state;

    if (!render_layers.IsLayerUsable(render_layers.GetTopLayerHandle()) ||
        !render_layers.HasPostprocessTargets(2)) {
        canvas.bind(render_layers.GetLayerFramebuffer(render_layers.GetTopLayerHandle()));
        return {};
    }

    const auto render_texture = canvas.create_texture({}, bounds.Width(), bounds.Height());
    if (render_texture == 0) {
        Rml::Log::Message(Rml::Log::LT_ERROR, "Failed to create render texture.");
        canvas.bind(render_layers.GetLayerFramebuffer(render_layers.GetTopLayerHandle()));
        return {};
    }

    if (!BlitLayerToPostprocessPrimary(render_layers.GetTopLayerHandle())) {
        canvas.release_texture(render_texture);
        canvas.bind(render_layers.GetLayerFramebuffer(render_layers.GetTopLayerHandle()));
        return {};
    }

    EnableScissorRegion(false);

    const RmlGfx::Target& source = render_layers.GetPostprocessPrimary();
    const RmlGfx::Target& destination = render_layers.GetPostprocessSecondary();
    // Flip vertically into a separate target before copying to the retained texture.
    canvas.blit(source,
                destination,
                {bounds.Left(),
                 source.height - bounds.Bottom(),
                 bounds.Right(),
                 source.height - bounds.Top()},
                {0, bounds.Height(), bounds.Width(), 0},
                RmlGfx::Sampling::Nearest);
    canvas.copy_to_texture(
        destination, canvas.texture(render_texture), bounds.Width(), bounds.Height());

    SetScissor(bounds);
    canvas.bind(render_layers.GetLayerFramebuffer(render_layers.GetTopLayerHandle()));

    return render_texture;
}

Rml::CompiledFilterHandle RenderInterface_GL3::SaveLayerAsMaskImage() {
    if (!render_layers.IsLayerUsable(render_layers.GetTopLayerHandle()) ||
        !render_layers.HasPostprocessTargets(1) || !render_layers.HasBlendMask() ||
        !BlitLayerToPostprocessPrimary(render_layers.GetTopLayerHandle())) {
        canvas.bind(render_layers.GetLayerFramebuffer(render_layers.GetTopLayerHandle()));
        return {};
    }

    const RmlGfx::Target& source = render_layers.GetPostprocessPrimary();
    const RmlGfx::Target& destination = render_layers.GetBlendMask();

    canvas.bind(destination.framebuffer);
    filter_image = source.image;
    UseProgram(ProgramId::Passthrough);
    canvas.blend(false);

    DrawFullscreenQuad();

    canvas.blend(true);
    canvas.bind(render_layers.GetLayerFramebuffer(render_layers.GetTopLayerHandle()));

    CompiledFilter filter = {};
    filter.type = FilterType::MaskImage;
    return reinterpret_cast<Rml::CompiledFilterHandle>(new CompiledFilter(std::move(filter)));
}

void RenderInterface_GL3::UseProgram(ProgramId program_id) {
    RMLUI_ASSERT(programs);
    if (active_program != program_id) {
        program = programs.select(program_id);
        active_program = program_id;
    }
}

void RenderInterface_GL3::SubmitTransformUniform(Rml::Vector2f translation) {
    static_assert((size_t)ProgramId::Count < MaxNumPrograms,
                  "Maximum number of programs exceeded.");
    const size_t program_index = (size_t)active_program;

    if (program_transform_dirty.test(program_index)) {
        programs.matrix(UniformId::Transform, transform.data());
        program_transform_dirty.set(program_index, false);
    }

    programs.set(UniformId::Translate, translation.x, translation.y);
}

RenderInterface_GL3::RenderLayerStack::RenderLayerStack(RmlGfx::Canvas& backend)
    : canvas(backend) {
    fb_postprocess.resize(4);
}

RenderInterface_GL3::RenderLayerStack::~RenderLayerStack() {
    DestroyFramebuffers();
}

Rml::LayerHandle RenderInterface_GL3::RenderLayerStack::PushLayer() {
    RMLUI_ASSERT(layers_size <= (int)fb_layers.size());

    if (layers_size == (int)fb_layers.size()) {
        fb_layers.push_back(RmlGfx::Target{});
        layer_framebuffers.emplace_back();
    }

    RmlGfx::Target& fb = fb_layers[static_cast<std::size_t>(layers_size)];
    if (!fb.IsValid()) {
        if (canvas.create_target(
                fb, width, height, RMLUI_NUM_MSAA_SAMPLES, true, shared_depth_stencil)) {
            // Cache the first valid layer's attachment, including when earlier slots failed.
            shared_depth_stencil = fb.depth_stencil_buffer;
        }
    }

    // Cache the nearest lower usable target so binding a failed layer stays constant time.
    layer_framebuffers[static_cast<std::size_t>(layers_size)] =
        fb.IsValid()
            ? fb.framebuffer
            : (layers_size > 0 ? layer_framebuffers[static_cast<std::size_t>(layers_size - 1)]
                               : Luminumbra::Rendering::Rhi::TargetHandle{});

    layers_size += 1;
    return GetTopLayerHandle();
}

void RenderInterface_GL3::RenderLayerStack::PopLayer() {
    RMLUI_ASSERT(layers_size > 0);
    layers_size -= 1;
}

const RmlGfx::Target&
RenderInterface_GL3::RenderLayerStack::GetLayer(Rml::LayerHandle layer) const {
    RMLUI_ASSERT((size_t)layer < (size_t)layers_size);
    return fb_layers[layer];
}

const RmlGfx::Target& RenderInterface_GL3::RenderLayerStack::GetTopLayer() const {
    return GetLayer(GetTopLayerHandle());
}

Rml::LayerHandle RenderInterface_GL3::RenderLayerStack::GetTopLayerHandle() const {
    RMLUI_ASSERT(layers_size > 0);
    return static_cast<Rml::LayerHandle>(layers_size - 1);
}

bool RenderInterface_GL3::RenderLayerStack::IsLayerUsable(Rml::LayerHandle layer) const {
    return GetLayer(layer).IsValid();
}

bool RenderInterface_GL3::RenderLayerStack::HasUnusableTopLayer() const {
    return layers_size > 0 && !fb_layers[static_cast<std::size_t>(layers_size - 1)].IsValid();
}

Luminumbra::Rendering::Rhi::TargetHandle
RenderInterface_GL3::RenderLayerStack::GetLayerFramebuffer(Rml::LayerHandle layer) const {
    RMLUI_ASSERT((size_t)layer < (size_t)layers_size);
    return layer_framebuffers[layer];
}

bool RenderInterface_GL3::RenderLayerStack::HasPostprocessTargets(int count) {
    RMLUI_ASSERT(count >= 1 && count <= 3);
    // At most the three color targets; the blend mask is allocated separately.
    for (int index = 0; index < count; ++index) {
        if (!EnsureFramebufferPostprocess(index).IsValid()) {
            return false;
        }
    }
    return true;
}

bool RenderInterface_GL3::RenderLayerStack::HasBlendMask() {
    return EnsureFramebufferPostprocess(3).IsValid();
}

void RenderInterface_GL3::RenderLayerStack::SwapPostprocessPrimarySecondary() {
    std::swap(fb_postprocess[0], fb_postprocess[1]);
}

void RenderInterface_GL3::RenderLayerStack::BeginFrame(int new_width, int new_height) {
    RMLUI_ASSERT(layers_size == 0);

    if (new_width != width || new_height != height) {
        width = new_width;
        height = new_height;

        DestroyFramebuffers();
    }

    PushLayer();
}

void RenderInterface_GL3::RenderLayerStack::EndFrame() {
    RMLUI_ASSERT(layers_size == 1);
    PopLayer();
}

void RenderInterface_GL3::RenderLayerStack::DestroyFramebuffers() {
    RMLUI_ASSERTMSG(
        layers_size == 0,
        "Do not call this during frame rendering, that is, between BeginFrame() and EndFrame().");

    for (RmlGfx::Target& fb : fb_layers)
        canvas.destroy_target(fb);

    fb_layers.clear();
    layer_framebuffers.clear();
    shared_depth_stencil = {};

    for (RmlGfx::Target& fb : fb_postprocess)
        canvas.destroy_target(fb);
}

const RmlGfx::Target&
RenderInterface_GL3::RenderLayerStack::EnsureFramebufferPostprocess(int index) {
    RMLUI_ASSERT(index < (int)fb_postprocess.size())
    RmlGfx::Target& fb = fb_postprocess[static_cast<std::size_t>(index)];
    if (!fb.IsValid() && !canvas.create_target(fb, width, height, 0, false)) {
        return fb;
    }
    return fb;
}

const Rml::Matrix4f& RenderInterface_GL3::GetTransform() const {
    return transform;
}

void RenderInterface_GL3::ResetProgram() {
    UseProgram(ProgramId::None);
}
