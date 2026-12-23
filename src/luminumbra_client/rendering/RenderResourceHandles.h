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

enum class ViewDimension {
    Image2D,
    Volume3D,
    Array2D
};

} // namespace Luminumbra::Rendering::Rhi
