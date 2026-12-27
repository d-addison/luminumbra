#pragma once

#include "luminumbra/core/Types.h"

namespace Luminumbra::Rendering::Rhi {

class ResourceTable;

// A nonempty handle still needs validation against the submitting registry.
// Only the backend table can mint one. No native object, pointer or descriptor
// index is encoded in it.
enum class ResourceKind : u8 {
    Texture,
    Target,
    DepthAttachment,
    Geometry,
    Program,
    Buffer,
    Timestamp
};

template<ResourceKind Kind>
class Handle {
public:
    constexpr Handle() = default;
    constexpr explicit operator bool() const {
        return m_device != 0;
    }
    constexpr bool operator==(const Handle&) const = default;

private:
    friend class ResourceTable;
    constexpr Handle(u64 device, u32 slot, u32 generation)
        : m_device(device)
        , m_slot(slot)
        , m_generation(generation) {}
    u64 m_device = 0;
    u32 m_slot = 0;
    u32 m_generation = 0;
};

using TextureHandle = Handle<ResourceKind::Texture>;

struct CloudShadowField {
    TextureHandle texture{};
    Vec3 map{0.0f};
};

using TargetHandle = Handle<ResourceKind::Target>;
using DepthHandle = Handle<ResourceKind::DepthAttachment>;
using GeometryHandle = Handle<ResourceKind::Geometry>;
using BufferHandle = Handle<ResourceKind::Buffer>;
using TimestampHandle = Handle<ResourceKind::Timestamp>;
using ProgramHandle = Handle<ResourceKind::Program>;

struct TransparencyMasks {
    TextureHandle reactive;
    TextureHandle composition;
    TextureHandle disocclusion;

    explicit operator bool() const {
        return reactive && composition && disocclusion;
    }
};

struct OcclusionTargets {
    TargetHandle raw_target, blur_target, half_target;
    TextureHandle raw, blur, half;
};

struct LitScene {
    TargetHandle target;
    TextureHandle color;
    TextureHandle opaque;
    DepthHandle depth;
};

// Capture the versions selected by the context builder, before the timed
// draw. A later resize or rebind must not redirect an already prepared draw.
struct FullscreenInputs {
    LitScene scene;
    TextureHandle sampled_depth;
    GeometryHandle quad;
};

// Storage determines both the logical footprint and the backend upload layout.
enum class StorageFormat : u8 {
    Unknown,
    R8Unorm,
    RG8Unorm,
    RGB8Unorm,
    RGBA8Unorm,
    RGB8Srgb,
    RGBA8Srgb,
    RGB10A2Unorm,
    R16F,
    RG16F,
    RGB16F,
    RGBA16F,
    R32F,
    RG32F,
    RGB32F,
    RGBA32F,
    Depth24,
    Depth32F,
    Depth24Stencil8,
    BC7Unorm,
    BC5Unorm, // Two channels, for normal maps. The shader rebuilds the third.
    RGBA32UI  // Per-pixel identities. Sampled without filtering.
};

// Sixteen bytes for four by four texels.
constexpr bool block_compressed(StorageFormat format) {
    return format == StorageFormat::BC7Unorm || format == StorageFormat::BC5Unorm;
}

enum class SamplerFilter : u8 {
    Default,
    Nearest,
    Linear,
    LinearMipmapLinear
};

enum class SamplerWrap : u8 {
    Default,
    Repeat,
    MirroredRepeat,
    ClampToEdge,
    ClampToBorder
};

enum class SamplerCompare : u8 {
    Disabled,
    LessEqual
};

enum class AttachmentAspect : u8 {
    Color0,
    Color1,
    Color2,
    Color3,
    Color4,
    Color5,
    Color6,
    Color7,
    Depth,
    DepthStencil
};

enum class ViewDimension {
    Image2D,
    Volume3D,
    Array2D
};

} // namespace Luminumbra::Rendering::Rhi
