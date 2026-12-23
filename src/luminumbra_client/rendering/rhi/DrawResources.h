#pragma once
#include "GraphicsDevice.h"
#include <cstdint>
#include <optional>

namespace Luminumbra::Rendering {
struct RenderContext;
class GBufferDiagnosticAttachment;
struct TextureDesc;
struct FrameBufferObject;
struct SSAOData;

namespace Rhi {
// Transitional bridge for preview and direct pass hosts. Production builders
// capture the shared scene, depth and geometry before timed submission.
struct DrawInputs {
    FullscreenInputs shared;
    TextureHandle position, normal, albedo, material, motion, authored;
    TextureHandle shadows, tint, occlusion, terrain, material_lut, field;
    TextureHandle sky, transmittance;
    TargetHandle depth_source;
};
DrawInputs draw_inputs(const RenderContext& ctx, RenderResourceRegistry& registry);
// Publish the old inventory and replay records for consumers that have
// not migrated. Submission always uses the checked handles above.
void publish_scene(const RenderResourceRegistry&, FrameBufferObject&);
void publish_occlusion(const RenderResourceRegistry&, SSAOData&);
void publish_texture(const RenderResourceRegistry&, TextureHandle, u32&);

struct PositionMesh {
    GeometryHandle geometry;
    BufferHandle vertices;
};
PositionMesh create_dome(RenderResourceRegistry&, std::span<const float, 108> positions);
void destroy_dome(RenderResourceRegistry&, PositionMesh&);

TargetHandle presentation_target(RenderResourceRegistry&, u32 framebuffer);
TargetHandle create_dynamic_target(RenderResourceRegistry&, const char* label);
void destroy_dynamic_target(RenderResourceRegistry&, TargetHandle&);
void detach_color(const RenderResourceRegistry&, TargetHandle);
TextureHandle create_scratch(RenderResourceRegistry&, const char* key, const TextureDesc&);
bool depth_test_enabled();
bool culling_enabled();
void attach_forward(std::optional<GBufferDiagnosticAttachment>&,
                    const RenderResourceRegistry&,
                    TargetHandle,
                    Extent);

TransparencyMasks prepare_transparency_masks(RenderResourceRegistry&, Extent, bool frozen);

enum class ColorFormat {
    R8Unorm,
    R16,
    RG16,
    RGB16,
    RGBA16
};
enum class ColorUse {
    Attachment,
    Sampled,
    History
};
enum class Sampling {
    Linear,
    Nearest,
    LinearClamp,
    NearestRepeat
};
TextureHandle create_color(RenderResourceRegistry&,
                           const char* key,
                           Extent,
                           ColorFormat,
                           Sampling,
                           const char* label,
                           ColorUse use = ColorUse::Attachment,
                           u32 depth = 0);
TargetHandle create_color_target(RenderResourceRegistry&,
                                 const char* key,
                                 const char* color,
                                 const char* label,
                                 const char* depth = nullptr);
DepthHandle create_depth(RenderResourceRegistry&, const char* key, Extent, const char* label);
TextureHandle create_attachment(RenderResourceRegistry&, Extent);
void destroy_attachment(RenderResourceRegistry&, TextureHandle&);
bool upload_half_color(const RenderResourceRegistry&,
                       std::string_view,
                       TextureHandle,
                       std::span<const std::uint16_t>);
bool upload_color(const RenderResourceRegistry&,
                  std::string_view,
                  TextureHandle,
                  std::span<const float> data);
} // namespace Rhi
} // namespace Luminumbra::Rendering
