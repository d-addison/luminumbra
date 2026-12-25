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

#pragma once

#include "../RenderResourceHandles.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace Luminumbra::Rendering::Rhi::Ui {

// Size of the shader parameter arrays. Verified against the embedded stages.
inline constexpr int MaxGradientStops = 16;
inline constexpr int BlurWeights = 4;

enum class ProgramId {
    None,
    Color,
    Texture,
    Gradient,
    Creation,
    Passthrough,
    ColorMatrix,
    BlendMask,
    Blur,
    DropShadow,
    Count,
};
enum class UniformId {
    Translate,
    Transform,
    Tex,
    Color,
    ColorMatrix,
    TexelOffset,
    TexCoordMin,
    TexCoordMax,
    TexMask,
    Weights,
    Func,
    P,
    V,
    StopColors,
    StopPositions,
    NumStops,
    Value,
    Dimensions,
    Count,
};

// Shared embedded stages are compiled once. Locations and native shader
// objects stay private to the adapter, including for the mask sampler.
class Programs {
public:
    Programs();
    ~Programs();
    explicit operator bool() const;
    ProgramHandle select(ProgramId);
    void set(UniformId, int) const;
    void set(UniformId, float) const;
    void set(UniformId, float x, float y) const;
    void set(UniformId, std::span<const float>) const;
    void colors(UniformId, int count, const float* rgba) const;
    void matrix(UniformId, const float* values, bool transpose = false) const;

private:
    struct Data;
    std::unique_ptr<Data> data;
};

struct Target {
    int width = 0, height = 0;
    TargetHandle framebuffer;
    TextureHandle image;
    DepthHandle depth_stencil_buffer;
    bool IsValid() const {
        return static_cast<bool>(framebuffer);
    }
};

// Rectangles are in lower-left framebuffer coordinates, including the
// upscaling passes. The UI interface converts top-left scissor bounds once.
struct Rect {
    int left, bottom, right, top;
};

enum class Clip {
    Set,
    SetInverse,
    Intersect
};
enum class Sampling {
    Nearest,
    Linear
};

struct Geometry {
    GeometryHandle handle;
    BufferHandle vertices, indices;
    int count;
};

// RmlUi retains geometry and textures across frames. Callback tokens are
// opaque and never identify a native object. A canvas owns one registry,
// including its shared stencil and the frame's postprocessing attachments.
class Canvas {
public:
    Canvas();
    ~Canvas();
    using Token = std::uintptr_t;
    Token compile(std::span<const std::byte> vertices, std::span<const int> indices);
    void release_geometry(Token);
    const Geometry* geometry(Token) const;
    Token create_texture(std::span<const unsigned char> pixels, int width, int height);
    // Replaces the pixels of a texture made here, keeping its token, when the size is the one it
    // was made at. False for any other size or token, and without OpenGL (the old pixels stay).
    bool update_texture(Token, std::span<const unsigned char> pixels, int width, int height);
    TextureHandle texture(Token) const;
    void release_texture(Token);
    void draw(ProgramHandle,
              const Geometry&,
              TextureHandle image = {},
              TextureHandle mask = {},
              bool keep_image = false) const;

    void begin(int width, int height);
    void end();
    void viewport(int x, int y, int width, int height);
    void clear(bool opaque = false);
    void scissor(bool enabled);
    void scissor(int x, int y, int width, int height);
    void clip(bool enabled);
    void begin_clip(Clip);
    void end_clip();
    void blend(bool enabled);
    void opacity(float factor);
    void premultiplied();

    bool create_target(
        Target&, int width, int height, int samples, bool stencil, DepthHandle shared = {});
    void destroy_target(Target&);
    void bind(TargetHandle);
    void window();
    bool resolve(const Target& source, const Target& destination);
    bool blit(const Target& source, const Target& destination, Rect from, Rect to, Sampling);
    void copy_to_texture(const Target& source, TextureHandle texture, int width, int height);

private:
    struct Storage;
    std::unique_ptr<Storage> storage;
};
} // namespace Luminumbra::Rendering::Rhi::Ui
