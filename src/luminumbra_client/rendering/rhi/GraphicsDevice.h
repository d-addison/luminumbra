#pragma once

#include "../RenderResourceHandles.h"
#include "RhiBackend.h"

#include <span>
#include <string_view>
#include <variant>

namespace Luminumbra::Rendering {
class Shader;
class RenderResourceRegistry;

namespace Rhi {

struct Capabilities {
    Backend backend;
    u32 fragment_texture_slots;
    bool sampled_volume;
};

// Slots are dense, in the order declared by the pipeline layout.
struct SampledTexture {
    std::string_view name;
    TextureHandle texture;
    ViewDimension dimension = ViewDimension::Image2D;
    bool allow_unbound = false;
};

struct Parameter {
    std::string_view name;
    std::variant<int, float, Vec2, Vec3, Mat4> value;
};

enum class Blend {
    Additive,
    SourceAlpha
};
enum class BindingExit {
    Keep,
    Unbind
};

// The current shader owner keeps reload and first-use tracking. All inputs are
// borrowed for one synchronous recording call, including the shared quad.
struct FullscreenDraw {
    const Shader& shader;
    const RenderResourceRegistry& resources;
    TargetHandle target;
    u32 width;
    u32 height;
    GeometryHandle quad;
    Blend blend;
    BindingExit binding_exit;
    std::span<const SampledTexture> textures;
    std::span<const Parameter> parameters;
};

class CommandEncoder {
public:
    virtual ~CommandEncoder() = default;
    // A rejected draw must leave the current command stream and state untouched.
    [[nodiscard]] virtual bool draw_fullscreen(const FullscreenDraw& draw) = 0;
};

class Device {
public:
    virtual ~Device() = default;
    [[nodiscard]] virtual Capabilities capabilities() const = 0;
    virtual CommandEncoder& graphics() = 0;
};

// The render thread owns the current context. No selection or device creation
// happens here. The headless Diligent probe remains a separate test target.
Device& current_device();

} // namespace Rhi
} // namespace Luminumbra::Rendering
