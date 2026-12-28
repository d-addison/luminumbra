#include "PassStorage.h"

#include "../../RenderResourceRegistry.h"
#include "../FoliageDraw.h"
#include "../ParticleDraw.h"
#include "../SceneDraw.h"

#include "GraphicsAccessories.hpp"

#include <algorithm>
#include <utility>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {

ReflectedLayout reflect(const VulkanProgram& program) {
    const auto type = [](const SamplerField& sampler) {
        switch (sampler.dimension) {
            case ViewDimension::Volume3D:
                return sampler.integer ? SamplerType::USampler3D : SamplerType::Sampler3D;
            case ViewDimension::Array2D:
                return sampler.integer ? SamplerType::USampler2DArray : SamplerType::Sampler2DArray;
            default:
                return sampler.integer ? SamplerType::USampler2D : SamplerType::Sampler2D;
        }
    };
    ReflectedLayout layout;
    for (const auto& sampler : program.samplers)
        layout.samplers.push_back({sampler.name, type(sampler), static_cast<int>(sampler.gl_unit)});
    for (const auto& buffer : program.buffers)
        (buffer.uniform ? layout.uniform_blocks : layout.storage_blocks)
            .push_back({buffer.name, static_cast<int>(buffer.gl_binding)});
    return layout;
}

PassStorage::PassStorage(DeviceVk& device,
                         RasterStorage& raster,
                         ComputeStore& compute,
                         ImageStore& images)
    : device_(device)
    , raster_(raster)
    , compute_(compute)
    , images_(images) {}

ProgramHandle PassStorage::create_graphics(const GraphicsProgramDesc& desc, std::string& error) {
    if (!device_.loss().empty()) {
        error = "the device is lost: " + device_.loss();
        return {};
    }
    const auto handle = handles_.insert<ResourceKind::Program>(1);
    Drawing program;
    program.handle = handle;
    if (!raster_.link(handle, desc, program.reflection, error)) {
        handles_.retire(handle);
        return {};
    }
    drawing_.push_back(std::move(program));
    return handle;
}

void PassStorage::declare(ProgramHandle handle, const ExpectedLayout& layout) {
    if (auto* program = lookup(drawing_, handle))
        program->expected = layout;
}

const ExpectedLayout* PassStorage::declared(ProgramHandle handle) const {
    const auto* program = lookup(drawing_, handle);
    return program && program->expected ? &*program->expected : nullptr;
}

ProgramHandle PassStorage::create_compute(std::string_view source, std::string& error) {
    if (!device_.loss().empty()) {
        error = "the device is lost: " + device_.loss();
        return {};
    }
    auto kernel = compute_.compile(source, error);
    if (!kernel)
        return {};
    // The table wants a name that is not zero. Nothing looks at it here.
    const auto handle = handles_.insert<ResourceKind::Program>(1);
    programs_.push_back({handle, reflect(kernel->source), std::move(*kernel)});
    return handle;
}

bool PassStorage::prepare(ProgramHandle handle, ComputeLayout layout, std::string& error) {
    auto* program = lookup(programs_, handle);
    if (!program || program->prepared) {
        error = "the program is unknown or has a layout already";
        return false;
    }
    program->prepared = compute_.add_program(handle, program->kernel, std::move(layout), error);
    if (program->prepared)
        program->kernel = {};
    return program->prepared;
}

const ReflectedLayout& PassStorage::reflected(ProgramHandle handle) {
    static const ReflectedLayout empty;
    if (const auto* drawing = lookup(drawing_, handle))
        return drawing->reflection;
    const auto* program = lookup(programs_, handle);
    return program ? program->reflection : empty;
}

TextureHandle PassStorage::create_image(const ImageDesc& desc, const char* label) {
    if (!device_.loss().empty())
        return {};
    const auto handle = handles_.insert<ResourceKind::Texture>(1, desc.dimension);
    if (images_.create(handle, desc, label))
        return handle;
    release(handle);
    return {};
}

TextureHandle PassStorage::adopt(Diligent::ITexture& texture) {
    const auto handle = handles_.insert<ResourceKind::Texture>(1, ViewDimension::Image2D);
    images_.bind(handle, texture, Filter::Linear, Wrap::Clamp);
    return handle;
}

TextureHandle
PassStorage::create_texture(const TextureDesc& desc, const char* label, std::uint32_t levels) {
    if (!device_.loss().empty())
        return {};
    const auto dimension = desc.depth        ? ViewDimension::Volume3D
                           : desc.layers > 1 ? ViewDimension::Array2D
                                             : ViewDimension::Image2D;
    auto named = desc;
    named.debug_label = label;
    const auto handle = handles_.insert<ResourceKind::Texture>(1, dimension);
    if (images_.create(handle, named, levels))
        return handle;
    release(handle);
    return {};
}

TextureHandle PassStorage::create_layers(const LayeredImage& desc, const char* label) {
    if (!device_.loss().empty())
        return {};
    const auto handle = handles_.insert<ResourceKind::Texture>(1, ViewDimension::Array2D);
    if (images_.create(handle, desc, label))
        return handle;
    release(handle);
    return {};
}

DepthHandle PassStorage::create_depth(const RenderbufferDesc& desc, const char* label) {
    if (!device_.loss().empty())
        return {};
    const auto handle = handles_.insert<ResourceKind::DepthAttachment>(1);
    if (images_.create(handle, desc, label))
        return handle;
    release(handle);
    return {};
}

TargetHandle PassStorage::create_target(const TargetImages& images) {
    if (!device_.loss().empty())
        return {};
    std::vector<Diligent::ITexture*> colors;
    for (const auto color : images.colors) {
        const auto* image = images_.find(color);
        if (!image)
            return {};
        colors.push_back(image->texture);
    }
    Diligent::ITexture* depth = nullptr;
    if (const auto* image = images_.find(images.depth))
        depth = image->texture;
    else if (const auto* buffer = images_.find(images.depth_only))
        depth = buffer->texture;
    if ((images.depth || images.depth_only) && !depth)
        return {};
    if (colors.empty() && !depth)
        return {};
    const auto handle = handles_.insert<ResourceKind::Target>(1);
    images_.bind(handle, colors, depth);
    return handle;
}

TargetHandle PassStorage::create_open_target() {
    if (!device_.loss().empty())
        return {};
    const auto handle = handles_.insert<ResourceKind::Target>(1);
    images_.bind(handle, nullptr, nullptr);
    return handle;
}

GeometryHandle PassStorage::create_mesh(MeshShape shape, std::span<const float> corners) {
    if (!device_.loss().empty())
        return {};
    const auto handle = handles_.insert<ResourceKind::Geometry>(1);
    if (raster_.keep_mesh(handle, shape, corners))
        return handle;
    handles_.retire(handle);
    return {};
}

bool PassStorage::write(GeometryHandle mesh,
                        std::size_t first_float,
                        std::span<const float> corners) {
    return made(mesh) && device_.loss().empty() && raster_.change_mesh(mesh, first_float, corners);
}

GeometryHandle PassStorage::create_scene_mesh(const SceneMesh& mesh) {
    if (!device_.loss().empty())
        return {};
    const auto handle = handles_.insert<ResourceKind::Geometry>(1);
    if (raster_.keep_scene_mesh(handle, mesh))
        return handle;
    handles_.retire(handle);
    return {};
}

GeometryHandle PassStorage::create_plants(BufferHandle vertices,
                                          std::uint32_t vertex_count,
                                          std::span<const std::uint32_t> indices) {
    const auto* storage = made(vertices) ? compute_.find(vertices) : nullptr;
    if (!storage || storage->usage != BufferUsage::Vertex || !device_.loss().empty())
        return {};
    const auto handle = handles_.insert<ResourceKind::Geometry>(1);
    if (raster_.keep_plants(handle, *storage->buffer, vertex_count, indices))
        return handle;
    handles_.retire(handle);
    return {};
}

template<class Range>
BufferHandle PassStorage::keep_commands(GeometryHandle mesh, std::span<const Range> ranges) {
    if (!made(mesh) || !device_.loss().empty())
        return {};
    const auto handle = handles_.insert_buffer(1, ranges.size_bytes());
    if (raster_.bind_commands(handle, mesh, ranges))
        return handle;
    handles_.retire(handle);
    return {};
}
BufferHandle PassStorage::create_commands(GeometryHandle mesh, std::span<const ArrayRange> ranges) {
    return keep_commands(mesh, ranges);
}
BufferHandle PassStorage::create_commands(GeometryHandle mesh,
                                          std::span<const IndexedRange> ranges) {
    return keep_commands(mesh, ranges);
}

GeometryHandle PassStorage::create_ground(std::uint32_t vertices, std::uint32_t indices) {
    if (!device_.loss().empty())
        return {};
    const auto handle = handles_.insert<ResourceKind::Geometry>(1);
    if (raster_.keep_ground(handle, vertices, indices))
        return handle;
    handles_.retire(handle);
    return {};
}

bool PassStorage::write(GeometryHandle ground,
                        std::uint32_t first_vertex,
                        std::span<const VoxelVertex> vertices,
                        std::uint32_t first_index,
                        std::span<const std::uint32_t> indices) {
    return made(ground) && device_.loss().empty() &&
           raster_.fill_ground(ground, first_vertex, vertices, first_index, indices);
}

GeometryHandle PassStorage::create_stream() {
    return device_.loss().empty() ? handles_.insert<ResourceKind::Geometry>(1) : GeometryHandle{};
}

bool PassStorage::write(GeometryHandle stream,
                        std::size_t ring,
                        std::span<const ParticleInstance> instances,
                        std::span<const ParticleMotionHistory> history) {
    return made(stream) && device_.loss().empty() &&
           raster_.write_particles(stream, ring, instances, history);
}

bool PassStorage::write(GeometryHandle stream, std::span<const FoliageInstance> blades) {
    return made(stream) && device_.loss().empty() && raster_.write_foliage(stream, blades);
}

bool PassStorage::write(TextureHandle image, std::span<const float> texels) {
    return made(image) && device_.loss().empty() && images_.upload_halves(image, texels);
}

bool PassStorage::write(TextureHandle image,
                        std::uint32_t level,
                        std::uint32_t layer,
                        std::span<const std::byte> texels) {
    return made(image) && device_.loss().empty() &&
           images_.upload_layer(image, level, layer, texels);
}

bool PassStorage::write_rows(TextureHandle image,
                             std::uint32_t level,
                             std::uint32_t first,
                             std::span<const std::byte> texels) {
    return made(image) && device_.loss().empty() &&
           images_.upload_rows(image, level, first, texels);
}

bool PassStorage::fill_levels(TextureHandle image) {
    return made(image) && device_.loss().empty() && images_.fill_levels(image);
}

bool PassStorage::read(TextureHandle handle, std::uint32_t level, std::span<std::byte> texels) {
    const auto* image = made(handle) ? images_.find(handle) : nullptr;
    if (!image)
        return false;
    const auto& desc = image->texture->GetDesc();
    const auto& format = Diligent::GetTextureFormatAttribs(desc.Format);
    if (level >= desc.MipLevels || format.BlockWidth > 1)
        return false;
    const auto one = Diligent::GetMipLevelProperties(desc, level).MipSize;
    const auto layers = desc.Type == Diligent::RESOURCE_DIM_TEX_2D_ARRAY ? desc.ArraySize : 1u;
    if (texels.size() != one * layers)
        return false;
    for (std::uint32_t layer = 0; layer < layers; ++layer) {
        const auto bytes = device_.read(*image->texture, format.GetElementSize(), level, layer);
        if (bytes.size() != one)
            return false;
        std::ranges::copy(bytes, texels.begin() + static_cast<std::ptrdiff_t>(layer * one));
    }
    return true;
}

bool PassStorage::clear(TextureHandle image, float value) {
    return made(image) && device_.loss().empty() && images_.clear(image, value);
}

BufferHandle PassStorage::create_buffer(std::size_t bytes,
                                        BufferUsage usage,
                                        const char* label,
                                        const void* data) {
    if (!device_.loss().empty())
        return {};
    const auto handle = handles_.insert_buffer(1, bytes);
    const auto* first = static_cast<const std::byte*>(data);
    if (compute_.create_buffer(handle, bytes, usage, label, {first, first ? bytes : 0}))
        return handle;
    release(handle);
    return {};
}

bool PassStorage::write(BufferHandle buffer, std::size_t offset, std::span<const std::byte> data) {
    // The stored buffer may be up to three bytes longer than the pass asked for.
    const auto* slot = handles_.find(buffer);
    if (!slot || !device_.loss().empty() || offset > slot->buffer_bytes ||
        data.size() > slot->buffer_bytes - offset)
        return false;
    return data.empty() || compute_.update(buffer, offset, data);
}

void PassStorage::clear(BufferHandle buffer) {
    if (const auto* slot = handles_.find(buffer); slot && device_.loss().empty())
        compute_.update(buffer, 0, std::vector<std::byte>(slot->buffer_bytes));
}

bool PassStorage::read(BufferHandle buffer, std::span<std::byte> data) {
    const auto* slot = handles_.find(buffer);
    const auto* storage = compute_.find(buffer);
    if (!slot || !storage || data.empty() || data.size() > slot->buffer_bytes ||
        (storage->after | NextUse::CopySource) != storage->after)
        return false;
    const auto bytes = device_.read(*storage->buffer);
    if (bytes.size() < data.size())
        return false;
    std::copy_n(bytes.begin(), data.size(), data.begin());
    return true;
}

void PassStorage::release(ProgramHandle program) {
    if (!made(program))
        return;
    handles_.retire(program);
    const auto same = [&](const auto& known) {
        return known.handle == program;
    };
    if (std::erase_if(drawing_, same))
        return raster_.unlink(program);
    std::erase_if(programs_, same);
    compute_.erase(program);
}

void PassStorage::release(DepthHandle depth) {
    if (!made(depth))
        return;
    handles_.retire(depth);
    images_.erase(depth);
}

void PassStorage::release(TargetHandle target) {
    if (!made(target))
        return;
    handles_.retire(target);
    images_.erase(target);
    raster_.drop_target(target);
}

void PassStorage::release(GeometryHandle mesh) {
    if (!made(mesh))
        return;
    handles_.retire(mesh);
    raster_.drop_mesh(mesh);
}

void PassStorage::release(TextureHandle image) {
    if (!made(image))
        return;
    handles_.retire(image);
    images_.erase(image);
}

void PassStorage::release(BufferHandle buffer) {
    if (!made(buffer))
        return;
    handles_.retire(buffer);
    raster_.drop_commands(buffer);
    compute_.erase(buffer);
}

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
