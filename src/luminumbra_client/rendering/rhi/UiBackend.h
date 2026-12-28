#pragma once

#include "../RenderResourceHandles.h"

#include <cstddef>
#include <span>
#include <string>
#include <string_view>

namespace Luminumbra::Rendering::Rhi {

// The objects and parameters of the UI on a backend other than OpenGL. The canvas and
// its programs tell it about each one they make, under the same handles. Draws, clears
// and copies go through the command encoder.
class UiBackend {
public:
    // Every vertex is a position in two floats, a color in four bytes, then two floats
    // for UV: locations 0, 1 and 2.
    static constexpr std::size_t vertex_bytes = 20;

    virtual bool add_ui_program(ProgramHandle program,
                                std::string_view vertex,
                                std::string_view fragment,
                                std::string& error) = 0;
    // Array elements follow each other without gaps, and matrices come by column.
    virtual void set_ui_parameter(ProgramHandle program,
                                  std::string_view name,
                                  std::span<const float> values) = 0;
    virtual void set_ui_parameter(ProgramHandle program, std::string_view name, int value) = 0;

    virtual bool create_ui_mesh(GeometryHandle mesh,
                                std::span<const std::byte> vertices,
                                std::span<const int> indices) = 0;
    // RGBA in bytes, smooth and repeating. Without pixels the image starts empty.
    virtual bool create_ui_texture(TextureHandle texture,
                                   std::span<const unsigned char> pixels,
                                   int width,
                                   int height) = 0;
    struct Layer {
        TargetHandle target;
        TextureHandle image; // Outside it, reads give transparent black.
        DepthHandle stencil; // Empty without one. Layers may share it.
        int width = 0, height = 0;
        int samples = 0; // Zero for an image that can be sampled.
    };
    virtual bool create_ui_layer(const Layer& layer) = 0;

    virtual void release_ui(GeometryHandle mesh) = 0;
    virtual void release_ui(TextureHandle texture) = 0;
    virtual void release_ui(DepthHandle stencil) = 0;
    virtual void release_ui(TargetHandle target) = 0;

protected:
    ~UiBackend() = default;
};

} // namespace Luminumbra::Rendering::Rhi
