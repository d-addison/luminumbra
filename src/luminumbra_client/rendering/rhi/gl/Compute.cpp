#include "Compute.h"
#include "../../AttributedGl.h"
#include "../PassResources.h"
#include "../Program.h"
#include "FrameBuffers.h"
#include "LegacyLabels.h"
#include "Resources.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <type_traits>
#include <utility>

namespace Luminumbra::Rendering::Rhi {
namespace {
// Context-thread compute image registry and the descriptions indexed by its slots.
ResourceTable& images() {
    static thread_local ResourceTable table;
    return table;
}

std::vector<ImageDesc>& descriptions() {
    static thread_local std::vector<ImageDesc> table;
    return table;
}

// The frame table also holds upload arenas, staging slots and temporary
// copy sources. Only a storage allocation authorizes a compute binding.
struct StorageAllocation {
    BufferHandle handle;
    BufferUsage usage;
    NextUse after = NextUse::None;
};
std::vector<StorageAllocation>& allocations() {
    static thread_local std::vector<StorageAllocation> table;
    return table;
}

GLenum image_format(ImageFormat format) {
    return format == ImageFormat::R32Float ? GL_R32F : GL_RGBA16F;
}

bool uses(NextUse mask, NextUse bit) {
    return (static_cast<u32>(mask) & static_cast<u32>(bit)) != 0;
}

bool valid_next_use(Access access, NextUse after, NextUse allowed) {
    return (access == Access::Read || after != NextUse::None) &&
           (static_cast<u32>(after) & ~static_cast<u32>(allowed)) == 0;
}

struct Resolved {
    std::array<GLuint, 2> samples{};
    std::array<GLuint, 2> storage{};
    std::array<GLuint, 8> buffers{};
    std::array<StorageAllocation*, 8> allocations{};
    GLbitfield barriers = 0;
};

bool resolve(const ComputeDispatch& cmd, const ComputeLayout& layout, Resolved& out) {
    // All supported group counts fit the core 4.5 guaranteed minimum.
    for (const auto count : {cmd.x, cmd.y, cmd.z})
        if (count == 0 || count > 65535)
            return false;
    if (cmd.samples.size() != layout.samples.size() || cmd.images.size() != layout.images.size() ||
        cmd.buffers.size() != layout.buffers.size() ||
        cmd.constants.size() != layout.constants.size())
        return false;
    for (std::size_t i = 0; i < cmd.constants.size(); ++i) {
        const auto& slot = layout.constants[i];
        const auto type = cmd.constants[i].index();
        if (type != static_cast<std::size_t>(slot.type) && !(slot.optional && type == 0))
            return false;
    }
    for (std::size_t i = 0; i < cmd.samples.size(); ++i) {
        const auto& view = cmd.samples[i];
        const auto& slot = layout.samples[i];
        if (view.level && slot.level_parameter.empty())
            return false;
        if (!view.texture && slot.optional)
            continue;
        if (const auto* image = images().find(view.texture)) {
            if (slot.dimension != image->dimension ||
                view.level >= descriptions()[images().index(*image)].levels)
                return false;
            out.samples[i] = image->object;
        } else {
            if (!cmd.resources || view.level)
                return false;
            out.samples[i] =
                Gl::Resources::sampled_name(*cmd.resources, view.texture, slot.dimension);
            if (!out.samples[i])
                return false;
        }
    }
    for (std::size_t i = 0; i < cmd.images.size(); ++i) {
        const auto& view = cmd.images[i];
        const auto& slot = layout.images[i];
        const auto* image = images().find(view.texture);
        if (!image)
            return false;
        const auto& desc = descriptions()[images().index(*image)];
        if (desc.format != slot.format || desc.dimension != slot.dimension ||
            view.level >= desc.levels ||
            !valid_next_use(slot.access, view.after, NextUse::Storage | NextUse::Sample))
            return false;
        for (std::size_t j = 0; j < i; ++j)
            if (out.storage[j] == image->object && cmd.images[j].level == view.level)
                return false;
        for (std::size_t j = 0; j < cmd.samples.size(); ++j)
            if (slot.access != Access::Read && out.samples[j] == image->object &&
                cmd.samples[j].level == view.level)
                return false;
        out.storage[i] = image->object;
        if (uses(view.after, NextUse::Storage))
            out.barriers |= GL_SHADER_IMAGE_ACCESS_BARRIER_BIT;
        if (uses(view.after, NextUse::Sample))
            out.barriers |= GL_TEXTURE_FETCH_BARRIER_BIT;
    }
    for (std::size_t i = 0; i < cmd.buffers.size(); ++i) {
        const auto& view = cmd.buffers[i];
        const auto* buffer = Gl::frame_buffers().find(view.buffer);
        const auto& slot = layout.buffers[i];
        if (!buffer || buffer->buffer_bytes < slot.min_bytes)
            return false;
        const auto index = Gl::frame_buffers().index(*buffer);
        if (index >= allocations().size() || allocations()[index].handle != view.buffer)
            return false;
        out.allocations[i] = &allocations()[index];
        const auto usage = out.allocations[i]->usage;
        auto allowed = NextUse::Storage | NextUse::CopySource;
        if (usage == BufferUsage::Vertex)
            allowed = allowed | NextUse::Vertex;
        if (usage == BufferUsage::Indirect)
            allowed = allowed | NextUse::Indirect;
        if (!valid_next_use(slot.access, view.after, allowed))
            return false;
        for (std::size_t j = 0; j < i; ++j)
            if (out.buffers[j] == buffer->object &&
                (slot.access != Access::Read || layout.buffers[j].access != Access::Read))
                return false;
        out.buffers[i] = buffer->object;
        if (uses(view.after, NextUse::Storage))
            out.barriers |= GL_SHADER_STORAGE_BARRIER_BIT;
        if (uses(view.after, NextUse::CopySource))
            out.barriers |= GL_BUFFER_UPDATE_BARRIER_BIT;
        if (uses(view.after, NextUse::Vertex))
            out.barriers |= GL_VERTEX_ATTRIB_ARRAY_BARRIER_BIT;
        if (uses(view.after, NextUse::Indirect))
            out.barriers |= GL_COMMAND_BARRIER_BIT;
    }
    return true;
}

void set_constant(int location, const ComputeValue& value) {
    std::visit(
        [location](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, int>)
                glUniform1i(location, v);
            else if constexpr (std::is_same_v<T, u32>)
                glUniform1ui(location, v);
            else if constexpr (std::is_same_v<T, float>)
                glUniform1f(location, v);
            else if constexpr (std::is_same_v<T, glm::ivec2>)
                glUniform2i(location, v.x, v.y);
            else if constexpr (std::is_same_v<T, Vec2>)
                glUniform2f(location, v.x, v.y);
            else if constexpr (std::is_same_v<T, Vec3>)
                glUniform3fv(location, 1, &v[0]);
            else if constexpr (std::is_same_v<T, Vec4>)
                glUniform4fv(location, 1, &v[0]);
            else if constexpr (std::is_same_v<T, Mat4>)
                glUniformMatrix4fv(location, 1, GL_FALSE, &v[0][0]);
        },
        value);
}
} // namespace

bool Gl::dispatch(const ComputeDispatch& cmd) {
    const auto* bindings = compute_bindings(cmd.program);
    Resolved resolved;
    if (!bindings || !resolve(cmd, bindings->layout, resolved))
        return false;
    const auto& layout = bindings->layout;
    bind_program(cmd.program, cmd.preserve_for_replay);
    for (GLuint i = 0; i < cmd.samples.size(); ++i) {
        if (cmd.exit == ComputeExit::UnbindImagesAndSamples || cmd.exit == ComputeExit::UnbindAll) {
            glBindTextureUnit(i, resolved.samples[i]);
        } else {
            glActiveTexture(GL_TEXTURE0 + i);
            const auto dim = layout.samples[i].dimension;
            glBindTexture(dim == ViewDimension::Array2D    ? GL_TEXTURE_2D_ARRAY
                          : dim == ViewDimension::Volume3D ? GL_TEXTURE_3D
                                                           : GL_TEXTURE_2D,
                          resolved.samples[i]);
        }
        glUniform1i(bindings->sampler_locations[i], static_cast<GLint>(i));
        if (bindings->level_locations[i] >= 0)
            glUniform1i(bindings->level_locations[i], static_cast<GLint>(cmd.samples[i].level));
    }
    for (GLuint i = 0; i < cmd.images.size(); ++i) {
        const auto& slot = layout.images[i];
        const GLenum access = slot.access == Access::Read    ? GL_READ_ONLY
                              : slot.access == Access::Write ? GL_WRITE_ONLY
                                                             : GL_READ_WRITE;
        glBindImageTexture(i,
                           resolved.storage[i],
                           static_cast<GLint>(cmd.images[i].level),
                           slot.dimension == ViewDimension::Volume3D ? GL_TRUE : GL_FALSE,
                           0,
                           access,
                           image_format(slot.format));
    }
    for (std::size_t i = 0; i < cmd.buffers.size(); ++i)
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, layout.buffers[i].binding, resolved.buffers[i]);
    for (std::size_t i = 0; i < cmd.constants.size(); ++i)
        set_constant(bindings->constant_locations[i], cmd.constants[i]);
    AttributedGl::Submit(glDispatchCompute, cmd.x, cmd.y, cmd.z);
    if (resolved.barriers)
        glMemoryBarrier(resolved.barriers);
    // Publish visibility per allocation, only after a successful dispatch and barrier.
    for (std::size_t i = 0; i < cmd.buffers.size(); ++i)
        resolved.allocations[i]->after = cmd.buffers[i].after;
    if (cmd.exit == ComputeExit::UnbindImagesAndSamples || cmd.exit == ComputeExit::UnbindAll) {
        for (GLuint i = 0; i < cmd.images.size(); ++i)
            glBindImageTexture(
                i, 0, 0, GL_FALSE, 0, GL_WRITE_ONLY, image_format(layout.images[i].format));
        for (GLuint i = 0; i < cmd.samples.size(); ++i)
            glBindTextureUnit(i, 0);
    } else if (!cmd.samples.empty()) {
        glActiveTexture(GL_TEXTURE0);
    }
    if (cmd.exit == ComputeExit::UnbindBuffers || cmd.exit == ComputeExit::UnbindAll)
        for (const auto& slot : layout.buffers)
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER, slot.binding, 0);
    AttributedGl::UseProgram(glUseProgram, 0);
    return true;
}

u32 Gl::transitioned_buffer(BufferHandle handle,
                            BufferUsage usage,
                            NextUse required,
                            std::size_t bytes) {
    const auto* slot = frame_buffers().find(handle);
    if (!slot || slot->buffer_bytes < bytes)
        return 0;
    const auto index = frame_buffers().index(*slot);
    if (index >= allocations().size())
        return 0;
    const auto& allocation = allocations()[index];
    return allocation.handle == handle && allocation.usage == usage &&
                   (allocation.after | required) == allocation.after
               ? slot->object
               : 0;
}

u32 Gl::sampled_image_name(TextureHandle handle, ViewDimension dim) {
    const auto* slot = images().find(handle);
    return slot && slot->dimension == dim ? slot->object : 0;
}

u32 Gl::copy_image_name(TextureHandle handle, ViewDimension dimension, ImageFormat format) {
    const auto* slot = images().find(handle);
    if (!slot || slot->dimension != dimension ||
        descriptions()[images().index(*slot)].format != format)
        return 0;
    glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
    return slot->object;
}

u32 Gl::image_name(TextureHandle handle) {
    const auto* slot = images().find(handle);
    return slot ? slot->object : 0;
}

StorageImage& StorageImage::operator=(StorageImage&& other) noexcept {
    if (this != &other) {
        reset();
        m_handle = std::exchange(other.m_handle, {});
    }
    return *this;
}

void StorageImage::reset() noexcept {
    if (const auto name = Gl::image_name(m_handle)) {
        images().retire(m_handle);
        glDeleteTextures(1, &name);
    } else if (auto* other = PassResources::owner(m_handle)) {
        other->release(m_handle);
    }
    m_handle = {};
}

bool StorageImage::allocate(ImageDesc desc, const char* label) {
    const auto dim = desc.dimension;
    const bool volume = dim == ViewDimension::Volume3D;
    const auto largest = std::max({desc.width, desc.height, desc.depth});
    if (dim == ViewDimension::Array2D || !desc.width || !desc.height || !desc.depth ||
        !desc.levels || largest > static_cast<u32>(std::numeric_limits<GLsizei>::max()) ||
        desc.levels > static_cast<u32>(std::bit_width(largest)) ||
        (volume ? desc.levels != 1 : desc.depth != 1))
        return false;
    if (auto* other = PassResources::current()) {
        StorageImage made;
        made.m_handle = other->create_image(desc, label);
        if (!made.m_handle)
            return false;
        *this = std::move(made);
        return true;
    }
    const auto width = static_cast<GLsizei>(desc.width);
    const auto height = static_cast<GLsizei>(desc.height);
    const auto levels = static_cast<GLsizei>(desc.levels);
    GLuint name = 0;
    if (volume)
        glGenTextures(1, &name);
    else
        glCreateTextures(GL_TEXTURE_2D, 1, &name);
    if (!name)
        return false;
    StorageImage pending;
    pending.m_handle = images().insert<ResourceKind::Texture>(name, dim);
    const auto index = images().index(*images().find(pending.m_handle));
    if (index >= descriptions().size())
        descriptions().resize(index + 1);
    descriptions()[index] = desc;
    if (volume) {
        glBindTexture(GL_TEXTURE_3D, name);
        glTexStorage3D(GL_TEXTURE_3D,
                       levels,
                       image_format(desc.format),
                       width,
                       height,
                       static_cast<GLsizei>(desc.depth));
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
        GLint immutable = GL_FALSE;
        glGetTexParameteriv(GL_TEXTURE_3D, GL_TEXTURE_IMMUTABLE_FORMAT, &immutable);
        glBindTexture(GL_TEXTURE_3D, 0);
        if (immutable != GL_TRUE)
            return false;
        Gl::label_gl_object(GL_TEXTURE, name, label);
    } else {
        glTextureStorage2D(name, levels, image_format(desc.format), width, height);
        GLint allocated_levels = 0;
        glGetTextureParameteriv(name, GL_TEXTURE_IMMUTABLE_LEVELS, &allocated_levels);
        if (allocated_levels != levels)
            return false;
        glTextureParameteri(
            name, GL_TEXTURE_MIN_FILTER, desc.linear ? GL_LINEAR : GL_NEAREST_MIPMAP_NEAREST);
        glTextureParameteri(name, GL_TEXTURE_MAG_FILTER, desc.linear ? GL_LINEAR : GL_NEAREST);
        glTextureParameteri(name, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTextureParameteri(name, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        Gl::label_gl_object(GL_TEXTURE, name, label);
    }
    *this = std::move(pending);
    return true;
}

bool StorageBuffer::allocate(std::size_t bytes,
                             const char* label,
                             BufferUsage usage,
                             const void* data) {
    if (!bytes || bytes > static_cast<std::size_t>(std::numeric_limits<GLsizeiptr>::max()))
        return false;
    if (auto* other = PassResources::current()) {
        const auto made = other->create_buffer(bytes, usage, label, data);
        if (!made)
            return false;
        reset();
        m_handle = made;
        return true;
    }
    auto name = Gl::buffer_name(m_handle);
    if (!name) {
        reset(); // It may have been made on another device.
        glGenBuffers(1, &name);
    }
    if (!name)
        return false;
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, name);
    glBufferData(GL_SHADER_STORAGE_BUFFER,
                 static_cast<GLsizeiptr>(bytes),
                 data,
                 usage == BufferUsage::ReadbackSource ? GL_DYNAMIC_COPY : GL_DYNAMIC_DRAW);
    GLint64 allocated = 0;
    glGetBufferParameteri64v(GL_SHADER_STORAGE_BUFFER, GL_BUFFER_SIZE, &allocated);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    if (allocated != static_cast<GLint64>(bytes)) {
        if (!m_handle)
            glDeleteBuffers(1, &name);
        return false;
    }
    if (m_handle)
        Gl::frame_buffers().retire(m_handle);
    m_handle = Gl::frame_buffers().insert_buffer(name, bytes);
    const auto index = Gl::frame_buffers().index(*Gl::frame_buffers().find(m_handle));
    if (index >= allocations().size())
        allocations().resize(index + 1);
    allocations()[index] = {m_handle, usage};
    Gl::label_gl_object(GL_BUFFER, name, label);
    return true;
}

bool StorageBuffer::update(std::size_t offset, std::size_t bytes, const void* data) const {
    if (auto* other = PassResources::owner(m_handle))
        return data && other->write(m_handle, offset, {static_cast<const std::byte*>(data), bytes});
    const auto* slot = Gl::frame_buffers().find(m_handle);
    if (!slot || !data || offset > slot->buffer_bytes || bytes > slot->buffer_bytes - offset)
        return false;
    allocations()[Gl::frame_buffers().index(*slot)].after = NextUse::None;
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, slot->object);
    glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                    static_cast<GLintptr>(offset),
                    static_cast<GLsizeiptr>(bytes),
                    data);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    return true;
}

bool StorageBuffer::read_capture(std::span<std::byte> bytes) const {
    if (auto* other = PassResources::owner(m_handle))
        return other->read(m_handle, bytes);
    const auto* slot = Gl::frame_buffers().find(m_handle);
    if (!slot || bytes.empty() || bytes.size() > slot->buffer_bytes)
        return false;
    const auto index = Gl::frame_buffers().index(*slot);
    if (index >= allocations().size() || allocations()[index].handle != m_handle ||
        !uses(allocations()[index].after, NextUse::CopySource))
        return false;
    const auto size = static_cast<GLsizeiptr>(bytes.size());
    const auto* mapped = glMapNamedBufferRange(slot->object, 0, size, GL_MAP_READ_BIT);
    if (!mapped)
        return false;
    std::memcpy(bytes.data(), mapped, bytes.size());
    return glUnmapNamedBuffer(slot->object) == GL_TRUE;
}

void StorageBuffer::clear() const {
    if (auto* other = PassResources::owner(m_handle))
        return other->clear(m_handle);
    if (const auto* slot = Gl::frame_buffers().find(m_handle)) {
        allocations()[Gl::frame_buffers().index(*slot)].after = NextUse::None;
        const auto name = slot->object;
        const GLuint zero = 0;
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, name);
        glClearBufferData(
            GL_SHADER_STORAGE_BUFFER, GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT, &zero);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }
}

void StorageBuffer::reset() noexcept {
    if (auto* other = PassResources::owner(m_handle))
        other->release(m_handle);
    Gl::release_buffer(std::exchange(m_handle, {}));
}
} // namespace Luminumbra::Rendering::Rhi
