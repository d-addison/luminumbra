#include "../SceneDraw.h"
#include "../../AttributedGl.h"
#include "../../FarWorldReplay.h"
#include "../../Mesh.h"
#include "../PassResources.h"
#include "../Program.h"
#include "KitTexture.h"
#include "LegacyLabels.h"
#include "Resources.h"

#include <algorithm>
#include <array>
#include <glad/glad.h>
#include <limits>

namespace Luminumbra::Rendering::Rhi {
bool Gl::UploadSampledTexture(const StaticTexture& texture,
                              const StaticSampler& sampler,
                              GLuint& name,
                              const char* label,
                              unsigned first) {
    GLint previous = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
    glGenTextures(1, &name);
    if (!name)
        return false;
    glBindTexture(GL_TEXTURE_2D, name);
    Gl::label_gl_object(GL_TEXTURE, name, label);
    Gl::UploadStaticTexture(texture, first);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, static_cast<GLint>(sampler.wrap_s));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, static_cast<GLint>(sampler.wrap_t));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, static_cast<GLint>(sampler.min_filter));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, static_cast<GLint>(sampler.mag_filter));
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous));
    return glGetError() == GL_NO_ERROR;
}

namespace {

constexpr u32 max_count = std::numeric_limits<GLsizei>::max();
static_assert(offsetof(Vertex, pos) == 0 && offsetof(SkinnedVertex, pos) == 0);
static_assert(offsetof(Vertex, norm) == offsetof(SkinnedVertex, norm));
static_assert(offsetof(Vertex, uv) == offsetof(SkinnedVertex, uv));
static_assert(sizeof(ArrayRange) == 16 && sizeof(IndexedRange) == 20);

// No slot is visible until all allocations succeed. The private record also
// owns partial construction, including a failed second buffer allocation.
struct Buffer {
    GLuint name = 0;

    Buffer() = default;
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;
    ~Buffer() {
        if (name)
            glDeleteBuffers(1, &name);
    }

    bool upload(std::span<const std::byte> data, const char* label) {
        if (data.empty() ||
            data.size() > static_cast<std::size_t>(std::numeric_limits<GLsizeiptr>::max()))
            return false;
        glCreateBuffers(1, &name);
        if (!name)
            return false;
        const auto bytes = static_cast<GLsizeiptr>(data.size());
        glNamedBufferData(name, bytes, data.data(), GL_STATIC_DRAW);
        GLint64 stored = 0;
        glGetNamedBufferParameteri64v(name, GL_BUFFER_SIZE, &stored);
        if (stored != bytes)
            return false;
        Gl::label_gl_object(GL_BUFFER, name, label);
        return true;
    }
};

// Runtime mesh maps use the decoder's portable RGBA fallback. They belong
// to the same generation as the VAO and never require I/O during submission.
bool valid_map(const StaticTextureBinding& binding) {
    if (!binding.texture)
        return true;
    const auto& texture = *binding.texture;
    const bool hdr =
        texture.storage == StaticStorage::Rgba16f && texture.encoding == StaticEncoding::Linear;
    const bool srgb =
        texture.storage == StaticStorage::Rgba8 && texture.encoding == StaticEncoding::Srgb;
    if ((!hdr && !srgb) || texture.mips.empty() || texture.mips.size() > 15)
        return false;
    auto width = texture.mips.front().width;
    auto height = texture.mips.front().height;
    if (!width || !height || width > 16384 || height > 16384)
        return false;
    for (const auto& mip : texture.mips) {
        if (mip.width != width || mip.height != height ||
            mip.rgba8.size() != (hdr ? 8ull : 4ull) * width * height)
            return false;
        width = std::max(1u, width / 2);
        height = std::max(1u, height / 2);
    }
    const auto& sampler = binding.sampler;
    const auto wrap = [](GLuint mode) {
        return mode == GL_REPEAT || mode == GL_CLAMP_TO_EDGE || mode == GL_MIRRORED_REPEAT;
    };
    return wrap(sampler.wrap_s) && wrap(sampler.wrap_t) &&
           (sampler.mag_filter == GL_NEAREST || sampler.mag_filter == GL_LINEAR) &&
           (sampler.min_filter == GL_NEAREST || sampler.min_filter == GL_LINEAR ||
            (sampler.min_filter >= GL_NEAREST_MIPMAP_NEAREST &&
             sampler.min_filter <= GL_LINEAR_MIPMAP_LINEAR));
}
bool upload_map(const StaticTextureBinding& binding, GLuint& name, const char* label) {
    return !binding.texture ||
           Gl::UploadSampledTexture(*binding.texture, binding.sampler, name, label);
}

struct Geometry {
    GLuint vao = 0;
    bool borrowed = false;
    Buffer vertices, indices, wind, morph;
    GLuint base = 0, emission = 0;
    u32 vertex_count = 0, index_count = 0;
    u32 min_index = 0, max_index = 0;

    ~Geometry() {
        // Delete the view before releasing either store.
        if (vao && !borrowed)
            glDeleteVertexArrays(1, &vao);
        if (base)
            glDeleteTextures(1, &base);
        if (emission)
            glDeleteTextures(1, &emission);
    }
};

struct Commands {
    Buffer buffer;
    GeometryHandle geometry;
    SceneIndexing indexing;
    std::size_t bytes;
};

auto& geometries() {
    static thread_local ResourcePool<ResourceKind::Geometry, Geometry> pool;
    return pool;
}
auto& commands() {
    static thread_local ResourcePool<ResourceKind::Buffer, Commands> pool;
    return pool;
}

GeometryHandle create_geometry(u32 count,
                               std::span<const std::byte> data,
                               GLsizei stride,
                               std::span<const u32> indices,
                               std::span<const Authoring::WindWeights> wind = {},
                               std::span<const luminumbra::animation::MorphDelta> morph = {},
                               const MeshMaps* maps = nullptr) {
    if (!wind.empty() && wind.size() != count)
        return {};
    if (!count || count > max_count || indices.size() > max_count)
        return {};
    if (morph.size() % count || morph.size() / count > luminumbra::animation::kMaxSkinMorphs)
        return {};
    if (maps && (!valid_map(maps->base) || !valid_map(maps->emission)))
        return {};
    auto record = std::make_unique<Geometry>();
    record->vertex_count = count;
    record->index_count = static_cast<u32>(indices.size());
    if (!indices.empty()) {
        const auto [low, high] = std::minmax_element(indices.begin(), indices.end());
        if (*high >= count)
            return {};
        record->min_index = *low;
        record->max_index = *high;
    }
    if (auto* device = PassResources::current())
        return device->create_scene_mesh(
            {.vertices = count,
             .data = data,
             .skinned = stride == sizeof(SkinnedVertex),
             .indices = indices,
             .wind = wind,
             .morph = morph,
             .base = maps && maps->base.texture ? &maps->base : nullptr,
             .emission = maps && maps->emission.texture ? &maps->emission : nullptr});
    if (maps && (maps->base.texture || maps->emission.texture)) {
        Gl::TextureUnpack unpack;
        if (!upload_map(maps->base, record->base, "static_mesh.base_color") ||
            !upload_map(maps->emission, record->emission, "static_mesh.emissive"))
            return {};
    }
    glCreateVertexArrays(1, &record->vao);
    const auto vao = record->vao;
    if (!vao)
        return {};
    Gl::label_gl_object(GL_VERTEX_ARRAY, record->vao, "mesh.vao");
    if (!data.empty()) {
        if (!wind.empty() && !record->wind.upload(std::as_bytes(wind), "mesh.wind"))
            return {};
        if (!record->vertices.upload(data, "mesh.vbo") ||
            (!indices.empty() && !record->indices.upload(std::as_bytes(indices), "mesh.ebo")))
            return {};
        if (!morph.empty()) {
            using luminumbra::animation::MorphDelta;
            if (!record->morph.upload(std::as_bytes(morph), "mesh.morph"))
                return {};
            const auto targets = static_cast<GLuint>(morph.size() / count);
            for (GLuint t = 0; t < targets; ++t) {
                const auto offset = static_cast<GLintptr>(size_t(t) * count * sizeof(MorphDelta));
                glVertexArrayVertexBuffer(
                    vao, 5 + t, record->morph.name, offset, sizeof(MorphDelta));
                for (const GLuint location : {5 + t, 9 + t}) {
                    constexpr auto normalOffset = static_cast<GLuint>(offsetof(MorphDelta, normal));
                    glEnableVertexArrayAttrib(vao, location);
                    glVertexArrayAttribBinding(vao, location, 5 + t);
                    glVertexArrayAttribFormat(vao,
                                              location,
                                              3,
                                              GL_FLOAT,
                                              GL_FALSE,
                                              location == 5 + t ? 0u : normalOffset);
                }
            }
        }
        // Retain independent attribute bindings and the legacy exit state.
        glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, record->vertices.name);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, record->indices.name);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, nullptr);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1,
                              3,
                              GL_FLOAT,
                              GL_FALSE,
                              stride,
                              reinterpret_cast<const void*>(offsetof(Vertex, norm)));
        glEnableVertexAttribArray(2);
        glVertexAttribPointer(
            2, 2, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<const void*>(offsetof(Vertex, uv)));
        if (!wind.empty()) {
            glBindBuffer(GL_ARRAY_BUFFER, record->wind.name);
            glEnableVertexAttribArray(8);
            glVertexAttribPointer(
                8, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(Authoring::WindWeights), nullptr);
            glBindBuffer(GL_ARRAY_BUFFER, record->vertices.name);
        }
        if (stride == sizeof(SkinnedVertex)) {
            glEnableVertexAttribArray(3);
            glVertexAttribIPointer(3,
                                   4,
                                   GL_UNSIGNED_BYTE,
                                   stride,
                                   reinterpret_cast<const void*>(offsetof(SkinnedVertex, joints)));
            glEnableVertexAttribArray(4);
            glVertexAttribPointer(4,
                                  4,
                                  GL_UNSIGNED_BYTE,
                                  GL_TRUE,
                                  stride,
                                  reinterpret_cast<const void*>(offsetof(SkinnedVertex, weights)));
        }
        glBindVertexArray(0);
    }
    return geometries().insert(vao, std::move(record));
}

bool valid_count(u32 count, u32 instances, u32 base) {
    return count && count <= max_count && instances && instances <= max_count &&
           instances - 1 <= std::numeric_limits<u32>::max() - base;
}
bool valid(const Geometry& g, ArrayRange r) {
    return valid_count(r.count, r.instances, r.base_instance) && r.first <= g.vertex_count &&
           r.count <= g.vertex_count - r.first;
}
bool valid(const Geometry& g, IndexedRange r) {
    // Use the index bounds captured at upload, without a per-draw scan.
    return valid_count(r.count, r.instances, r.base_instance) && r.first_index <= g.index_count &&
           r.count <= g.index_count - r.first_index &&
           static_cast<std::int64_t>(g.min_index) + r.base_vertex >= 0 &&
           static_cast<std::int64_t>(g.max_index) + r.base_vertex < g.vertex_count;
}

template<class Range>
BufferHandle
create_commands(GeometryHandle geometry, std::span<const Range> ranges, SceneIndexing indexing) {
    if (auto* device = PassResources::current())
        return device->create_commands(geometry, ranges);
    const auto* g = geometries().find(geometry);
    if (!g || ranges.empty() || ranges.size() > max_count)
        return {};
    for (auto range : ranges)
        if (!valid(*g, range))
            return {};
    auto record = std::make_unique<Commands>();
    record->geometry = geometry;
    record->indexing = indexing;
    record->bytes = ranges.size_bytes();
    if (!record->buffer.upload(std::as_bytes(ranges), "scene.commands"))
        return {};
    const auto name = record->buffer.name;
    return commands().insert(name, std::move(record));
}

void retire(GeometryHandle handle) {
    if (auto* device = PassResources::owner(handle))
        device->release(handle);
    else
        geometries().retire(handle);
}
void retire(BufferHandle handle) {
    if (auto* device = PassResources::owner(handle))
        device->release(handle);
    else
        commands().retire(handle);
}

GLuint resolve_indirect(GeometryHandle geometry, IndirectRange range) {
    const auto* record = commands().find(range.commands);
    if (!record || record->geometry != geometry || record->indexing != range.indexing ||
        !range.draws || range.draws > max_count)
        return 0;
    const auto size =
        range.indexing == SceneIndexing::Arrays ? sizeof(ArrayRange) : sizeof(IndexedRange);
    const auto stride = range.stride ? range.stride : size;
    // Even a padded selection must start each draw at a validated record.
    if (stride > max_count || stride % size || range.offset % size ||
        range.offset > record->bytes - size ||
        range.draws - 1 > (record->bytes - size - range.offset) / stride)
        return 0;
    return record->buffer.name;
}

void issue(GLenum mode, ArrayRange range, bool stage) {
    if (stage && range.instances == 1 && !range.base_instance) {
        AttributedGl::Submit(
            glDrawArrays, mode, static_cast<GLint>(range.first), static_cast<GLsizei>(range.count));
        return;
    }
    AttributedGl::Submit(glDrawArraysInstancedBaseInstance,
                         mode,
                         static_cast<GLint>(range.first),
                         static_cast<GLsizei>(range.count),
                         static_cast<GLsizei>(range.instances),
                         range.base_instance);
}
void issue(GLenum mode, IndexedRange range, bool stage) {
    const auto offset = static_cast<std::uintptr_t>(range.first_index) * sizeof(u32);
    if (stage && range.instances == 1 && !range.base_instance && !range.base_vertex) {
        AttributedGl::Submit(glDrawElements,
                             mode,
                             static_cast<GLsizei>(range.count),
                             GLenum{GL_UNSIGNED_INT},
                             reinterpret_cast<const void*>(offset));
        return;
    }
    AttributedGl::Submit(glDrawElementsInstancedBaseVertexBaseInstance,
                         mode,
                         static_cast<GLsizei>(range.count),
                         GLenum{GL_UNSIGNED_INT},
                         reinterpret_cast<const void*>(offset),
                         static_cast<GLsizei>(range.instances),
                         range.base_vertex,
                         range.base_instance);
}
void issue(GLenum mode, IndirectRange range, bool) {
    const auto* offset = reinterpret_cast<const void*>(range.offset);
    const auto count = static_cast<GLsizei>(range.draws);
    const auto stride = static_cast<GLsizei>(range.stride);
    if (range.indexing == SceneIndexing::Indexed)
        AttributedGl::Submit(
            glMultiDrawElementsIndirect, mode, GLenum{GL_UNSIGNED_INT}, offset, count, stride);
    else
        AttributedGl::Submit(glMultiDrawArraysIndirect, mode, offset, count, stride);
}

// Validate borrowed attachments without binding a target or changing its draw
// buffers. Comparing native identities catches aliases imported under two keys.
bool attachment(GLuint fbo,
                GLenum point,
                Extent extent,
                std::span<const Gl::TextureBinding> inputs,
                SceneColor output = SceneColor::Float) {
    auto property = [&](GLenum key) {
        GLint value = 0;
        glGetNamedFramebufferAttachmentParameteriv(fbo, point, key, &value);
        return value;
    };
    const auto type = property(GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE);
    if (type != GL_TEXTURE && type != GL_RENDERBUFFER)
        return false;
    if (point != GL_DEPTH_ATTACHMENT) {
        const auto component = property(GL_FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE);
        const auto actual = component == GL_UNSIGNED_INT ? SceneColor::Uint
                            : component == GL_INT        ? SceneColor::Int
                                                         : SceneColor::Float;
        if (actual != output)
            return false;
    }
    const auto name = static_cast<GLuint>(property(GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME));
    GLint width = 0, height = 0;
    if (type == GL_TEXTURE) {
        for (const auto& input : inputs)
            if (input.image == name)
                return false;
        const auto level = property(GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL);
        glGetTextureLevelParameteriv(name, level, GL_TEXTURE_WIDTH, &width);
        glGetTextureLevelParameteriv(name, level, GL_TEXTURE_HEIGHT, &height);
    } else {
        glGetNamedRenderbufferParameteriv(name, GL_RENDERBUFFER_WIDTH, &width);
        glGetNamedRenderbufferParameteriv(name, GL_RENDERBUFFER_HEIGHT, &height);
    }
    return width >= static_cast<GLint>(extent.width) && height >= static_cast<GLint>(extent.height);
}

// The pipeline owns the state of both G-buffer continuations. A standalone
// single-color albedo host supplies its own raster policy.
bool stage_raster(const SceneDraw& draw) {
    if (draw.target.colors.size() == 1 && !draw.target.first_color)
        return true;
    if (glIsEnabled(GL_CULL_FACE))
        return false;
    if (draw.raster.blend == SceneBlend::SourceAlphaAdditive ||
        draw.raster.blend == SceneBlend::SourceAlpha) {
        const GLint destination =
            draw.raster.blend == SceneBlend::SourceAlpha ? GL_ONE_MINUS_SRC_ALPHA : GL_ONE;
        GLint src = 0, dst = 0, equation = 0;
        glGetIntegerv(GL_BLEND_SRC_RGB, &src);
        glGetIntegerv(GL_BLEND_DST_RGB, &dst);
        glGetIntegerv(GL_BLEND_EQUATION_RGB, &equation);
        return !glIsEnabled(GL_DEPTH_TEST) && glIsEnabled(GL_BLEND) && equation == GL_FUNC_ADD &&
               src == GL_SRC_ALPHA && dst == destination;
    }
    if (glIsEnabled(GL_BLEND))
        return false;
    if (draw.raster.depth == DepthTest::Disabled)
        return !glIsEnabled(GL_DEPTH_TEST);
    GLint depth = 0, mask = 0;
    glGetIntegerv(GL_DEPTH_FUNC, &depth);
    glGetIntegerv(GL_DEPTH_WRITEMASK, &mask);
    return glIsEnabled(GL_DEPTH_TEST) && depth == GL_GREATER && mask == GL_TRUE;
}

constexpr u32 max_colors = 8;
bool resolve_target(const SceneDraw& d, std::span<const Gl::TextureBinding> inputs, GLuint& fbo) {
    const auto& target = d.target;
    const auto extent = target.extent;
    const bool stage = target.destination == SceneDestination::InheritedStage;
    if ((!stage && (target.first_color || target.diagnostic_ids)) ||
        target.first_color >= max_colors ||
        target.colors.size() > max_colors - target.first_color ||
        (target.diagnostic_ids && target.first_color + target.colors.size() > 6))
        return false;
    if (!extent.width || !extent.height || extent.width > max_count || extent.height > max_count ||
        (target.colors.empty() && d.raster.depth == DepthTest::Disabled) ||
        (d.raster.blend == SceneBlend::AccumulateAndReveal && target.colors.size() != 2))
        return false;
    if (target.destination == SceneDestination::Window)
        return !target.framebuffer && target.colors.size() == 1 &&
               target.colors.front() == SceneColor::Float;
    fbo = Gl::Resources::name(d.resources, target.framebuffer);
    if (!fbo || !glIsFramebuffer(fbo) ||
        glCheckNamedFramebufferStatus(fbo, GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return false;
    if (stage && !stage_raster(d))
        return false;
    if (stage || target.destination == SceneDestination::Inherited) {
        GLint current = 0;
        std::array<GLint, 4> viewport{};
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &current);
        glGetIntegerv(GL_VIEWPORT, viewport.data());
        if (static_cast<GLuint>(current) != fbo || viewport[0] || viewport[1] ||
            viewport[2] != static_cast<GLint>(extent.width) ||
            viewport[3] != static_cast<GLint>(extent.height))
            return false;
        GLint slots = 0;
        glGetIntegerv(GL_MAX_DRAW_BUFFERS, &slots);
        for (u32 i = 0; i < static_cast<u32>(slots); ++i) {
            GLint selected = 0;
            glGetIntegerv(GL_DRAW_BUFFER0 + i, &selected);
            const GLenum expected = i < target.colors.size()
                                        ? GL_COLOR_ATTACHMENT0 + target.first_color + i
                                    : i == 6 && target.diagnostic_ids ? GL_COLOR_ATTACHMENT6
                                                                      : GL_NONE;
            if (static_cast<GLenum>(selected) != expected)
                return false;
        }
    } else if (target.destination != SceneDestination::Offscreen)
        return false;
    for (u32 i = 0; i < target.colors.size(); ++i)
        if (!attachment(fbo,
                        GL_COLOR_ATTACHMENT0 + target.first_color + i,
                        extent,
                        inputs,
                        target.colors[i]))
            return false;
    if (target.diagnostic_ids &&
        !attachment(fbo, GL_COLOR_ATTACHMENT6, extent, inputs, SceneColor::Uint))
        return false;
    return d.raster.depth == DepthTest::Disabled ||
           attachment(fbo, GL_DEPTH_ATTACHMENT, extent, inputs);
}

constexpr std::array<GLenum, 4> primitives{GL_TRIANGLES, GL_TRIANGLE_STRIP, GL_LINES, GL_POINTS};
constexpr std::array<GLenum, 5> depth_functions{GL_NONE, GL_LESS, GL_GREATER, GL_GEQUAL, GL_ALWAYS};

void apply_raster(const SceneRaster& state) {
    if (state.depth == DepthTest::Disabled) {
        glDisable(GL_DEPTH_TEST);
    } else {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(depth_functions[static_cast<std::size_t>(state.depth)]);
    }
    glDepthMask(state.depth_write ? GL_TRUE : GL_FALSE);
    if (state.cull == Cull::None) {
        glDisable(GL_CULL_FACE);
    } else {
        glEnable(GL_CULL_FACE);
        glCullFace(state.cull == Cull::Back ? GL_BACK : GL_FRONT);
    }
    if (state.blend == SceneBlend::Disabled) {
        glDisable(GL_BLEND);
        return;
    }
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    if (state.blend == SceneBlend::AccumulateAndReveal) {
        glBlendFunci(0, GL_ONE, GL_ONE);
        glBlendFunci(1, GL_ZERO, GL_ONE_MINUS_SRC_ALPHA);
    } else {
        glBlendFunc(state.blend == SceneBlend::Additive ? GL_ONE : GL_SRC_ALPHA,
                    state.blend == SceneBlend::SourceAlpha ? GL_ONE_MINUS_SRC_ALPHA : GL_ONE);
    }
}

} // namespace

TargetHandle Gl::Resources::inherited_target(RenderResourceRegistry& registry,
                                             const RenderResourceRegistry* pipeline) {
    GLint framebuffer = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
    const auto current = static_cast<GLuint>(framebuffer);
    if (!current)
        return {};
    if (pipeline) {
        const auto target = pipeline->fbo("gbuffer_fbo");
        if (name(*pipeline, target) != current)
            return {};
        if (&registry == pipeline)
            return target;
    }
    return import_target(registry, "inherited", current);
}

// Validate the caller's routing before even a diagnostic attachment can alter it.
bool Gl::validate_stage(const SceneDraw& draw) {
    GLuint fbo = 0;
    std::array<TextureBinding, 3> inputs{};
    if (draw.textures.size() > inputs.size())
        return false;
    for (std::size_t i = 0; i < draw.textures.size(); ++i) {
        const auto& t = draw.textures[i];
        inputs[i].image = Resources::sampled_name(draw.resources, t.texture, t.dimension);
        if (!inputs[i].image && !t.allow_unbound)
            return false;
    }
    return resolve_target(draw, std::span(inputs).first(draw.textures.size()), fbo);
}

Gl::MeshNames Gl::Resources::mesh_names(GeometryHandle handle) {
    const auto* g = geometries().find(handle);
    return g ? MeshNames{g->vao,
                         g->vertices.name,
                         g->indices.name,
                         g->wind.name,
                         g->base,
                         g->emission,
                         g->vertex_count,
                         g->index_count}
             : MeshNames{};
}

SceneGeometry Gl::Resources::borrow_indexed(u32 vao, u32 vertices, u32 indices) {
    if (!vao || !vertices || !indices || vertices > max_count || indices > max_count)
        return {};
    auto record = std::make_unique<Geometry>();
    record->vao = vao;
    record->borrowed = true;
    record->vertex_count = vertices;
    record->index_count = indices;
    record->max_index = vertices - 1;
    return SceneGeometry(geometries().insert(vao, std::move(record)));
}

SceneGeometry Gl::Resources::adopt(GeometryHandle mesh) {
    return SceneGeometry(mesh);
}

SceneGeometry::~SceneGeometry() {
    if (handle_)
        retire(handle_);
}
SceneGeometry& SceneGeometry::operator=(SceneGeometry&& other) noexcept {
    if (this != &other) {
        retire(handle_);
        handle_ = std::exchange(other.handle_, {});
    }
    return *this;
}
SceneGeometry SceneGeometry::upload(std::span<const Vertex> vertices,
                                    std::span<const u32> indices,
                                    std::span<const Authoring::WindWeights> wind,
                                    const MeshMaps* maps) {
    if (vertices.size() > max_count)
        return {};
    return SceneGeometry(create_geometry(static_cast<u32>(vertices.size()),
                                         std::as_bytes(vertices),
                                         sizeof(Vertex),
                                         indices,
                                         wind,
                                         {},
                                         maps));
}
SceneGeometry SceneGeometry::upload(std::span<const SkinnedVertex> vertices,
                                    u32 joint_count,
                                    std::span<const u32> indices,
                                    std::span<const luminumbra::animation::MorphDelta> morph) {
    if (vertices.size() > max_count)
        return {};
    for (const auto& vertex : vertices) {
        unsigned weight = 0;
        for (std::size_t lane = 0; lane < 4; ++lane) {
            if (vertex.joints[lane] >= joint_count)
                return {};
            weight += vertex.weights[lane];
        }
        if (weight != 255)
            return {};
    }
    return SceneGeometry(create_geometry(static_cast<u32>(vertices.size()),
                                         std::as_bytes(vertices),
                                         sizeof(SkinnedVertex),
                                         indices,
                                         {},
                                         morph));
}
SceneGeometry SceneGeometry::generated(u32 vertices) {
    return SceneGeometry(create_geometry(vertices, {}, 0, {}));
}

SceneCommands::~SceneCommands() {
    if (handle_)
        retire(handle_);
}
SceneCommands& SceneCommands::operator=(SceneCommands&& other) noexcept {
    if (this != &other) {
        retire(handle_);
        handle_ = std::exchange(other.handle_, {});
    }
    return *this;
}
SceneCommands SceneCommands::upload(GeometryHandle g, std::span<const ArrayRange> ranges) {
    return SceneCommands(create_commands(g, ranges, SceneIndexing::Arrays));
}
SceneCommands SceneCommands::upload(GeometryHandle g, std::span<const IndexedRange> ranges) {
    return SceneCommands(create_commands(g, ranges, SceneIndexing::Indexed));
}

bool Gl::draw_scene(const SceneDraw& d, std::span<const TextureBinding> inputs) {
    const auto* geometry = geometries().find(d.geometry);
    const auto primitive = static_cast<std::size_t>(d.raster.topology);
    if (!geometry || primitive >= primitives.size() ||
        static_cast<std::size_t>(d.raster.depth) >= depth_functions.size() ||
        static_cast<unsigned>(d.raster.cull) > static_cast<unsigned>(Cull::Front) ||
        static_cast<unsigned>(d.raster.blend) >
            static_cast<unsigned>(SceneBlend::AccumulateAndReveal) ||
        (d.binding_exit != BindingExit::Keep && d.binding_exit != BindingExit::Unbind))
        return false;
    GLuint indirect = 0;
    if (const auto* range = std::get_if<IndirectRange>(&d.range)) {
        indirect = resolve_indirect(d.geometry, *range);
        if (!indirect)
            return false;
    } else if (const auto* arrays = std::get_if<ArrayRange>(&d.range)) {
        if (!valid(*geometry, *arrays))
            return false;
    } else if (!valid(*geometry, std::get<IndexedRange>(d.range)))
        return false;
    GLuint fbo = 0;
    if (!resolve_target(d, inputs, fbo))
        return false;

    const bool stage = d.target.destination == SceneDestination::InheritedStage;
    if (!stage && d.target.destination != SceneDestination::Inherited) {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
        if (fbo) {
            std::array<GLenum, max_colors> outputs{};
            for (u32 i = 0; i < d.target.colors.size(); ++i)
                outputs[i] = GL_COLOR_ATTACHMENT0 + i;
            PreserveReplayObject(ReplayObjectKind::Framebuffer, fbo);
            glDrawBuffers(static_cast<GLsizei>(d.target.colors.size()), outputs.data());
        }
        glViewport(0,
                   0,
                   static_cast<GLsizei>(d.target.extent.width),
                   static_cast<GLsizei>(d.target.extent.height));
    }
    if (!stage)
        apply_raster(d.raster);
    bind_program(d.program, d.preserve_for_replay);
    const auto sample = [&](std::size_t i) {
        const auto& b = inputs[i];
        glActiveTexture(GL_TEXTURE0 + b.unit);
        glBindTexture(b.target, b.image);
        set_uniform(d.program, d.textures[i].name, static_cast<int>(b.unit));
    };
    if (stage && !inputs.empty()) {
        // The last (highest) binding remains active in pipeline-owned stages.
        const auto last = std::ranges::max_element(inputs, {}, &TextureBinding::unit);
        for (std::size_t i = 0; i < inputs.size(); ++i)
            if (&inputs[i] != &*last)
                sample(i);
        sample(static_cast<std::size_t>(last - inputs.begin()));
    } else {
        for (std::size_t i = 0; i < inputs.size(); ++i)
            sample(i);
    }
    for (const auto& p : d.parameters)
        std::visit([&](const auto& v) { set_uniform(d.program, p.name, v); }, p.value);
    d.write(d.program);
    glBindVertexArray(geometry->vao);
    if (indirect)
        glBindBuffer(GL_DRAW_INDIRECT_BUFFER, indirect);
    std::visit([&](auto range) { issue(primitives[primitive], range, stage); }, d.range);
    if (indirect)
        glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
    glBindVertexArray(0);
    if (d.binding_exit == BindingExit::Unbind)
        for (const auto& b : inputs) {
            glActiveTexture(GL_TEXTURE0 + b.unit);
            glBindTexture(b.target, 0);
        }
    if (!stage)
        glActiveTexture(GL_TEXTURE0);
    return true;
}

} // namespace Luminumbra::Rendering::Rhi
