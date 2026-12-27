#pragma once

#include "../RenderResourceHandles.h"

#include <cstddef>
#include <glm/glm.hpp>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace Luminumbra::Rendering {
class RenderResourceRegistry;

namespace Rhi {

enum class ImageFormat {
    R32Float,
    Rgba16Float
};
enum class Access {
    Read,
    Write,
    ReadWrite
};

// Consumers of the specified mip or buffer after this dispatch. Multiple
// consumers share one transition at the end of the dispatch.
enum class NextUse : u32 {
    None = 0,
    Storage = 1,
    Sample = 2,
    CopySource = 4,
    Vertex = 8,
    Indirect = 16,
};
constexpr NextUse operator|(NextUse a, NextUse b) {
    return static_cast<NextUse>(static_cast<u32>(a) | static_cast<u32>(b));
}

// The adapter owns parameter locations for the entire linked generation.
// Optional values preserve the prior parameter (partial shadow cascades).
using ComputeValue =
    std::variant<std::monostate, int, u32, float, glm::ivec2, Vec2, Vec3, Vec4, Mat4>;
enum class ValueType {
    Int = 1,
    Uint,
    Float,
    Int2,
    Float2,
    Float3,
    Float4,
    Matrix4
};
struct ConstantSlot {
    std::string name;
    ValueType type;
    bool optional = false;
};
struct SampleSlot {
    std::string name;
    ViewDimension dimension;
    bool optional = false;
    std::string level_parameter{};
};
struct ImageSlot {
    ImageFormat format;
    Access access;
    ViewDimension dimension = ViewDimension::Image2D;
};
struct BufferSlot {
    u32 binding;
    Access access;
    std::size_t min_bytes;
};
struct ComputeLayout {
    std::string name = "compute";
    std::vector<SampleSlot> samples{};
    std::vector<ImageSlot> images{};
    std::vector<BufferSlot> buffers{};
    std::vector<ConstantSlot> constants{};
};

// Declare once after link. Samples and images occupy dense, independent
// binding spaces. Storage buffers may use sparse bindings.
[[nodiscard]] bool prepare_compute(ProgramHandle program, ComputeLayout layout);

struct SampleView {
    TextureHandle texture;
    u32 level = 0;
};
struct StorageView {
    TextureHandle texture;
    u32 level;
    NextUse after;
};
struct BufferView {
    BufferHandle buffer;
    NextUse after = NextUse::None;
};

enum class ComputeExit {
    KeepBindings,
    UnbindImagesAndSamples,
    UnbindBuffers,
    UnbindAll
};

// All spans follow the declared layout order and are consumed immediately.
// The registry supplies borrowed sample inputs. Storage owners below supply
// checked handles directly, including a previously written mip of an image.
struct ComputeDispatch {
    ProgramHandle program;
    u32 x, y = 1, z = 1;
    const RenderResourceRegistry* resources = nullptr;
    std::span<const SampleView> samples{};
    std::span<const StorageView> images{};
    std::span<const BufferView> buffers{};
    std::span<const ComputeValue> constants{};
    ComputeExit exit = ComputeExit::KeepBindings;
    bool preserve_for_replay = false;
};

struct ImageDesc {
    ImageFormat format;
    u32 width, height, depth = 1, levels = 1;
    ViewDimension dimension = ViewDimension::Image2D;
    bool linear = false;
};

class StorageImage {
public:
    StorageImage() = default;
    ~StorageImage() {
        reset();
    }
    StorageImage(const StorageImage&) = delete;
    StorageImage& operator=(const StorageImage&) = delete;
    StorageImage& operator=(StorageImage&& other) noexcept;
    [[nodiscard]] bool allocate(ImageDesc desc, const char* label);
    TextureHandle handle() const {
        return m_handle;
    }
    void reset() noexcept;

private:
    TextureHandle m_handle;
};

enum class BufferUsage {
    Storage,
    ReadbackSource,
    Vertex,
    Indirect
};
class StorageBuffer {
public:
    StorageBuffer() = default;
    ~StorageBuffer() {
        reset();
    }
    StorageBuffer(const StorageBuffer&) = delete;
    StorageBuffer& operator=(const StorageBuffer&) = delete;
    [[nodiscard]] bool allocate(std::size_t bytes,
                                const char* label,
                                BufferUsage usage = BufferUsage::Storage,
                                const void* data = nullptr);
    [[nodiscard]] bool update(std::size_t offset, std::size_t bytes, const void* data) const;
    // Synchronous observation for explicit diagnostic captures only.
    [[nodiscard]] bool read_capture(std::span<std::byte> bytes) const;
    void clear() const;
    BufferHandle handle() const {
        return m_handle;
    }
    void reset() noexcept;

private:
    BufferHandle m_handle;
};
} // namespace Rhi
} // namespace Luminumbra::Rendering
