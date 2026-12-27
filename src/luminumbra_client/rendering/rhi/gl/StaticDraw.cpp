#include "../StaticStore.h"

#include "../../AttributedGl.h"
#include "../../GBuffer.h"
#include "../../PerfLeverEnvironment.h"
#include "../../StaticCasters.h"
#include "../../passes/PassUniformLocations.h"
#include "../../passes/StaticDrawPass.h"
#include "../PassResources.h"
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
#include <utility>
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

constexpr GLuint base_unit = 5, data_unit = 6, grain_unit = 15;
struct GlState {
    GLint program{}, vao{}, front_face{}, active{}, array_buffer{};
    GLboolean blend{}, framebuffer_srgb{};
    RasterState raster;
    GLuint draw_framebuffer{};
    Gl::TextureUnpack unpack;
    std::array<GLint, 6> textures{};
    std::array<GLint, data_unit + 1> samplers{};
    GLint library_base{}, library_data{}, grain{}, grain_sampler{};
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
        glGetIntegeri_v(GL_TEXTURE_BINDING_2D_ARRAY, grain_unit, &grain);
        glGetIntegeri_v(GL_SAMPLER_BINDING, grain_unit, &grain_sampler);
        for (GLuint i = 0; i < samplers.size(); ++i)
            glGetIntegeri_v(GL_SAMPLER_BINDING, i, &samplers[i]);
        for (GLuint i = 0; i < textures.size(); ++i) {
            glActiveTexture(GL_TEXTURE0 + i);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &textures[i]);
        }
    }
    ~GlState() {
        glActiveTexture(GL_TEXTURE0 + grain_unit);
        glBindTexture(GL_TEXTURE_2D_ARRAY, static_cast<GLuint>(grain));
        glBindSampler(grain_unit, static_cast<GLuint>(grain_sampler));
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
// A failed name allocation must be consumed before touching a caller binding.
void require_name(GLuint name) {
    if (!name) {
        (void)glGetError();
        throw std::invalid_argument("Static GPU object allocation failed");
    }
}

struct MeshObject : MeshEntry {
    GLuint vao = 0, vbo = 0, ebo = 0, wear_vbo = 0, wind_vbo = 0;
    GLuint caster_vao = 0; // Built when the mesh first casts a shadow.
    GLsizei count = 0;
    ~MeshObject() {
        if (vao)
            glDeleteVertexArrays(1, &vao);
        if (caster_vao)
            glDeleteVertexArrays(1, &caster_vao);
        if (vbo)
            glDeleteBuffers(1, &vbo);
        if (ebo)
            glDeleteBuffers(1, &ebo);
        if (wear_vbo)
            glDeleteBuffers(1, &wear_vbo);
        if (wind_vbo)
            glDeleteBuffers(1, &wind_vbo);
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
    void swap_handles(TextureObject& other) {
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
    void swap_handles(LibraryObject& other) {
        std::swap(base, other.base);
        std::swap(data, other.data);
    }

    void upload_array(GLuint& name, GLenum format, GLsizei layers, const char* label) const {
        const auto edge = static_cast<GLsizei>(source->edge >> first);
        const auto levels =
            static_cast<GLsizei>(static_cast<unsigned>(std::bit_width(source->edge)) - first);
        glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &name);
        require_name(name);
        Gl::label_gl_object(GL_TEXTURE, name, label);
        glTextureStorage3D(name, levels, format, edge, edge, layers);
        if (format == GL_RGBA8) {
            library_data(*source, first, [&](auto layer, auto level, auto side, auto plane) {
                const auto size = static_cast<GLsizei>(side);
                glTextureSubImage3D(name,
                                    static_cast<GLint>(level),
                                    0,
                                    0,
                                    static_cast<GLint>(layer),
                                    size,
                                    size,
                                    1,
                                    GL_RGBA,
                                    GL_UNSIGNED_BYTE,
                                    plane.data());
            });
        } else {
            std::vector<std::uint8_t> reduced;
            const auto* pixels = source->base_srgb8_alpha8.data();
            if (first) {
                reduced = reduced_colour(*source, first);
                pixels = reduced.data();
            }
            glTextureSubImage3D(
                name, 0, 0, 0, 0, edge, edge, layers, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
            glGenerateTextureMipmap(name);
        }
        glTextureParameteri(name, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        Require(name && glGetError() == GL_NO_ERROR, "Static material library upload failed");
    }

    void upload() {
        const auto entries = static_cast<GLsizei>(source->entries);
        upload_array(base, GL_SRGB8_ALPHA8, entries, "static_draw_pass.material_library.base");
        upload_array(data, GL_RGBA8, 2 * entries, "static_draw_pass.material_library.data");
    }
};

struct SamplerObject : Residency {
    GLuint name = 0;
    void swap_handles(SamplerObject& other) {
        std::swap(name, other.name);
    }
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

    void upload_mesh(Mesh& result) const;
    void upload_texture(Texture& result) const;
    void upload_texture(Library& result) const {
        result.upload();
    }
    void upload_sampler(Sampler& target, const StaticSampler& sampler, float bias) const;
};
using GlStore = Store<GlObjects>;

void GlObjects::upload_mesh(MeshObject& result) const {
    const auto& mesh = result.source;
    result.count = static_cast<GLsizei>(mesh->indices.size());
    glGenVertexArrays(1, &result.vao);
    require_name(result.vao);
    glBindVertexArray(result.vao);
    Gl::label_gl_object(GL_VERTEX_ARRAY, result.vao, "static_draw_pass.result.vao");
    glGenBuffers(1, &result.vbo);
    require_name(result.vbo);
    glBindBuffer(GL_ARRAY_BUFFER, result.vbo);
    Gl::label_gl_object(GL_BUFFER, result.vbo, "static_draw_pass.result.vbo");
    glBufferData(GL_ARRAY_BUFFER,
                 static_cast<GLsizeiptr>(mesh->vertices.size() * sizeof(StaticVertex)),
                 mesh->vertices.data(),
                 GL_STATIC_DRAW);
    glGenBuffers(1, &result.ebo);
    require_name(result.ebo);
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
        require_name(result.wear_vbo);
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
    if (!mesh->wind.empty()) {
        glGenBuffers(1, &result.wind_vbo);
        require_name(result.wind_vbo);
        glBindBuffer(GL_ARRAY_BUFFER, result.wind_vbo);
        Gl::label_gl_object(GL_BUFFER, result.wind_vbo, "static_draw_pass.result.wind_vbo");
        glBufferData(GL_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(mesh->wind.size() * 4),
                     mesh->wind.data(),
                     GL_STATIC_DRAW);
        glEnableVertexAttribArray(4);
        glVertexAttribPointer(4, 4, GL_UNSIGNED_BYTE, GL_TRUE, 4, nullptr);
        result.has_wind = true;
    }
    Require(result.vao && result.vbo && result.ebo && glGetError() == GL_NO_ERROR,
            "Static mesh GPU allocation/upload failed");
}

void GlObjects::upload_texture(TextureObject& result) const {
    const auto& texture = result.source;
    glGenTextures(1, &result.name);
    require_name(result.name);
    glBindTexture(GL_TEXTURE_2D, result.name);
    Gl::label_gl_object(GL_TEXTURE, result.name, "static_draw_pass.texture");
    Gl::UploadStaticTexture(*texture, result.first);
    Require(result.name && glGetError() == GL_NO_ERROR,
            "Static texture GPU allocation/upload failed");
}

void GlObjects::upload_sampler(Sampler& target, const StaticSampler& sampler, float bias) const {
    auto& result = target.name;
    glGenSamplers(1, &result);
    require_name(result);
    glSamplerParameteri(result, GL_TEXTURE_WRAP_S, static_cast<GLint>(sampler.wrap_s));
    glSamplerParameteri(result, GL_TEXTURE_WRAP_T, static_cast<GLint>(sampler.wrap_t));
    glSamplerParameteri(result, GL_TEXTURE_MIN_FILTER, static_cast<GLint>(sampler.min_filter));
    glSamplerParameteri(result, GL_TEXTURE_MAG_FILTER, static_cast<GLint>(sampler.mag_filter));

    glSamplerParameterf(result, GL_TEXTURE_LOD_BIAS, bias);
    Require(result && glGetError() == GL_NO_ERROR, "Static sampler allocation failed");
}

struct InstanceBuffer {
    GLuint name = 0;
    InstanceBuffer() = default;
    InstanceBuffer(const InstanceBuffer&) = delete;
    InstanceBuffer& operator=(const InstanceBuffer&) = delete;
    ~InstanceBuffer() {
        if (name)
            glDeleteBuffers(1, &name);
    }
};

// The four close-up relief tiles, one array layer each.
GLuint make_grain_tiles() {
    using namespace SurfaceStateModel;
    TextureObject pending;
    auto& name = pending.name;
    glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &name);
    require_name(name);
    Gl::label_gl_object(GL_TEXTURE, name, "props.grain");
    glTextureStorage3D(name,
                       std::bit_width(static_cast<unsigned>(kGrainSide)),
                       GL_RGBA8,
                       kGrainSide,
                       kGrainSide,
                       static_cast<GLsizei>(kGrains.size()));
    for (std::size_t layer = 0; layer < kGrains.size(); ++layer) {
        const auto texels = GrainTile(static_cast<Grain>(layer));
        glTextureSubImage3D(name,
                            0,
                            0,
                            0,
                            static_cast<GLint>(layer),
                            kGrainSide,
                            kGrainSide,
                            1,
                            GL_RGBA,
                            GL_UNSIGNED_BYTE,
                            texels.data());
    }
    glGenerateTextureMipmap(name);
    glTextureParameteri(name, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTextureParameteri(name, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTextureParameteri(name, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTextureParameteri(name, GL_TEXTURE_WRAP_T, GL_REPEAT);
    Require(glGetError() == GL_NO_ERROR, "Grain tile upload failed");
    return std::exchange(name, 0);
}

void submit(const auto& batch,
            const StaticDraw& draw,
            const GlStore::Prepared& prepared,
            StaticFinishLod finish,
            std::uint64_t world_tick = 0,
            const StaticDraw* previous = nullptr,
            const GlStore::Prepared* bound = nullptr) {
    const auto& material = *draw.material;
    const bool glass = history_class(draw) == HistoryClass::Transparent;
    const bool same_material = previous && previous->material == draw.material;
    draw_parameters(batch.program, draw, prepared, finish, world_tick, same_material);
    const auto count = glass ? glass_units.size() : sampler_names.size();
    for (size_t i = 0; !same_material && !prepared.library && i < count; ++i) {
        const auto unit = glass ? glass_units[i] : static_cast<GLuint>(i);
        if (glass && (!unit || (unit > 2 && !material.glass.has_value())))
            continue;
        const auto& binding = prepared.bindings[i];
        if (!bound || binding.texture != bound->bindings[i].texture) {
            glActiveTexture(GL_TEXTURE0 + unit);
            glBindTexture(GL_TEXTURE_2D, binding.texture->name);
        }
        if (!bound || binding.sampler != bound->bindings[i].sampler) {
            glBindSampler(unit, binding.sampler->name);
        }
    }
    if (!previous || previous->reverse_front_face != draw.reverse_front_face) {
        glFrontFace(draw.reverse_front_face ? GL_CW : GL_CCW);
    }
    if (!previous || previous->material->double_sided != material.double_sided) {
        if (material.double_sided) {
            glDisable(GL_CULL_FACE);
        } else {
            glEnable(GL_CULL_FACE);
        }
    }

    if (!bound || bound->mesh != prepared.mesh) {
        glBindVertexArray(prepared.mesh->vao);
    }
    batch.write_identity(draw);
    AttributedGl::Submit(glDrawElements,
                         GLenum{GL_TRIANGLES},
                         prepared.mesh->count,
                         GLenum{GL_UNSIGNED_INT},
                         nullptr);
}
} // namespace

struct StaticResources::Storage : GlStore {
    GLuint grain_tiles = 0; // Made for the first close-up cloth, wood, hide or stone draw.
    Storage() = default;
    Storage(const Storage&) = delete;
    Storage& operator=(const Storage&) = delete;
    ~Storage() {
        if (grain_tiles)
            glDeleteTextures(1, &grain_tiles);
    }
    InstanceBuffer caster_instances;
    PassParameterCache<ProgramHandle, bool> base_layout, diagnostic_layout;
};

StaticResources::StaticResources(ProgramHandle program)
    : storage_(std::make_shared<Storage>()) {
    if (without_opengl()) {
        // The device keeps the objects of a scene itself, under the name of this storage.
        if (!program)
            throw std::runtime_error("Static material shader failed to compile/link");
        return;
    }
    const auto name = Gl::program_name(program);
    if (!name)
        throw std::runtime_error("Static material shader failed to compile/link");
    Require(storage_->base_layout.Get(program, [&] { return valid_program(name, false); }),
            "Static material attachment output missing or wrong location");
    GlState state(nullptr);
    auto& white = storage_->white.name;
    glGenTextures(1, &white);
    require_name(white);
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
    const auto pool = pool_of(batch);
    GlStore::UploadTransaction uploads{
        storage, {batch.resources, batch.view, batch.snapshot, pool, batch.stats}};
    const bool replay = batch.caller && batch.caller->replay;
    uploads.prepare(replay);
    GlState state(batch.caller);
    uploads.upload(GlObjects{}, replay || batch.prepared);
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
    bool grain_bound = false;
    const bool reuse = PerformanceLevers().Enabled(PerfLever::DrawSubmissionReuse);
    const StaticDraw* previous = nullptr;
    const GlStore::Prepared* previous_bindings = nullptr;
    const auto& eye = batch.view.eye();
    for (size_t i = 0; i < draws.size(); ++i) {
        if (draws[i].shadow_only || draws[i].material->alpha_mode == StaticAlphaMode::Blend)
            continue;
        if (culled(batch, draws[i], *storage.prepared[i].mesh)) {
            ++batch.stats.culled;
            continue;
        }
        const auto* library = storage.prepared[i].library;
        if (library && library != bound) {
            glActiveTexture(GL_TEXTURE0 + base_unit);
            glBindTexture(GL_TEXTURE_2D_ARRAY, library->base);
            glBindSampler(base_unit, storage.prepared[i].library_sampler->name);
            glActiveTexture(GL_TEXTURE0 + data_unit);
            glBindTexture(GL_TEXTURE_2D_ARRAY, library->data);
            glBindSampler(data_unit, storage.prepared[i].library_sampler->name);
            bound = library;
        }
        const auto grain = SelectStaticGrain(
            draws[i], storage.prepared[i].grain, storage.prepared[i].mesh->metres_per_uv, eye);
        if (grain.layer >= 0 && !grain_bound) {
            if (!storage.grain_tiles)
                storage.grain_tiles = make_grain_tiles();
            glBindTextureUnit(grain_unit, storage.grain_tiles);
            glBindSampler(grain_unit, 0);
            grain_bound = true;
        }
        grain_parameters(program, grain);
        submit(batch,
               draws[i],
               storage.prepared[i],
               SelectStaticFinish(draws[i], eye),
               batch.caller ? batch.caller->world_tick : 0,
               previous,
               previous_bindings);
        if (reuse) {
            previous = &draws[i];
            previous_bindings = &storage.prepared[i];
        }
        ++batch.stats.draws;
        batch.stats.indices += draws[i].mesh->indices.size();
    }
    Require(glGetError() == GL_NO_ERROR, "Static production draw failed");
    uploads.commit();
    if (!storage.blended.empty())
        batch.stats.glass = {batch.resources.storage_,
                             batch.snapshot,
                             storage.blended.size(),
                             storage.blended_indices};
    return true;
}

namespace {
// The shadow-caster layout of shadow_map.vert over the buffers of a resident mesh.
void create_caster_layout(MeshObject& mesh, GLuint instances) {
    MeshObject pending;
    glCreateVertexArrays(1, &pending.caster_vao);
    require_name(pending.caster_vao);
    const auto vao = pending.caster_vao;
    Gl::label_gl_object(GL_VERTEX_ARRAY, pending.caster_vao, "static_draw_pass.caster_vao");
    const auto attribute =
        [vao](GLuint index, GLuint binding, GLint size, GLenum type, GLuint offset) {
            glEnableVertexArrayAttrib(vao, index);
            glVertexArrayAttribFormat(vao, index, size, type, type != GL_FLOAT, offset);
            glVertexArrayAttribBinding(vao, index, binding);
        };
    glVertexArrayElementBuffer(vao, mesh.ebo);
    glVertexArrayVertexBuffer(vao, 0, mesh.vbo, 0, sizeof(StaticVertex));
    attribute(0, 0, 3, GL_FLOAT, offsetof(StaticVertex, position));
    attribute(2, 0, 2, GL_FLOAT, offsetof(StaticVertex, uv));
    glVertexArrayVertexBuffer(vao, 1, instances, 0, sizeof(glm::mat4));
    glVertexArrayBindingDivisor(vao, 1, 1);
    for (GLuint column = 0; column < 4; ++column)
        attribute(3 + column, 1, 4, GL_FLOAT, column * static_cast<GLuint>(sizeof(glm::vec4)));
    if (mesh.wind_vbo) {
        glVertexArrayVertexBuffer(vao, 2, mesh.wind_vbo, 0, 4);
        attribute(8, 2, 4, GL_UNSIGNED_BYTE, 0);
    }
    Require(vao && glGetError() == GL_NO_ERROR, "Static caster layout allocation failed");
    mesh.caster_vao = std::exchange(pending.caster_vao, 0);
}
} // namespace

void Gl::prepare_static_casters(const StaticPreparation& batch) {
    GlStore::UploadTransaction uploads{*batch.resources.storage_, batch};
    uploads.prepare();
    GlState state(nullptr);
    uploads.upload(GlObjects{});
    uploads.commit();
}

bool Gl::draw_static_casters(const StaticCasterBatch& batch) {
    auto& storage = *batch.resources.storage_;
    const auto& group = batch.group;
    const auto name = program_name(batch.program);
    GLint active = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &active);
    if (!name || static_cast<GLuint>(active) != name || !group.mesh || !group.material ||
        group.models.empty() || group.material->alpha_mode == StaticAlphaMode::Blend)
        return false;
    const auto found = storage.meshes.find(group.mesh->identity);
    if (found == storage.meshes.end() || !found->second.vao)
        return false;
    auto& mesh = found->second;
    const auto& material = *group.material;
    int alpha_test = 0;
    GLuint cutout_texture = 0, cutout_sampler = 0;
    if (material.alpha_mode == StaticAlphaMode::Mask && !material.library &&
        material.textures[0].texture) {
        const auto& binding = material.textures[0];
        const auto texture = storage.textures.find(binding.texture->identity);
        const auto& sampler = binding.sampler;
        const auto filter = storage.samplers.find(
            SamplerKey{sampler.wrap_s, sampler.wrap_t, sampler.min_filter, sampler.mag_filter});
        if (texture == storage.textures.end() || !texture->second.name ||
            filter == storage.samplers.end() || !filter->second.name)
            return false;
        alpha_test = 4;
        cutout_texture = texture->second.name;
        cutout_sampler = filter->second.name;
        set_uniform(batch.program, "u_cutoutUv", uv_transform(binding));
        set_uniform(batch.program, "u_cutoutAlpha", Value(material.base_color[3]));
        set_uniform(batch.program, "u_cutoutCutoff", Value(material.alpha_cutoff));
    }
    InstanceBuffer pending;
    auto instances = storage.caster_instances.name;
    if (!instances) {
        glCreateBuffers(1, &pending.name);
        require_name(pending.name);
        Gl::label_gl_object(GL_BUFFER, pending.name, "static_draw_pass.caster_vbo");
        instances = pending.name;
    }
    // A fresh store per draw. An earlier draw may still read the previous one.
    glNamedBufferData(instances,
                      static_cast<GLsizeiptr>(group.models.size() * sizeof(glm::mat4)),
                      group.models.data(),
                      GL_STREAM_DRAW);
    Require(glGetError() == GL_NO_ERROR, "Static caster instance upload failed");
    if (!mesh.caster_vao)
        create_caster_layout(mesh, instances);
    if (pending.name)
        storage.caster_instances.name = std::exchange(pending.name, 0);
    // Bind the cutout only once nothing above can fail, and release it on every exit.
    struct CutoutUnit {
        bool bound;
        ~CutoutUnit() {
            if (bound) {
                glBindSampler(4, 0);
                glBindTextureUnit(4, 0);
            }
        }
    } cutout{alpha_test == 4};
    if (cutout.bound) {
        glBindTextureUnit(4, cutout_texture);
        glBindSampler(4, cutout_sampler);
    }
    set_uniform(batch.program, "u_alphaTest", alpha_test);
    set_uniform(batch.program, "u_albedoLayer", -1);
    set_uniform(batch.program, "u_windStrength", mesh.wind_vbo ? batch.wind : 0.0f);
    set_uniform(batch.program, "u_hasWind", mesh.wind_vbo ? 1 : 0);
    // Casters render back faces. A mirrored placement winds the other way.
    if (material.double_sided || group.reversed)
        glDisable(GL_CULL_FACE);
    else
        glEnable(GL_CULL_FACE);
    glCullFace(GL_FRONT);
    glBindVertexArray(mesh.caster_vao);
    AttributedGl::Submit(glDrawElementsInstanced,
                         GLenum{GL_TRIANGLES},
                         mesh.count,
                         GLenum{GL_UNSIGNED_INT},
                         nullptr,
                         static_cast<GLsizei>(group.models.size()));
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
    for (const auto index : storage->blended) {
        if (snapshot->draws[index].shadow_only)
            continue;
        submit(batch, snapshot->draws[index], storage->prepared[index], {});
    }
}
} // namespace Luminumbra::Rendering::Rhi
