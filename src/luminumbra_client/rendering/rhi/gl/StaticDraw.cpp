#include "../StaticStore.h"

#include "../../AttributedGl.h"
#include "../../GBuffer.h"
#include "../../passes/PassUniformLocations.h"
#include "../../passes/StaticDrawPass.h"
#include "../Program.h"
#include "../RasterState.h"
#include "KitTexture.h"
#include "LegacyLabels.h"
#include "LegacyResources.h"
#include "Resources.h"

#include <array>
#include <glad/glad.h>
#include <glm/gtc/type_ptr.hpp>
#include <luminumbra/rendering/RenderView.h>
#include <luminumbra/rendering/StaticScene.h>
#include <stdexcept>
#include <vector>

namespace Luminumbra::Rendering::Rhi {
HistoryClass history_class(const StaticDraw& draw) {
    return draw.material && draw.material->alpha_mode == StaticAlphaMode::Blend
               ? StaticGlass::history_class
               : StaticBatch::history_class;
}

namespace {
using namespace StaticScenes;

// Reject a retired, incomplete or misdirected target before any state changes.
bool valid_target(const StaticBatch& batch, bool diagnostic) {
    const auto& target = batch.target;
    const auto fbo = Gl::Resources::name(target.owner, target.target);
    if (!fbo || !glIsFramebuffer(fbo) ||
        glCheckNamedFramebufferStatus(fbo, GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE ||
        (batch.caller && batch.caller->draw_framebuffer != fbo))
        return false;
    const auto& view = batch.view.description();
    const auto property = [&](GLenum point, GLenum key) {
        GLint value = 0;
        glGetNamedFramebufferAttachmentParameteriv(fbo, point, key, &value);
        return static_cast<GLuint>(value);
    };
    const auto matches = [&](GLenum point, GLuint texture, GLenum format) {
        if (!texture || property(point, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE) != GL_TEXTURE ||
            property(point, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME) != texture ||
            property(point, GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL) != 0)
            return false;
        GLint kind = 0;
        glGetTextureParameteriv(texture, GL_TEXTURE_TARGET, &kind);
        if (kind != GL_TEXTURE_2D)
            return false;
        const auto level = [&](GLenum key) {
            GLint value = 0;
            glGetTextureLevelParameteriv(texture, 0, key, &value);
            return static_cast<GLuint>(value);
        };
        return level(GL_TEXTURE_INTERNAL_FORMAT) == format &&
               level(GL_TEXTURE_WIDTH) == view.width && level(GL_TEXTURE_HEIGHT) == view.height;
    };
    if (diagnostic &&
        !matches(GL_COLOR_ATTACHMENT6,
                 property(GL_COLOR_ATTACHMENT6, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME),
                 GL_RGBA32UI))
        return false;
    const auto image = [&](TextureHandle handle) {
        return Gl::Resources::name(target.owner, handle);
    };
    // Only these same-format pairs could alias each other. All sampled
    // textures are private to this pass and never exported as targets.
    return image(target.normal()) != image(target.albedo()) &&
           image(target.material()) != image(target.motion()) &&
           matches(GL_COLOR_ATTACHMENT0, image(target.position()), GL_RGB32F) &&
           matches(GL_COLOR_ATTACHMENT1, image(target.normal()), GL_RGBA8) &&
           matches(GL_COLOR_ATTACHMENT2, image(target.albedo()), GL_RGBA8) &&
           matches(GL_COLOR_ATTACHMENT3, image(target.material()), GL_RG16F) &&
           matches(GL_COLOR_ATTACHMENT4, image(target.motion()), GL_RG16F) &&
           matches(GL_COLOR_ATTACHMENT5, image(target.authored()), GL_RGBA16F) &&
           matches(GL_DEPTH_ATTACHMENT, image(target.depth()), GL_DEPTH_COMPONENT32F);
}

bool valid_program(GLuint program, bool diagnostic) {
    constexpr std::array<const char*, 6> outputs{"gPosition",
                                                 "gNormalMaterial",
                                                 "gAlbedoRoughness",
                                                 "gMetallicAO",
                                                 "gMotionVector",
                                                 "gAuthoredSurface"};
    for (std::size_t i = 0; i < outputs.size(); ++i)
        if (glGetFragDataLocation(program, outputs[i]) != static_cast<GLint>(i))
            return false;
    if (glGetFragDataLocation(program, "gDiagnosticIds") != (diagnostic ? 6 : -1))
        return false;
    const auto matches = [&](const char* name, GLint expected) {
        const auto index = glGetProgramResourceIndex(program, GL_UNIFORM, name);
        if (index == GL_INVALID_INDEX)
            return false;
        constexpr GLenum property = GL_TYPE;
        GLint type = 0;
        glGetProgramResourceiv(program, GL_UNIFORM, index, 1, &property, 1, nullptr, &type);
        return type == expected;
    };
    for (const auto* name : sampler_names)
        if (!matches(name, GL_SAMPLER_2D))
            return false;
    return matches("u_propVariation", GL_FLOAT_VEC3) && matches("u_hasWearBake", GL_BOOL) &&
           matches("u_propStory", GL_FLOAT_VEC3) && matches("u_propMarks", GL_FLOAT_VEC4);
}

constexpr GLuint base_unit = 5, data_unit = 6;
struct GlState {
    GLint program{}, vao{}, front_face{}, active{}, array_buffer{};
    GLboolean blend{}, framebuffer_srgb{};
    RasterState raster;
    GLuint draw_framebuffer{};
    Gl::TextureUnpack unpack;
    std::array<GLint, 6> textures{};
    std::array<GLint, data_unit + 1> samplers{};
    GLint library_base{}, library_data{};
    explicit GlState(const StaticCallerState* known_caller) {
        if (known_caller) {
            raster = RasterState::QueryWithKnownDepth(known_caller->depth);
            draw_framebuffer = known_caller->draw_framebuffer;
        } else {
            // Installed preview hosts enter with arbitrary depth/target state.
            raster = RasterState::QueryExternal();
            GLint framebuffer = 0;
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
            draw_framebuffer = static_cast<GLuint>(framebuffer);
        }
        Require(raster.valid(), "Invalid static caller state");
        // These bindings remain unknown after the preceding mesh subpasses,
        // including lazy uploads and diagnostic shader selection.
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &array_buffer);
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
        glGetIntegerv(GL_FRONT_FACE, &front_face);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        blend = glIsEnabled(GL_BLEND);
        framebuffer_srgb = glIsEnabled(GL_FRAMEBUFFER_SRGB);
        glGetIntegeri_v(GL_TEXTURE_BINDING_2D_ARRAY, base_unit, &library_base);
        glGetIntegeri_v(GL_TEXTURE_BINDING_2D_ARRAY, data_unit, &library_data);
        for (GLuint i = 0; i < samplers.size(); ++i)
            glGetIntegeri_v(GL_SAMPLER_BINDING, i, &samplers[i]);
        for (GLuint i = 0; i < textures.size(); ++i) {
            glActiveTexture(GL_TEXTURE0 + i);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &textures[i]);
        }
    }
    ~GlState() {
        glActiveTexture(GL_TEXTURE0 + base_unit);
        glBindTexture(GL_TEXTURE_2D_ARRAY, static_cast<GLuint>(library_base));
        glActiveTexture(GL_TEXTURE0 + data_unit);
        glBindTexture(GL_TEXTURE_2D_ARRAY, static_cast<GLuint>(library_data));
        for (GLuint i = 0; i < samplers.size(); ++i)
            glBindSampler(i, static_cast<GLuint>(samplers[i]));
        for (GLuint i = 0; i < textures.size(); ++i) {
            glActiveTexture(GL_TEXTURE0 + i);
            glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(textures[i]));
        }
        glActiveTexture(static_cast<GLenum>(active));
        AttributedGl::UseProgram(glUseProgram, static_cast<GLuint>(program));
        glBindVertexArray(static_cast<GLuint>(vao));
        glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(array_buffer));
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_framebuffer);
        raster.Restore();
        glFrontFace(static_cast<GLenum>(front_face));
        if (blend)
            glEnable(GL_BLEND);
        else
            glDisable(GL_BLEND);
        if (framebuffer_srgb)
            glEnable(GL_FRAMEBUFFER_SRGB);
        else
            glDisable(GL_FRAMEBUFFER_SRGB);
    }
};
struct MeshObject : MeshEntry {
    GLuint vao = 0, vbo = 0, ebo = 0, wear_vbo = 0;
    GLsizei count = 0;
    ~MeshObject() {
        if (vao)
            glDeleteVertexArrays(1, &vao);
        if (vbo)
            glDeleteBuffers(1, &vbo);
        if (ebo)
            glDeleteBuffers(1, &ebo);
        if (wear_vbo)
            glDeleteBuffers(1, &wear_vbo);
    }
};

struct TextureObject : TextureEntry {
    GLuint name = 0;
    ~TextureObject() {
        if (name)
            glDeleteTextures(1, &name);
    }
    bool empty() const {
        return !name;
    }
    void swap_images(TextureObject& other) {
        std::swap(name, other.name);
    }
};

struct LibraryObject : LibraryEntry {
    GLuint base = 0, data = 0;
    ~LibraryObject() {
        if (base)
            glDeleteTextures(1, &base);
        if (data)
            glDeleteTextures(1, &data);
    }
    bool empty() const {
        return !base;
    }
    void swap_images(LibraryObject& other) {
        std::swap(base, other.base);
        std::swap(data, other.data);
    }

    void upload_array(GLuint& name,
                      GLenum format,
                      GLsizei layers,
                      const std::uint8_t* pixels,
                      const char* label) const {
        const auto edge = static_cast<GLsizei>(source->edge >> first);
        const auto levels =
            static_cast<GLsizei>(static_cast<unsigned>(std::bit_width(source->edge)) - first);
        std::vector<std::uint8_t> reduced;
        if (first) {
            reduced = reduced_library(*source, static_cast<std::size_t>(layers), first, pixels);
            pixels = reduced.data();
        }
        glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &name);
        Gl::label_gl_object(GL_TEXTURE, name, label);
        glTextureStorage3D(name, levels, format, edge, edge, layers);
        glTextureSubImage3D(
            name, 0, 0, 0, 0, edge, edge, layers, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        glGenerateTextureMipmap(name);
        glTextureParameteri(name, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        Require(name && glGetError() == GL_NO_ERROR, "Static material library upload failed");
    }

    void upload() {
        const auto entries = static_cast<GLsizei>(source->entries);
        upload_array(base,
                     GL_SRGB8_ALPHA8,
                     entries,
                     source->base_srgb8_alpha8.data(),
                     "static_draw_pass.material_library.base");
        upload_array(data,
                     GL_RGBA8,
                     2 * entries,
                     source->data_rgba8.data(),
                     "static_draw_pass.material_library.data");
    }
};

struct SamplerObject : Residency {
    GLuint name = 0;
    ~SamplerObject() {
        if (name)
            glDeleteSamplers(1, &name);
    }
};

struct GlObjects {
    using Mesh = MeshObject;
    using Texture = TextureObject;
    using Library = LibraryObject;
    using Sampler = SamplerObject;
};
using GlStore = Store<GlObjects>;

void upload_mesh(MeshObject& result) {
    const auto& mesh = result.source;
    result.count = static_cast<GLsizei>(mesh->indices.size());
    glGenVertexArrays(1, &result.vao);
    glBindVertexArray(result.vao);
    Gl::label_gl_object(GL_VERTEX_ARRAY, result.vao, "static_draw_pass.result.vao");
    glGenBuffers(1, &result.vbo);
    glBindBuffer(GL_ARRAY_BUFFER, result.vbo);
    Gl::label_gl_object(GL_BUFFER, result.vbo, "static_draw_pass.result.vbo");
    glBufferData(GL_ARRAY_BUFFER,
                 static_cast<GLsizeiptr>(mesh->vertices.size() * sizeof(StaticVertex)),
                 mesh->vertices.data(),
                 GL_STATIC_DRAW);
    glGenBuffers(1, &result.ebo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, result.ebo);
    Gl::label_gl_object(GL_BUFFER, result.ebo, "static_draw_pass.result.ebo");
    glBufferData(GL_ELEMENT_ARRAY_BUFFER,
                 static_cast<GLsizeiptr>(mesh->indices.size() * sizeof(std::uint32_t)),
                 mesh->indices.data(),
                 GL_STATIC_DRAW);
    static_assert(sizeof(StaticVertex) == 32 && offsetof(StaticVertex, position) == 0 &&
                  offsetof(StaticVertex, normal) == 12 && offsetof(StaticVertex, uv) == 24);
    for (GLuint attribute = 0; attribute < 3; ++attribute) {
        glEnableVertexAttribArray(attribute);
        const size_t offset = attribute == 0 ? 0 : attribute == 1 ? 12 : 24;
        glVertexAttribPointer(attribute,
                              attribute == 2 ? 2 : 3,
                              GL_FLOAT,
                              GL_FALSE,
                              sizeof(StaticVertex),
                              reinterpret_cast<void*>(offset));
    }
    if (!mesh->wear.empty()) {
        Require(mesh->wear.size() == mesh->vertices.size(), "Static wear channel size mismatch");
        glGenBuffers(1, &result.wear_vbo);
        glBindBuffer(GL_ARRAY_BUFFER, result.wear_vbo);
        Gl::label_gl_object(GL_BUFFER, result.wear_vbo, "static_draw_pass.result.wear_vbo");
        glBufferData(GL_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(mesh->wear.size() * 4),
                     mesh->wear.data(),
                     GL_STATIC_DRAW);
        glEnableVertexAttribArray(3);
        glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_TRUE, 4, nullptr);
        result.has_wear = true;
    }
    Require(glGetError() == GL_NO_ERROR, "Static mesh GPU allocation/upload failed");
}

void upload_texture(TextureObject& result) {
    const auto& texture = result.source;
    glGenTextures(1, &result.name);
    glBindTexture(GL_TEXTURE_2D, result.name);
    Gl::label_gl_object(GL_TEXTURE, result.name, "static_draw_pass.texture");
    Gl::UploadStaticTexture(*texture, result.first);
    Require(glGetError() == GL_NO_ERROR, "Static texture GPU allocation/upload failed");
}

void upload_sampler(GLuint& result, const StaticSampler& sampler) {
    glGenSamplers(1, &result);
    glSamplerParameteri(result, GL_TEXTURE_WRAP_S, static_cast<GLint>(sampler.wrap_s));
    glSamplerParameteri(result, GL_TEXTURE_WRAP_T, static_cast<GLint>(sampler.wrap_t));
    glSamplerParameteri(result, GL_TEXTURE_MIN_FILTER, static_cast<GLint>(sampler.min_filter));
    glSamplerParameteri(result, GL_TEXTURE_MAG_FILTER, static_cast<GLint>(sampler.mag_filter));

    Require(result && glGetError() == GL_NO_ERROR, "Static sampler allocation failed");
}

void upload_texture(LibraryObject& result) {
    result.upload();
}

void submit(const auto& batch,
            const StaticDraw& draw,
            const GlStore::Prepared& prepared,
            std::uint64_t world_tick = 0) {
    const auto& material = *draw.material;
    const bool glass = history_class(draw) == HistoryClass::Transparent;
    draw_parameters(batch.program, draw, prepared, world_tick);
    const auto count = glass ? glass_units.size() : sampler_names.size();
    for (size_t i = 0; !prepared.library && i < count; ++i) {
        const auto unit = glass ? glass_units[i] : static_cast<GLuint>(i);
        if (glass && (!unit || (unit > 2 && !material.glass.has_value())))
            continue;
        glActiveTexture(GL_TEXTURE0 + unit);
        glBindTexture(GL_TEXTURE_2D, prepared.bindings[i].texture->name);
        glBindSampler(unit, prepared.bindings[i].sampler->name);
    }
    glFrontFace(draw.reverse_front_face ? GL_CW : GL_CCW);
    if (material.double_sided)
        glDisable(GL_CULL_FACE);
    else
        glEnable(GL_CULL_FACE);

    glBindVertexArray(prepared.mesh->vao);
    batch.write_identity(draw);
    AttributedGl::Submit(glDrawElements,
                         GLenum{GL_TRIANGLES},
                         prepared.mesh->count,
                         GLenum{GL_UNSIGNED_INT},
                         nullptr);
}
} // namespace

struct StaticResources::Storage : GlStore {
    PassParameterCache<ProgramHandle, bool> base_layout, diagnostic_layout;
};

StaticResources::StaticResources(ProgramHandle program)
    : storage_(std::make_shared<Storage>()) {
    const auto name = Gl::program_name(program);
    if (!name)
        throw std::runtime_error("Static material shader failed to compile/link");
    Require(storage_->base_layout.Get(program, [&] { return valid_program(name, false); }),
            "Static material attachment output missing or wrong location");
    GlState state(nullptr);
    auto& white = storage_->white.name;
    glGenTextures(1, &white);
    glBindTexture(GL_TEXTURE_2D, white);
    Gl::label_gl_object(GL_TEXTURE, white, "static_draw_pass.white");
    const std::array<unsigned char, 4> rgba{255, 255, 255, 255};
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);

    Require(white && glGetError() == GL_NO_ERROR, "Static fallback allocation failed");
}

StaticResources::~StaticResources() = default;

bool Gl::draw_static(const StaticBatch& batch) {
    auto& storage = *batch.resources.storage_;
    const auto name = program_name(batch.program);
    auto& layout = batch.diagnostic ? storage.diagnostic_layout : storage.base_layout;
    if (!name || !batch.snapshot || batch.snapshot->draws.size() > 65536 ||
        !layout.Get(batch.program, [&] { return valid_program(name, batch.diagnostic); }) ||
        !valid_target(batch, batch.diagnostic))
        return false;
    const auto& draws = batch.snapshot->draws;
    const bool changed = storage.generation.lock() != batch.snapshot;
    const bool replay = batch.caller && batch.caller->replay;
    Require(!replay || !changed, "Replay requires resident static textures");
    GlStore::UploadTransaction uploads{storage, changed};
    if (changed)
        storage.prepare(draws);
    GlState state(batch.caller);
    if (changed) {
        // Finish all fallible uploads before the first indexed submission.
        for (size_t j = 0; j < storage.prepared.size(); ++j) {
            const auto& item = storage.prepared[j];
            if (!item.mesh->vao) {
                upload_mesh(*item.mesh);
                ++batch.stats.uploaded_meshes;
            }
            if (item.library)
                continue;
            for (size_t i = 0; i < item.bindings.size(); ++i) {
                const auto& binding = item.bindings[i];
                if (!binding.sampler->name)
                    upload_sampler(binding.sampler->name, draws[j].material->textures[i].sampler);
            }
        }
    }
    const auto pool = pool_of(batch);
    auto next = storage.residency;
    if (!replay && storage.needs_plan(changed, pool)) {
        next = storage.exchange(batch, changed, pool, [](auto& entry) { upload_texture(entry); });
        const auto bias = static_cast<float>(next.bias);
        const bool set_bias =
            next.bias != storage.residency.bias || changed || batch.stats.uploaded_textures != 0;
        if (set_bias) {
            for (const auto& [key, sampler] : storage.samplers)
                glSamplerParameterf(sampler.name, GL_TEXTURE_LOD_BIAS, bias);
        }
        for (const auto& [key, entry] : storage.libraries) {
            if (!set_bias || (changed && !entry.used))
                continue;
            glTextureParameterf(entry.base, GL_TEXTURE_LOD_BIAS, bias);
            glTextureParameterf(entry.data, GL_TEXTURE_LOD_BIAS, bias);
        }
    }
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER,
                      Gl::Resources::name(batch.target.owner, batch.target.target));
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_GREATER);
    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);
    glDisable(GL_FRAMEBUFFER_SRGB);
    glCullFace(GL_BACK);

    const auto program = batch.program;
    bind_program(program);
    view_parameters(batch);
    for (size_t i = 0; i < sampler_names.size(); ++i)
        set_uniform(program, sampler_names[i], static_cast<int>(i));

    // Both arrays stay bound across ordinary draws and changes of material index.
    const LibraryObject* bound = nullptr;
    for (size_t i = 0; i < draws.size(); ++i) {
        if (draws[i].material->alpha_mode == StaticAlphaMode::Blend)
            continue;
        const auto* library = storage.prepared[i].library;
        if (library && library != bound) {
            glActiveTexture(GL_TEXTURE0 + base_unit);
            glBindTexture(GL_TEXTURE_2D_ARRAY, library->base);
            glBindSampler(base_unit, 0);
            glActiveTexture(GL_TEXTURE0 + data_unit);
            glBindTexture(GL_TEXTURE_2D_ARRAY, library->data);
            glBindSampler(data_unit, 0);
            bound = library;
        }
        submit(batch, draws[i], storage.prepared[i], batch.caller ? batch.caller->world_tick : 0);
        ++batch.stats.draws;
        batch.stats.indices += draws[i].mesh->indices.size();
    }
    Require(glGetError() == GL_NO_ERROR, "Static production draw failed");
    storage.residency = next;
    batch.stats.residency = next;
    storage.generation = batch.snapshot;
    uploads.committed = true;
    if (!storage.blended.empty())
        batch.stats.glass = {batch.resources.storage_,
                             batch.snapshot,
                             storage.blended.size(),
                             storage.blended_indices};
    return true;
}

bool Gl::valid_static_glass(const StaticGlass& batch) {
    const auto storage = batch.resources.lock();
    const auto snapshot = batch.snapshot.lock();
    return storage && snapshot && batch.write_identity && storage->generation.lock() == snapshot &&
           storage->blended.size() == batch.draws && storage->blended_indices == batch.indices;
}

void Gl::draw_static_glass(const StaticGlass& glass, ProgramHandle program) {
    const auto storage = glass.resources.lock();
    const auto snapshot = glass.snapshot.lock();
    if (!storage || !snapshot)
        return;
    GlState state(nullptr);
    glCullFace(GL_BACK);
    set_uniform(program, "u_mesh", true);
    set_uniform(program, "u_baseColor", 1);
    set_uniform(program, "u_emissive", 2);
    set_uniform(program, "u_metallicRoughness", 3);
    set_uniform(program, "u_thicknessMap", 4);
    set_uniform(program, "u_transmissionMap", 5);
    struct GlassSubmission {
        ProgramHandle program;
        StaticIdentity write_identity;
    };
    const GlassSubmission batch{program, StaticIdentity(glass.write_identity)};
    for (const auto index : storage->blended)
        submit(batch, snapshot->draws[index], storage->prepared[index]);
}
} // namespace Luminumbra::Rendering::Rhi
