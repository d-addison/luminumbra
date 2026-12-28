#pragma once

#include "../ShaderReflection.h"
#include "Compute.h"
#include "Program.h"
#include "luminumbra_common/animation/MorphMesh.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace Luminumbra {
struct VoxelVertex;
}
namespace Luminumbra::Rendering {
struct RenderbufferDesc;
struct StaticTextureBinding;
struct TextureDesc;
} // namespace Luminumbra::Rendering

namespace Luminumbra::Rendering::Rhi {

struct ArrayRange;
struct FoliageInstance;
struct IndexedRange;
struct ParticleInstance;
struct ParticleMotionHistory;
struct PixelRead;

// The images that a target draws to, in the order of the outputs.
struct TargetImages {
    std::span<const TextureHandle> colors;
    TextureHandle depth;
    DepthHandle depth_only; // In place of the depth image, when nothing samples it.
};

// The first level of an image. Everything is zero for an image that is gone.
struct ImageShape {
    std::uint32_t width = 0, height = 0;
    std::uint32_t layers = 0; // Slices of a volume.
    std::uint32_t channels = 0;
    bool volume = false;

    explicit operator bool() const {
        return layers != 0;
    }
};

// Square images of one size in layers, as shaders read materials. They repeat and blend between
// levels. Even a single layer is an array.
struct LayeredImage {
    std::uint32_t side = 0, layers = 1, levels = 1;
    StorageFormat format = StorageFormat::Unknown;
    bool srgb_blocks = false; // The storage format has one entry for both kinds of BC7.
    bool anisotropic = true;  // Keeps detail at grazing angles.
};

// Small meshes.
enum class MeshShape {
    TexturedStrip, // Position in three floats, then two for UV. One triangle strip.
    Triangles,     // Position only. Three corners for each triangle.
    LitTriangles   // Position, then normal. The only shape that may change later.
};

// A mesh of the scene that never changes. Whoever makes one has checked that the parts fit.
struct SceneMesh {
    std::uint32_t vertices = 0;
    std::span<const std::byte> data; // Vertex or SkinnedVertex. Empty: the program makes them.
    bool skinned = false;
    std::span<const std::uint32_t> indices;
    std::span<const std::array<std::uint8_t, 4>> wind;
    std::span<const luminumbra::animation::MorphDelta> morph; // One target after the other.
    const StaticTextureBinding* base = nullptr;               // Null without an image.
    const StaticTextureBinding* emission = nullptr;
};

// The objects that passes own on a device other than OpenGL. The owners in Compute.h and
// Program.h and the RenderResourceRegistry hold only a handle, so they send a new object to the
// device in use, and everything after that to the device that made it. Render thread only.
class PassResources {
public:
    PassResources(const PassResources&) = delete;
    PassResources& operator=(const PassResources&) = delete;

    // Where new objects go. Null means OpenGL. DeviceScope sets it.
    static PassResources* current() {
        return current_;
    }
    static void use(PassResources* resources) {
        current_ = resources;
    }
    // Who made the object. Null means OpenGL, or that its device is gone and took the
    // object along.
    template<class Handle>
    static PassResources* owner(Handle handle) {
        auto* one = first_;
        while (one && !one->made(handle))
            one = one->next_;
        return one;
    }

    // An empty handle means failure, here and below.
    virtual ProgramHandle create_graphics(const GraphicsProgramDesc& desc, std::string& error) = 0;
    // The layout that a pass expects of its graphics program, for draws and reloads.
    virtual void declare(ProgramHandle program, const ExpectedLayout& layout) = 0;
    virtual const ExpectedLayout* declared(ProgramHandle program) const = 0;
    virtual ProgramHandle create_compute(std::string_view source, std::string& error) = 0;
    virtual bool prepare(ProgramHandle program, ComputeLayout layout, std::string& error) = 0;
    virtual const ReflectedLayout& reflected(ProgramHandle program) = 0;

    virtual TextureHandle create_image(const ImageDesc& desc, const char* label) = 0;
    // The contents start undefined, as on OpenGL. An image never changes its size: whoever
    // resizes one makes another, and the handle of the old one is no longer valid.
    virtual TextureHandle
    create_texture(const TextureDesc& desc, const char* label, std::uint32_t levels = 1) = 0;
    virtual TextureHandle create_layers(const LayeredImage& desc, const char* label) = 0;
    virtual DepthHandle create_depth(const RenderbufferDesc& desc, const char* label) = 0;
    // Keeps the images alive, but not their handles.
    virtual TargetHandle create_target(const TargetImages& images) = 0;
    // Has no images of its own. A resolve names the ones it writes.
    virtual TargetHandle create_open_target() = 0;
    virtual GeometryHandle create_mesh(MeshShape shape, std::span<const float> corners) = 0;
    // Replaces some corners of lit triangles, in the order of the draws.
    virtual bool
    write(GeometryHandle mesh, std::size_t first_float, std::span<const float> corners) = 0;
    virtual GeometryHandle create_scene_mesh(const SceneMesh& mesh) = 0;
    // Plants keep their vertices in a buffer that compute passes may change.
    virtual GeometryHandle create_plants(BufferHandle vertices,
                                         std::uint32_t vertex_count,
                                         std::span<const std::uint32_t> indices) = 0;
    // Draws of one mesh. Each must fit it.
    virtual BufferHandle create_commands(GeometryHandle mesh,
                                         std::span<const ArrayRange> ranges) = 0;
    virtual BufferHandle create_commands(GeometryHandle mesh,
                                         std::span<const IndexedRange> ranges) = 0;
    // Room for ground or water that arrives piece by piece. The contents start undefined.
    virtual GeometryHandle create_ground(std::uint32_t vertices, std::uint32_t indices) = 0;
    // In the order of the draws: those that came before still see what they replace, so
    // nobody waits before using a piece again.
    virtual bool write(GeometryHandle ground,
                       std::uint32_t first_vertex,
                       std::span<const VoxelVertex> vertices,
                       std::uint32_t first_index,
                       std::span<const std::uint32_t> indices) = 0;
    // Billboards or blades of grass that a pass writes anew each time. Empty until then.
    virtual GeometryHandle create_stream() = 0;
    // One ring slot of the billboards. Both spans are equally long.
    virtual bool write(GeometryHandle stream,
                       std::size_t ring,
                       std::span<const ParticleInstance> instances,
                       std::span<const ParticleMotionHistory> history) = 0;
    virtual bool write(GeometryHandle stream, std::span<const FoliageInstance> blades) = 0;
    // The whole first level of an image with 16-bit float channels. The texels have the
    // channels of the format that the pass asked for, even if the device stores more.
    virtual bool write(TextureHandle image, std::span<const float> texels) = 0;
    // One whole level of one layer, as the image stores it.
    virtual bool write(TextureHandle image,
                       std::uint32_t level,
                       std::uint32_t layer,
                       std::span<const std::byte> texels) = 0;
    // Part of a level of the first layer: whole rows, or whole rows of blocks, from the texel row
    // `first` on. Large images arrive over several frames this way.
    virtual bool write_rows(TextureHandle image,
                            std::uint32_t level,
                            std::uint32_t first,
                            std::span<const std::byte> texels) = 0;
    // Fills every level after the first from the one before it. Not for blocks.
    virtual bool fill_levels(TextureHandle image) = 0;
    // One level of all layers, in order. Waits for the device. Not for blocks.
    virtual bool read(TextureHandle image, std::uint32_t level, std::span<std::byte> texels) = 0;
    // A capture of the window, a target or an image. Waits for the device.
    virtual bool read(const PixelRead& read) = 0;
    // Width and height of one level of a flat image, or zeros.
    virtual std::pair<std::uint32_t, std::uint32_t> size(TextureHandle image,
                                                         std::uint32_t level) const = 0;
    virtual ImageShape shape(TextureHandle image) const = 0;
    // The image that a scene draw finds at this unit when it names no other for it, until
    // the image is gone or another takes its place.
    virtual void place(std::uint32_t unit, TextureHandle image) = 0;
    virtual bool block_compression() const = 0;
    // Sets every channel and layer of a color image that targets can hold.
    virtual bool clear(TextureHandle image, float value) = 0;

    // The joint matrices of the last frames, which animated draws find by their offset.
    // Zero bytes give the storage back.
    virtual bool reserve_palette_history(std::size_t bytes) = 0;
    virtual bool write_palette_history(std::size_t offset, std::span<const std::byte> data) = 0;

    // Null data leaves the contents undefined.
    virtual BufferHandle
    create_buffer(std::size_t bytes, BufferUsage usage, const char* label, const void* data) = 0;
    virtual bool
    write(BufferHandle buffer, std::size_t offset, std::span<const std::byte> data) = 0;
    virtual void clear(BufferHandle buffer) = 0;
    // Waits for the device. Only after a dispatch that named a copy as its next use.
    virtual bool read(BufferHandle buffer, std::span<std::byte> data) = 0;

    virtual void release(ProgramHandle program) = 0;
    virtual void release(TextureHandle image) = 0;
    virtual void release(BufferHandle buffer) = 0;
    virtual void release(DepthHandle depth) = 0;
    virtual void release(TargetHandle target) = 0;
    virtual void release(GeometryHandle mesh) = 0;

protected:
    PassResources()
        : next_(std::exchange(first_, this)) {}
    ~PassResources() {
        auto** link = &first_;
        while (*link != this)
            link = &(*link)->next_;
        *link = next_;
        if (current_ == this)
            current_ = nullptr;
    }

private:
    // Only what this object made. Handles it was merely told about belong to others.
    virtual bool made(ProgramHandle program) const = 0;
    virtual bool made(TextureHandle image) const = 0;
    virtual bool made(BufferHandle buffer) const = 0;
    virtual bool made(DepthHandle depth) const = 0;
    virtual bool made(TargetHandle target) const = 0;
    virtual bool made(GeometryHandle mesh) const = 0;

    // Without destructors, so owners that outlive every static object can still ask.
    static inline PassResources* first_ = nullptr;
    static inline PassResources* current_ = nullptr;
    PassResources* next_;
};

// The process has no OpenGL to ask or to set: the device in use keeps its own objects.
inline bool without_opengl() {
    return PassResources::current() != nullptr;
}

} // namespace Luminumbra::Rendering::Rhi
