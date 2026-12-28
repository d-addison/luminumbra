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

#ifndef RMLUI_BACKENDS_RENDERER_GL3_H
#define RMLUI_BACKENDS_RENDERER_GL3_H

#include "UiFilterCache.h"
#include "rendering/rhi/Ui.h"
// RmlUi's robin_hood.h compares SIZE_MAX, which MinGW's libstdc++ does not
// provide through the RmlUi headers alone.
#include <cstdint>

#include <RmlUi/Core/RenderInterface.h>
#include <RmlUi/Core/Types.h>
#include <bitset>

namespace RmlGfx = Luminumbra::Rendering::Rhi::Ui;
class RenderInterface_GL3 : public Rml::RenderInterface {
public:
    RenderInterface_GL3();
    ~RenderInterface_GL3();

    // Returns true if the renderer was successfully constructed.
    explicit operator bool() const {
        return static_cast<bool>(programs);
    }

    // The viewport should be updated whenever the window size changes.
    void SetViewport(int viewport_width,
                     int viewport_height,
                     int viewport_offset_x = 0,
                     int viewport_offset_y = 0);

    // Sets up the state for taking rendering commands from RmlUi.
    void BeginFrame();
    // Draws the result to the backbuffer and restores inherited state.
    void EndFrame();

    // Optional, can be used to clear the active framebuffer.
    void Clear();

    // -- Inherited from Rml::RenderInterface --

    Rml::CompiledGeometryHandle CompileGeometry(Rml::Span<const Rml::Vertex> vertices,
                                                Rml::Span<const int> indices) override;
    void RenderGeometry(Rml::CompiledGeometryHandle handle,
                        Rml::Vector2f translation,
                        Rml::TextureHandle texture) override;
    void ReleaseGeometry(Rml::CompiledGeometryHandle handle) override;

    Rml::TextureHandle LoadTexture(Rml::Vector2i& texture_dimensions,
                                   const Rml::String& source) override;
    Rml::TextureHandle GenerateTexture(Rml::Span<const Rml::byte> source_data,
                                       Rml::Vector2i source_dimensions) override;
    void ReleaseTexture(Rml::TextureHandle texture_handle) override;
    // Replaces the pixels of a texture made by GenerateTexture, at the size it was made at.
    bool UpdateTexture(Rml::TextureHandle texture_handle,
                       Rml::Span<const Rml::byte> source_data,
                       Rml::Vector2i source_dimensions);

    void EnableScissorRegion(bool enable) override;
    void SetScissorRegion(Rml::Rectanglei region) override;

    void EnableClipMask(bool enable) override;
    void RenderToClipMask(Rml::ClipMaskOperation mask_operation,
                          Rml::CompiledGeometryHandle geometry,
                          Rml::Vector2f translation) override;

    void SetTransform(const Rml::Matrix4f* transform) override;

    Rml::LayerHandle PushLayer() override;
    void CompositeLayers(Rml::LayerHandle source,
                         Rml::LayerHandle destination,
                         Rml::BlendMode blend_mode,
                         Rml::Span<const Rml::CompiledFilterHandle> filters) override;
    void PopLayer() override;

    Rml::TextureHandle SaveLayerAsTexture() override;

    Rml::CompiledFilterHandle SaveLayerAsMaskImage() override;

    Rml::CompiledFilterHandle CompileFilter(const Rml::String& name,
                                            const Rml::Dictionary& parameters) override;
    void ReleaseFilter(Rml::CompiledFilterHandle filter) override;

    Rml::CompiledShaderHandle CompileShader(const Rml::String& name,
                                            const Rml::Dictionary& parameters) override;
    void RenderShader(Rml::CompiledShaderHandle shader_handle,
                      Rml::CompiledGeometryHandle geometry_handle,
                      Rml::Vector2f translation,
                      Rml::TextureHandle texture) override;
    void ReleaseShader(Rml::CompiledShaderHandle effect_handle) override;

    // Can be passed to RenderGeometry to enable texture rendering without changing the bound
    // texture.
    static constexpr Rml::TextureHandle TextureEnableWithoutBinding = Rml::TextureHandle(-1);
    // Can be passed to RenderGeometry to leave the bound texture and used program unchanged.
    static constexpr Rml::TextureHandle TexturePostprocess = Rml::TextureHandle(-2);

    // -- Utility functions for clients --

    const Rml::Matrix4f& GetTransform() const;
    void ResetProgram();

private:
    using ProgramId = RmlGfx::ProgramId;
    void UseProgram(ProgramId program_id);
    void SubmitTransformUniform(Rml::Vector2f translation);

    bool BlitLayerToPostprocessPrimary(Rml::LayerHandle layer_handle);
    bool RenderFilters(Rml::Span<const Rml::CompiledFilterHandle> filter_handles);

    void SetScissor(Rml::Rectanglei region, bool vertically_flip = false);

    void DrawFullscreenQuad();
    void DrawFullscreenQuad(Rml::Vector2f uv_offset, Rml::Vector2f uv_scaling = Rml::Vector2f(1.f));

    void RenderBlur(float sigma,
                    const RmlGfx::Target& source_destination,
                    const RmlGfx::Target& temp,
                    Rml::Rectanglei window_flipped);

    static constexpr size_t MaxNumPrograms = 32;
    std::bitset<MaxNumPrograms> program_transform_dirty;

    Rml::Matrix4f transform;
    Rml::Matrix4f projection;

    ProgramId active_program = {};
    Rml::Rectanglei scissor_state;

    int viewport_width = 0;
    int viewport_height = 0;
    int viewport_offset_x = 0;
    int viewport_offset_y = 0;

    Rml::CompiledGeometryHandle fullscreen_quad_geometry = {};
    Luminumbra::Client::UiFilterCache<Luminumbra::Client::FilterQuadKey,
                                      Rml::CompiledGeometryHandle>
        filter_quad_cache;

    RmlGfx::Programs programs;
    RmlGfx::Canvas canvas;
    Luminumbra::Rendering::Rhi::ProgramHandle program;
    Luminumbra::Rendering::Rhi::TextureHandle filter_image, filter_mask;

    /*
        Manages render targets, including the layer stack and postprocessing framebuffers.

        Layers can be pushed and popped, creating new framebuffers as needed. Typically, geometry is
       rendered to the top layer. The layer framebuffers may have MSAA enabled.

        Postprocessing framebuffers are separate from the layers, and are commonly used to apply
       texture-wide effects such as filters. They are used both as input and output during
       rendering, and do not use MSAA.
    */
    class RenderLayerStack {
    public:
        explicit RenderLayerStack(RmlGfx::Canvas& backend);
        ~RenderLayerStack();

        // Push a new layer. All references to previously retrieved layers are invalidated.
        Rml::LayerHandle PushLayer();

        // Pop the top layer. All references to previously retrieved layers are invalidated.
        void PopLayer();

        const RmlGfx::Target& GetLayer(Rml::LayerHandle layer) const;
        const RmlGfx::Target& GetTopLayer() const;
        Rml::LayerHandle GetTopLayerHandle() const;
        bool IsLayerUsable(Rml::LayerHandle layer) const;
        bool HasUnusableTopLayer() const;
        Luminumbra::Rendering::Rhi::TargetHandle GetLayerFramebuffer(Rml::LayerHandle layer) const;
        bool HasPostprocessTargets(int count);
        bool HasBlendMask();

        const RmlGfx::Target& GetPostprocessPrimary() {
            return EnsureFramebufferPostprocess(0);
        }
        const RmlGfx::Target& GetPostprocessSecondary() {
            return EnsureFramebufferPostprocess(1);
        }
        const RmlGfx::Target& GetPostprocessTertiary() {
            return EnsureFramebufferPostprocess(2);
        }
        const RmlGfx::Target& GetBlendMask() {
            return EnsureFramebufferPostprocess(3);
        }

        void SwapPostprocessPrimarySecondary();

        void BeginFrame(int new_width, int new_height);
        void EndFrame();

    private:
        void DestroyFramebuffers();
        const RmlGfx::Target& EnsureFramebufferPostprocess(int index);

        int width = 0, height = 0;

        // The number of active layers is manually tracked since we re-use the framebuffers stored
        // in the fb_layers stack.
        int layers_size = 0;

        Rml::Vector<RmlGfx::Target> fb_layers;
        RmlGfx::Canvas& canvas;
        Rml::Vector<Luminumbra::Rendering::Rhi::TargetHandle> layer_framebuffers;
        Luminumbra::Rendering::Rhi::DepthHandle shared_depth_stencil;
        Rml::Vector<RmlGfx::Target> fb_postprocess;
    };

    RenderLayerStack render_layers{canvas};
};

#endif
