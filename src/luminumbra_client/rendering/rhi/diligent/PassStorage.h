#pragma once

#include "../PassResources.h"
#include "../gl/ResourceTable.h"
#include "ComputeStore.h"
#include "DeviceVk.h"
#include "ImageStore.h"

#include <optional>
#include <vector>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {

// What the device that draws keeps itself: graphics programs with their pipelines, and
// the joint matrices of the last frames.
class RasterStorage {
public:
    // Fails when the device cannot do all that the description asks for.
    virtual bool link(ProgramHandle program,
                      const GraphicsProgramDesc& desc,
                      ReflectedLayout& reflection,
                      std::string& error) = 0;
    virtual void unlink(ProgramHandle program) = 0;
    virtual bool
    keep_mesh(GeometryHandle mesh, MeshShape shape, std::span<const float> corners) = 0;
    virtual bool
    change_mesh(GeometryHandle mesh, std::size_t first_float, std::span<const float> corners) = 0;
    virtual bool keep_scene_mesh(GeometryHandle handle, const SceneMesh& mesh) = 0;
    virtual bool keep_plants(GeometryHandle mesh,
                             Diligent::IBuffer& vertices,
                             std::uint32_t vertex_count,
                             std::span<const std::uint32_t> indices) = 0;
    virtual void drop_mesh(GeometryHandle mesh) = 0;
    virtual void drop_target(TargetHandle target) = 0;
    virtual bool
    bind_commands(BufferHandle handle, GeometryHandle mesh, std::span<const ArrayRange> ranges) = 0;
    virtual bool bind_commands(BufferHandle handle,
                               GeometryHandle mesh,
                               std::span<const IndexedRange> ranges) = 0;
    virtual void drop_commands(BufferHandle handle) = 0;
    virtual bool
    keep_ground(GeometryHandle mesh, std::uint32_t vertices, std::uint32_t indices) = 0;
    virtual bool fill_ground(GeometryHandle mesh,
                             std::uint32_t first_vertex,
                             std::span<const VoxelVertex> vertices,
                             std::uint32_t first_index,
                             std::span<const std::uint32_t> indices) = 0;
    virtual bool write_particles(GeometryHandle handle,
                                 std::size_t ring,
                                 std::span<const ParticleInstance> instances,
                                 std::span<const ParticleMotionHistory> history) = 0;
    virtual bool write_foliage(GeometryHandle handle, std::span<const FoliageInstance> blades) = 0;
    virtual bool reserve_palette_history(std::size_t bytes) = 0;
    virtual bool write_palette_history(std::size_t offset, std::span<const std::byte> data) = 0;
    // Null before a window is bound.
    virtual Diligent::ITexture* window_image() const = 0;

protected:
    ~RasterStorage() = default;
};

// Gives passes their programs, images and buffers on Vulkan. The stores next to it
// keep them, so dispatches and draws find them like any other.
class PassStorage final : public PassResources {
public:
    PassStorage(DeviceVk& device, RasterStorage& raster, ComputeStore& compute, ImageStore& images);

    ProgramHandle create_graphics(const GraphicsProgramDesc& desc, std::string& error) override;
    void declare(ProgramHandle program, const ExpectedLayout& layout) override;
    const ExpectedLayout* declared(ProgramHandle program) const override;
    ProgramHandle create_compute(std::string_view source, std::string& error) override;
    bool prepare(ProgramHandle program, ComputeLayout layout, std::string& error) override;
    const ReflectedLayout& reflected(ProgramHandle program) override;
    TextureHandle create_image(const ImageDesc& desc, const char* label) override;
    TextureHandle
    create_texture(const TextureDesc& desc, const char* label, std::uint32_t levels = 1) override;
    // A flat image that the device drew itself. It is read smoothly and has edges.
    TextureHandle adopt(Diligent::ITexture& texture);
    DepthHandle create_depth(const RenderbufferDesc& desc, const char* label) override;
    TargetHandle create_target(const TargetImages& images) override;
    TargetHandle create_open_target() override;
    GeometryHandle create_mesh(MeshShape shape, std::span<const float> corners) override;
    bool
    write(GeometryHandle mesh, std::size_t first_float, std::span<const float> corners) override;
    GeometryHandle create_scene_mesh(const SceneMesh& mesh) override;
    GeometryHandle create_plants(BufferHandle vertices,
                                 std::uint32_t vertex_count,
                                 std::span<const std::uint32_t> indices) override;
    BufferHandle create_commands(GeometryHandle mesh, std::span<const ArrayRange> ranges) override;
    BufferHandle create_commands(GeometryHandle mesh,
                                 std::span<const IndexedRange> ranges) override;
    GeometryHandle create_ground(std::uint32_t vertices, std::uint32_t indices) override;
    bool write(GeometryHandle ground,
               std::uint32_t first_vertex,
               std::span<const VoxelVertex> vertices,
               std::uint32_t first_index,
               std::span<const std::uint32_t> indices) override;
    GeometryHandle create_stream() override;
    bool write(GeometryHandle stream,
               std::size_t ring,
               std::span<const ParticleInstance> instances,
               std::span<const ParticleMotionHistory> history) override;
    bool write(GeometryHandle stream, std::span<const FoliageInstance> blades) override;
    bool write(TextureHandle image, std::span<const float> texels) override;
    TextureHandle create_layers(const LayeredImage& desc, const char* label) override;
    bool write(TextureHandle image,
               std::uint32_t level,
               std::uint32_t layer,
               std::span<const std::byte> texels) override;
    bool write_rows(TextureHandle image,
                    std::uint32_t level,
                    std::uint32_t first,
                    std::span<const std::byte> texels) override;
    bool fill_levels(TextureHandle image) override;
    bool read(TextureHandle image, std::uint32_t level, std::span<std::byte> texels) override;
    bool read(const PixelRead& read) override;
    std::pair<std::uint32_t, std::uint32_t> size(TextureHandle image,
                                                 std::uint32_t level) const override;
    ImageShape shape(TextureHandle image) const override;
    void place(std::uint32_t unit, TextureHandle image) override {
        images_.place(unit, image);
    }
    bool block_compression() const override {
        return device_.snapshot().adapter.block_compression;
    }
    bool clear(TextureHandle image, float value) override;
    bool reserve_palette_history(std::size_t bytes) override {
        return raster_.reserve_palette_history(bytes);
    }
    bool write_palette_history(std::size_t offset, std::span<const std::byte> data) override {
        return raster_.write_palette_history(offset, data);
    }
    BufferHandle create_buffer(std::size_t bytes,
                               BufferUsage usage,
                               const char* label,
                               const void* data) override;
    bool write(BufferHandle buffer, std::size_t offset, std::span<const std::byte> data) override;
    void clear(BufferHandle buffer) override;
    bool read(BufferHandle buffer, std::span<std::byte> data) override;
    void release(ProgramHandle program) override;
    void release(TextureHandle image) override;
    void release(BufferHandle buffer) override;
    void release(DepthHandle depth) override;
    void release(TargetHandle target) override;
    void release(GeometryHandle mesh) override;

private:
    struct Drawing {
        ProgramHandle handle;
        ReflectedLayout reflection;
        std::optional<ExpectedLayout> expected;
    };
    // A compute pipeline needs the layout, which the pass gives later.
    struct Program {
        ProgramHandle handle;
        ReflectedLayout reflection;
        ComputeStore::Kernel kernel;
        bool prepared = false;
    };

    bool made(ProgramHandle program) const override {
        return handles_.find(program) != nullptr;
    }
    bool made(TextureHandle image) const override {
        return handles_.find(image) != nullptr;
    }
    bool made(BufferHandle buffer) const override {
        return handles_.find(buffer) != nullptr;
    }
    bool made(DepthHandle depth) const override {
        return handles_.find(depth) != nullptr;
    }
    bool made(TargetHandle target) const override {
        return handles_.find(target) != nullptr;
    }
    bool made(GeometryHandle mesh) const override {
        return handles_.find(mesh) != nullptr;
    }

    template<class Range>
    BufferHandle keep_commands(GeometryHandle mesh, std::span<const Range> ranges);

    DeviceVk& device_;
    RasterStorage& raster_;
    ComputeStore& compute_;
    ImageStore& images_;
    ResourceTable handles_;
    std::vector<Program> programs_;
    std::vector<Drawing> drawing_;
};

// What the reflection of a linked OpenGL program says about its samplers and blocks.
ReflectedLayout reflect(const VulkanProgram& program);

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
