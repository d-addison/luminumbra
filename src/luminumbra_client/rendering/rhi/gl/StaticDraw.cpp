#include "../StaticDraw.h"

#include "../../AttributedGl.h"
#include "../../GBuffer.h"
#include "../../StaticCasters.h"
#include "../../passes/PassUniformLocations.h"
#include "../../passes/StaticDrawPass.h"
#include "../../static_scene/StaticFinishLod.h"
#include "../../static_scene/StaticGrain.h"
#include "../Program.h"
#include "../RasterState.h"
#include "KitTexture.h"
#include "LegacyLabels.h"
#include "LegacyResources.h"
#include "Resources.h"
#include "authoring/GlassOptics.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <glad/glad.h>
#include <glm/gtc/type_ptr.hpp>
#include <luminumbra/rendering/RenderView.h>
#include <luminumbra/rendering/StaticScene.h>
#include <map>
#include <set>
#include <span>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <tuple>
#include <vector>

namespace Luminumbra::Rendering::Rhi {
HistoryClass history_class(const StaticDraw& draw) {
    return draw.material && draw.material->alpha_mode == StaticAlphaMode::Blend
               ? StaticGlass::history_class
               : StaticBatch::history_class;
}

namespace {
void Require(bool condition, const char* message) {
    if (!condition)
        throw std::invalid_argument(message);
}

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

constexpr std::array<const char*, 5> sampler_names{
    "u_baseColor", "u_metallicRoughness", "u_normalMap", "u_occlusion", "u_emissive"};
constexpr std::array<const char*, kStaticTextureCount> uv_names{
    "u_uv[0]", "u_uv[1]", "u_uv[2]", "u_uv[3]", "u_uv[4]", "u_uv[5]", "u_uv[6]"};
// Snapshot on unit 0. Normal and occlusion are unused in the forward glass pass.
constexpr std::array<GLuint, kStaticTextureCount> glass_units{1, 3, 0, 0, 2, 4, 5};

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

bool visible(const RenderView& view, const StaticBounds& bounds) {
    for (const auto& plane : view.frustum_planes()) {
        double distance = plane[3];
        for (unsigned axis = 0; axis < 3; ++axis)
            distance +=
                plane[axis] * (plane[axis] < 0 ? bounds.minimum[axis] : bounds.maximum[axis]);
        if (distance < 0)
            return false;
    }
    return true;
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
// Mark only entries touched by the current snapshot. A failed preflight or
// upload discards new objects, retaining every previously published resource.
struct Residency {
    bool resident = false, used = false;
    Residency() = default;
    Residency(const Residency&) = delete;
    Residency& operator=(const Residency&) = delete;
};
struct MeshObject : Residency {
    GLuint vao = 0, vbo = 0, ebo = 0, wear_vbo = 0, wind_vbo = 0;
    GLuint caster_vao = 0; // Built when the mesh first casts a shadow.
    bool has_wear = false;
    GLsizei count = 0;
    float metres_per_uv = 0;
    std::shared_ptr<const StaticMesh> source;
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
struct PooledTexture : Residency {
    TextureDemand demand;
    unsigned first = 0;
};

struct TextureObject : PooledTexture {
    GLuint name = 0;
    std::shared_ptr<const StaticTexture> source;
    ~TextureObject() {
        if (name)
            glDeleteTextures(1, &name);
    }
};

struct LibraryObject : PooledTexture {
    GLuint base = 0, data = 0;
    std::shared_ptr<const StaticTextureArray> source;
    ~LibraryObject() {
        if (base)
            glDeleteTextures(1, &base);
        if (data)
            glDeleteTextures(1, &data);
    }

    void upload_array(GLuint& name,
                      GLenum format,
                      GLsizei layers,
                      const std::uint8_t* pixels,
                      const char* label) const {
        const auto edge = static_cast<GLsizei>(source->edge >> first);
        const auto levels =
            static_cast<GLsizei>(static_cast<unsigned>(std::bit_width(source->edge)) - first);
        // The library carries only level zero. Filter the requested base on
        // the CPU so an over-budget full array never needs staging in VRAM.
        std::vector<std::uint8_t> reduced;
        if (first) {
            const auto stride = 1u << first;
            const auto width = source->edge;
            reduced.reserve(static_cast<std::size_t>(layers) * static_cast<std::size_t>(edge) *
                            static_cast<std::size_t>(edge) * 4u);
            for (GLsizei layer = 0; layer < layers; ++layer) {
                for (unsigned y = 0; y < width; y += stride) {
                    for (unsigned x = 0; x < width; x += stride) {
                        std::array<unsigned, 4> sum{};
                        for (unsigned j = y; j < y + stride; ++j) {
                            for (unsigned i = x; i < x + stride; ++i) {
                                const auto start =
                                    ((static_cast<std::size_t>(layer) * width + j) * width + i) *
                                    4u;
                                for (unsigned k = 0; k < 4; ++k)
                                    sum[k] += static_cast<unsigned>(pixels[start + k]);
                            }
                        }
                        for (const auto channel : sum)
                            reduced.push_back(
                                static_cast<std::uint8_t>(channel / (stride * stride)));
                    }
                }
            }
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
using SamplerKey = std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t>;
float Value(double value) {
    Require(std::isfinite(value) && std::abs(value) <= 1e6,
            "Static draw scalar outside GPU profile bounds");
    return static_cast<float>(value);
}

void validate_mesh(const StaticMesh& mesh) {
    Require(!mesh.vertices.empty() && mesh.vertices.size() <= 4000000 && !mesh.indices.empty() &&
                mesh.indices.size() <= 12000000 && mesh.indices.size() % 3 == 0,
            "Unsupported static mesh extent");
    Require(mesh.wear.empty() || mesh.wear.size() == mesh.vertices.size(),
            "Static wear channel must match the vertex count");
    Require(mesh.wind.empty() || mesh.wind.size() == mesh.vertices.size(),
            "Static wind channel must match the vertex count");
    for (const auto& v : mesh.vertices) {
        for (const auto x : v.position)
            Value(x);
        for (const auto x : v.normal)
            Value(x);
        for (const auto x : v.uv)
            Value(x);
        Require(glm::length(glm::make_vec3(v.normal.data())) > 1e-8f,
                "Static mesh has zero normal");
    }
    for (auto index : mesh.indices)
        Require(index < mesh.vertices.size(), "Static mesh index outside vertices");
}

void validate_texture(const StaticTexture& texture) {
    Require(texture.encoding == StaticEncoding::Linear || texture.encoding == StaticEncoding::Srgb,
            "Unsupported static texture encoding");
    const auto storage = texture.storage;
    const bool linear = texture.encoding == StaticEncoding::Linear;
    Require(storage == StaticStorage::Rgba8 || storage == StaticStorage::Bc7 ||
                (linear && (storage == StaticStorage::Bc4 || storage == StaticStorage::Bc5 ||
                            storage == StaticStorage::Bc6h || storage == StaticStorage::Rgba16f)) ||
                (storage == StaticStorage::Bc1 && texture.encoding == StaticEncoding::Srgb),
            "Unsupported static texture storage");
    Require(texture.mips.size() <= 15, "Too many static texture mips");
    std::uint32_t width = texture.mips.front().width, height = texture.mips.front().height;
    Require(width > 0 && height > 0 && width <= 16384 && height <= 16384,
            "Unsupported static texture extent");
    const auto pixelBytes = storage == StaticStorage::Rgba8     ? 4ull
                            : storage == StaticStorage::Rgba16f ? 8ull
                                                                : 0ull;
    const auto blockBytes =
        storage == StaticStorage::Bc1 || storage == StaticStorage::Bc4 ? 8u : 16u;
    for (size_t i = 0; i < texture.mips.size(); ++i) {
        const auto& mip = texture.mips[i];
        const auto size = pixelBytes != 0 ? pixelBytes * width * height
                                          : ((width + 3) / 4) * ((height + 3) / 4) * blockBytes;
        Require(mip.width == width && mip.height == height && mip.rgba8.size() == size,
                "Static texture mip extent mismatch");
        if (i + 1 == texture.mips.size())
            Require(width == 1 && height == 1, "Incomplete static texture mip chain");
        else
            Require(width != 1 || height != 1, "Duplicate terminal static texture mip");
        width = std::max(1u, width / 2);
        height = std::max(1u, height / 2);
    }
}

void validate_draw(const StaticDraw& draw) {
    Value(draw.story_origin_y);
    for (auto value : draw.model)
        Value(value);
    for (auto value : draw.normal)
        Value(value);
    const auto& material = *draw.material;
    Require(material.alpha_mode == StaticAlphaMode::Opaque ||
                material.alpha_mode == StaticAlphaMode::Mask ||
                material.alpha_mode == StaticAlphaMode::Blend,
            "Unsupported static alpha mode");
    Require(!material.library ||
                (material.alpha_mode != StaticAlphaMode::Blend && !material.glass.has_value()),
            "Material library arrays do not support blended glass");
    for (auto value : material.base_color)
        Require(Value(value) >= 0 && value <= 1, "Invalid base color factor");
    Require(material.emissive_strength >= 0 && material.emissive_strength <= 8,
            "Invalid emissive strength");
    for (auto value : material.emissive)
        Require(Value(value) >= 0 && value <= 1, "Invalid emissive factor");
    Require(Value(material.glow_intensity) >= 0 && material.glow_intensity <= 8 &&
                material.glow_pulse >= .9 && material.glow_pulse <= 1.1 &&
                material.glow_response >= 0 && material.glow_response <= 1,
            "Invalid glow profile");
    Require(
        (material.glow_intensity == 1 && material.glow_pulse == 1 && material.glow_response == 0) ||
            material.textures[4].texture,
        "Missing emission mask");
    for (auto value : {material.metallic,
                       material.roughness,
                       material.occlusion_strength,
                       material.alpha_cutoff})
        Require(Value(value) >= 0 && value <= 1, "Invalid static material scalar");
    if (const auto& glass = material.glass) {
        Require(material.alpha_mode == StaticAlphaMode::Blend && !material.double_sided &&
                    material.metallic == 0 && material.base_color[3] > 0 &&
                    Authoring::ValidGlassOptics(*glass),
                "Invalid static glass optics");
        for (const auto role : {StaticTextureRole::Thickness,
                                StaticTextureRole::Transmission,
                                StaticTextureRole::MetallicRoughness}) {
            const auto& texture = material.textures[static_cast<size_t>(role)].texture;
            Require(!texture || texture->encoding == StaticEncoding::Linear,
                    "Glass data maps require linear samples");
        }
    }
    Require(Value(material.normal_scale) >= 0, "Invalid normal scale");
    const glm::dmat4 world = glm::make_mat4(draw.model.data());
    const double determinant = glm::determinant(glm::dmat3(world));
    Require(world[0][3] == 0 && world[1][3] == 0 && world[2][3] == 0 && world[3][3] == 1 &&
                std::abs(determinant) > 1e-12 && (determinant < 0) == draw.reverse_front_face,
            "Invalid static affine matrix or mirrored winding");
    const glm::dmat3 normal = glm::transpose(glm::inverse(glm::dmat3(world)));
    for (size_t i = 0; i < 9; ++i)
        Require(std::abs(glm::value_ptr(normal)[i] - draw.normal[i]) <=
                    1e-6 * std::max(1.0, std::abs(glm::value_ptr(normal)[i])),
                "Static inverse-transpose normal differs from the full affine matrix");

    for (const auto& binding : material.textures) {
        Value(binding.rotation);
        for (double v : binding.offset)
            Value(v);
        for (double v : binding.scale)
            Value(v);
    }
}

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
    if (!mesh->wind.empty()) {
        glGenBuffers(1, &result.wind_vbo);
        glBindBuffer(GL_ARRAY_BUFFER, result.wind_vbo);
        Gl::label_gl_object(GL_BUFFER, result.wind_vbo, "static_draw_pass.result.wind_vbo");
        glBufferData(GL_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(mesh->wind.size() * 4),
                     mesh->wind.data(),
                     GL_STATIC_DRAW);
        glEnableVertexAttribArray(4);
        glVertexAttribPointer(4, 4, GL_UNSIGNED_BYTE, GL_TRUE, 4, nullptr);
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

struct Binding {
    TextureObject* texture;
    SamplerObject* sampler;
};
// Only one layer can be active. Validate direct snapshot submissions before
// the first draw, just like the base material factors.
glm::vec4 finish_layer(const StaticFinish& f) {
    const auto scalar = [](double v, double low = 0, double high = 1) {
        Require(v >= low && v <= high, "Invalid static finish factor");
        return Value(v);
    };
    scalar(f.dielectric_f0, 0, .1);
    switch (f.kind) {
        case StaticFinishKind::Legacy:
        case StaticFinishKind::Glossy:
        case StaticFinishKind::Polished:
            return glm::vec4(0);
        case StaticFinishKind::Coat:
            return {scalar(f.coat), scalar(f.coat_roughness, .05, .45), 0, 0};
        case StaticFinishKind::Pearl:
            return {scalar(f.iridescence),
                    scalar(f.film_ior, 1.2, 1.8),
                    scalar(f.thickness_nm, 100, 800),
                    0};
        case StaticFinishKind::Sheen:
            return {scalar(f.sheen[0]),
                    scalar(f.sheen[1]),
                    scalar(f.sheen[2]),
                    scalar(f.sheen_roughness, .1)};
        case StaticFinishKind::Thin:
            return {scalar(f.transmission), 0, 0, 0};
        case StaticFinishKind::Subsurface: {
            // Constant optical path. Resolve attenuation once per draw so the
            // existing layer can carry RGB transmittance and the diffuse split.
            const float path = scalar(f.thickness, .001, .1) / scalar(f.attenuation_distance, .001);
            const auto tint = [&](double c) {
                return std::pow(scalar(c, .01), path);
            };
            return {tint(f.attenuation_color[0]),
                    tint(f.attenuation_color[1]),
                    tint(f.attenuation_color[2]),
                    scalar(f.transmission, .05, .8)};
        }
        case StaticFinishKind::Brushed:
            return {scalar(f.anisotropy), scalar(f.rotation, -6.283186, 6.283186), 0, 0};
    }
    throw std::invalid_argument("Unknown static finish");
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
struct Prepared {
    glm::vec4 finish{};
    SurfaceStateModel::Grain grain = SurfaceStateModel::Grain::None;
    MeshObject* mesh;
    std::array<Binding, kStaticTextureCount> bindings{};
    LibraryObject* library = nullptr;
};

glm::mat3 uv_transform(const StaticTextureBinding& binding) {
    const float cosine = std::cos(Value(binding.rotation)),
                sine = std::sin(Value(binding.rotation));
    const float x = Value(binding.scale[0]), y = Value(binding.scale[1]);
    return {cosine * x,
            sine * x,
            0,
            -sine * y,
            cosine * y,
            0,
            Value(binding.offset[0]),
            Value(binding.offset[1]),
            1};
}
void glass_parameters(ProgramHandle program, const StaticMaterial& material) {
    if (!material.glass.has_value()) {
        set_uniform(program, "u_glass", glm::vec4(0));
        return;
    }
    const auto& volume = *material.glass;
    set_uniform(program,
                "u_glass",
                Value(volume.transmission),
                Value(volume.ior),
                Value(volume.thickness),
                Value(volume.attenuation_distance));
    set_uniform(
        program, "u_attenuation", glm::vec3(glm::make_vec3(volume.attenuation_color.data())));
    set_uniform(program, "u_roughnessFactor", Value(material.roughness));
}

// The four close-up relief tiles, one array layer each.
GLuint make_grain_tiles() {
    using namespace SurfaceStateModel;
    GLuint name = 0;
    glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &name);
    Require(name != 0, "Grain tile allocation failed");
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
    return name;
}

void upload_grain(ProgramHandle program, const SurfaceStateModel::DetailParameters& grain) {
    set_uniform(
        program,
        "u_grainDetail",
        glm::vec4(grain.layer, grain.repeats_per_metre, grain.normal_scale, grain.roughness_scale));
    set_uniform(program,
                "u_grainRelief",
                glm::vec4(grain.mip_bias, grain.height_uv, grain.steps, grain.fade));
}

void submit(const auto& batch,
            const StaticDraw& draw,
            const Prepared& prepared,
            StaticFinishLod finish,
            std::uint64_t world_tick = 0) {
    const auto program = batch.program;
    const auto& material = *draw.material;
    set_uniform(program, "u_model", glm::mat4(glm::make_mat4(draw.model.data())));
    set_uniform(program, "u_normal", glm::mat3(glm::make_mat3(draw.normal.data())));
    set_uniform(program, "u_baseFactor", glm::vec4(glm::make_vec4(material.base_color.data())));
    const bool glass = history_class(draw) == HistoryClass::Transparent;
    set_uniform(
        program,
        "u_emissiveFactor",
        glm::vec3(glm::make_vec3(material.emissive.data())) *
            Value(material.emissive_strength * material.glow_intensity * material.glow_pulse));
    if (glass) {
        glass_parameters(program, material);
    } else {
        const auto first =
            prepared.library ? prepared.library->first : prepared.bindings.front().texture->first;
        set_uniform(program, "u_firstMip", static_cast<float>(first));
        set_uniform(program, "u_glowResponse", Value(material.glow_response));
        set_uniform(program, "u_metallicFactor", Value(material.metallic));
        set_uniform(program, "u_roughnessFactor", Value(material.roughness));
        auto layer = prepared.finish;
        layer.x *= finish.layer_scale;
        set_uniform(program, "u_finishKind", static_cast<int>(finish.kind));
        set_uniform(program, "u_finishF0", Value(material.finish.dielectric_f0));
        set_uniform(program, "u_finishLayer", layer);
        set_uniform(program, "u_normalScale", Value(material.normal_scale));
        set_uniform(program, "u_occlusionStrength", Value(material.occlusion_strength));
        set_uniform(program, "u_alphaCutoff", Value(material.alpha_cutoff));
        set_uniform(program, "u_mask", material.alpha_mode == StaticAlphaMode::Mask ? 1 : 0);
        set_uniform(program, "u_doubleSided", material.double_sided ? 1 : 0);
        // Library tiles carry RGB normals; kit BC5 normals store only XY.
        const auto& normal = material.textures[2].texture;
        set_uniform(program,
                    "u_hasNormal",
                    prepared.library                        ? 1
                    : !normal                               ? 0
                    : normal->storage == StaticStorage::Bc5 ? 2
                                                            : 1);
        set_uniform(program,
                    "u_matlibEntry",
                    prepared.library ? static_cast<int>(material.library_entry) + 1 : 0);
        if (prepared.library)
            set_uniform(program, "u_matlibStrip", material.strip_v[0], material.strip_v[1]);
        const auto& variation = draw.variation;
        set_uniform(program,
                    "u_propVariation",
                    glm::vec3(variation.tint, variation.dirt, variation.edgeWear));
        const auto story = draw.story.At(world_tick);
        set_uniform(
            program, "u_propStory", story.age / 255.f, story.neglect / 255.f, story.burn / 255.f);
        set_uniform(program,
                    "u_propMarks",
                    story.flood_line / 255.f,
                    story.FractureWeight(),
                    story.flags / 255.f,
                    Value(draw.story_origin_y));
        // Every part of one material gets its own share of the grime.
        const auto& state = draw.surface;
        const auto zone = SurfaceStateModel::Modulate(
            SurfaceStateModel::ZoneId(draw.material_id), state.grime, 0, 0);
        set_uniform(program,
                    "u_propState",
                    state.char_fraction,
                    state.ember_glow,
                    1.f - zone.albedo_scale,
                    zone.roughness_gain);
        set_uniform(program, "u_hasWind", prepared.mesh->wind_vbo != 0);
        set_uniform(program, "u_hasWearBake", prepared.mesh->has_wear ? 1 : 0);
        const auto& wear = material.wear;
        // Library tiles can use world-space tint without a baked wear channel.
        const bool active = wear.enabled && (prepared.mesh->has_wear ||
                                             (prepared.library && wear.macro_amplitude > 0));
        set_uniform(program, "u_wearActive", active ? 1 : 0);
        if (active) {
            set_uniform(program,
                        "u_wearEdge",
                        glm::vec4(Value(wear.edge_gain),
                                  Value(wear.edge_threshold),
                                  Value(wear.grime_gain),
                                  Value(wear.grime_threshold)));
            set_uniform(program,
                        "u_wearLayer",
                        glm::vec4(Value(wear.layer_contrast),
                                  Value(wear.layer_height_influence),
                                  Value(wear.cavity_ao),
                                  Value(wear.macro_amplitude)));
            set_uniform(program,
                        "u_wearSurface",
                        glm::vec4(Value(wear.macro_scale),
                                  Value(wear.layer_roughness),
                                  Value(wear.layer_metallic),
                                  Value(wear.grime_roughness)));
            set_uniform(
                program, "u_wearLayerAlbedo", glm::vec3(glm::make_vec3(wear.layer_albedo.data())));
            set_uniform(
                program, "u_wearGrimeColor", glm::vec3(glm::make_vec3(wear.grime_color.data())));
        }
    }
    const auto count = glass ? glass_units.size() : sampler_names.size();
    for (size_t i = 0; !prepared.library && i < count; ++i) {
        const auto unit = glass ? glass_units[i] : static_cast<GLuint>(i);
        if (glass && (!unit || (unit > 2 && !material.glass.has_value())))
            continue;
        const auto& binding = material.textures[i];
        glActiveTexture(GL_TEXTURE0 + unit);
        glBindTexture(GL_TEXTURE_2D, prepared.bindings[i].texture->name);
        glBindSampler(unit, prepared.bindings[i].sampler->name);
        set_uniform(program, uv_names[i], uv_transform(binding));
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

struct StaticResources::Storage {
    TextureObject white;
    GLuint grain_tiles = 0; // Made for the first close-up cloth, wood, hide or stone draw.
    Storage() = default;
    Storage(const Storage&) = delete;
    Storage& operator=(const Storage&) = delete;
    ~Storage() {
        if (grain_tiles)
            glDeleteTextures(1, &grain_tiles);
    }
    std::vector<TextureDemand*> requests;
    TextureResidency residency;
    std::map<std::string_view, MeshObject> meshes;
    std::map<std::string_view, TextureObject> textures;
    std::map<std::string_view, LibraryObject> libraries;
    std::map<SamplerKey, SamplerObject> samplers;
    InstanceBuffer caster_instances;
    // Prepared pointers refer to stable map nodes, never to caller storage.
    // Compare snapshot ownership, since revisions can repeat across scenes.
    std::weak_ptr<const StaticDrawSnapshot> generation;
    std::vector<Prepared> prepared;
    std::set<std::string> guessed_grains; // Logged once each.
    std::vector<std::size_t> blended;
    std::size_t blended_indices = 0;
    PassParameterCache<ProgramHandle, bool> base_layout, diagnostic_layout;

    struct UploadTransaction {
        Storage& storage;
        bool changed;
        bool committed = false;
        ~UploadTransaction() {
            if (!changed)
                return;
            const auto retire = [this](auto& entries, bool keep_unused = false) {
                for (auto it = entries.begin(); it != entries.end();) {
                    auto& item = it->second;
                    if (committed)
                        item.resident = keep_unused || item.used;
                    item.used = false;
                    if (item.resident)
                        ++it;
                    else
                        it = entries.erase(it);
                }
            };
            retire(storage.meshes);
            retire(storage.textures);
            retire(storage.libraries);
            retire(storage.samplers, true);
            if (!committed)
                storage.prepared.clear();
        }
    };

    MeshObject* mesh_for(const std::shared_ptr<const StaticMesh>& mesh) {
        Require(mesh && !mesh->identity.empty(), "Missing immutable static mesh identity");
        auto& result = meshes.try_emplace(mesh->identity).first->second;
        if (!result.source) {
            validate_mesh(*mesh);
            result.metres_per_uv = MetresPerUv(*mesh);
            result.source = mesh;
        } else {
            const auto& old = *result.source;
            Require(result.source == mesh ||
                        (old.vertices.size() == mesh->vertices.size() &&
                         old.indices == mesh->indices && old.wear == mesh->wear &&
                         std::memcmp(old.vertices.data(),
                                     mesh->vertices.data(),
                                     old.vertices.size() * sizeof(StaticVertex)) == 0),
                    "Static mesh identity reused for different bytes");
        }
        result.used = true;
        return &result;
    }

    TextureObject* texture_for(const std::shared_ptr<const StaticTexture>& texture) {
        if (!texture)
            return &white;
        Require(!texture->identity.empty() && !texture->mips.empty(),
                "Missing immutable static texture data");
        auto& result = textures.try_emplace(texture->identity).first->second;
        if (!result.source) {
            validate_texture(*texture);
            auto& demand = result.demand;
            const auto& top = texture->mips.front();
            demand.edge = std::max(top.width, top.height);
            for (const auto& mip : texture->mips)
                demand.bytes[demand.levels++] = mip.rgba8.size();
            result.source = texture;
        } else {
            const auto& old = *result.source;
            Require(old.encoding == texture->encoding && old.storage == texture->storage &&
                        old.mips.size() == texture->mips.size(),
                    "Static texture identity reused with a different format");
            if (result.source != texture)
                for (size_t i = 0; i < old.mips.size(); ++i)
                    Require(old.mips[i].width == texture->mips[i].width &&
                                old.mips[i].height == texture->mips[i].height &&
                                old.mips[i].rgba8 == texture->mips[i].rgba8,
                            "Static texture identity reused for different bytes");
        }
        result.used = true;
        return &result;
    }

    SamplerObject* sampler_for(const StaticSampler& sampler) {
        const SamplerKey key{
            sampler.wrap_s, sampler.wrap_t, sampler.min_filter, sampler.mag_filter};
        const auto wrap = [](auto value) {
            return value == GL_REPEAT || value == GL_CLAMP_TO_EDGE || value == GL_MIRRORED_REPEAT;
        };
        Require(wrap(sampler.wrap_s) && wrap(sampler.wrap_t), "Unsupported static sampler wrap");
        Require(sampler.mag_filter == GL_NEAREST || sampler.mag_filter == GL_LINEAR,
                "Unsupported static sampler mag filter");
        Require(sampler.min_filter == GL_NEAREST || sampler.min_filter == GL_LINEAR ||
                    (sampler.min_filter >= GL_NEAREST_MIPMAP_NEAREST &&
                     sampler.min_filter <= GL_LINEAR_MIPMAP_LINEAR),
                "Unsupported static sampler min filter");

        return &samplers.try_emplace(key).first->second;
    }

    LibraryObject* library_for(const StaticMaterial& material) {
        const auto& array = material.library;
        Require(!array->identity.empty() && array->edge >= 4 && array->edge <= 2048 &&
                    std::has_single_bit(array->edge) && array->entries <= 63 &&
                    material.library_entry < array->entries,
                "Invalid static material array");
        const auto pixels = 1ull * array->edge * array->edge * array->entries;
        Require(pixels <= (1u << 24) && array->base_srgb8_alpha8.size() == 4 * pixels &&
                    array->data_rgba8.size() == 8 * pixels,
                "Invalid static material array storage");
        const auto [offset, scale] = material.strip_v;
        Require(offset >= 0 && scale > 0 && offset + scale <= 1, "Invalid material band");
        auto& result = libraries.try_emplace(array->identity).first->second;
        if (!result.source) {
            result.source = array;
            auto& demand = result.demand;
            demand.edge = array->edge;
            for (auto edge = array->edge; edge; edge /= 2)
                demand.bytes[demand.levels++] = 12ull * edge * edge * array->entries;
        } else if (result.source != array)
            Require(result.source->edge == array->edge &&
                        result.source->base_srgb8_alpha8 == array->base_srgb8_alpha8 &&
                        result.source->data_rgba8 == array->data_rgba8,
                    "Library identity reused for different bytes");
        result.used = true;
        return &result;
    }

    TextureResidency plan(const StaticBatch& batch, bool changed, TexturePoolConfig pool) {
        requests.clear();
        const auto collect = [&](auto& entries) {
            for (auto& [key, entry] : entries) {
                if (!changed || entry.used) {
                    entry.demand.visible = false;
                    entry.demand.hero_held = false;
                    requests.push_back(&entry.demand);
                }
            }
        };
        collect(textures);
        collect(libraries);
        if (requests.empty())
            return {};
        // Off-screen instances can share a map with visible draws. Accumulate
        // all consumers before reducing any immutable resource.
        for (std::size_t i = 0; i < prepared.size(); ++i) {
            const auto& draw = batch.snapshot->draws[i];
            const bool in_view = visible(batch.view, draw.world_bounds);
            const auto touch = [&](PooledTexture& entry) {
                entry.demand.visible |= in_view;
                entry.demand.hero_held |= draw.hero_held;
            };
            const auto& item = prepared[i];
            if (item.library)
                touch(*item.library);
            else
                for (const auto& binding : item.bindings)
                    touch(*binding.texture);
        }
        return PlanTexturePool(pool, requests, residency.loading_stopped && residency.dropped);
    }

    void prepare(std::span<const StaticDraw> draws) {
        generation.reset();
        prepared.clear();
        blended.clear();
        blended_indices = 0;
        prepared.reserve(draws.size());
        for (const auto& draw : draws) {
            Require(draw.mesh && draw.material, "Missing static mesh/material binding");
            validate_draw(draw);
            if (draw.material->alpha_mode == StaticAlphaMode::Blend) {
                blended.push_back(prepared.size());
                blended_indices += draw.mesh->indices.size();
            }
            auto& item = prepared.emplace_back();
            item.finish = finish_layer(draw.material->finish);
            item.mesh = mesh_for(draw.mesh);
            const auto grain = GrainOf(draw);
            item.grain = grain.grain;
            if (grain.guessed && guessed_grains.insert(draw.material_id).second)
                spdlog::warn("Material '{}' does not author its grain, so it is guessed from the "
                             "id. Re-export it with luminumbra_grain, or set grain in the library.",
                             draw.material_id);
            if (draw.material->library) {
                item.library = library_for(*draw.material);
                continue;
            }
            for (size_t i = 0; i < item.bindings.size(); ++i) {
                const auto& binding = draw.material->textures[i];
                item.bindings[i] = {texture_for(binding.texture), sampler_for(binding.sampler)};
            }
        }
    }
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
    StaticResources::Storage::UploadTransaction uploads{storage, changed};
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
    auto next = storage.residency;
    // External inspection hosts request the unmodified authored chain.
    const auto pool = batch.caller ? batch.caller->texture_pool
                                   : TexturePoolConfig{.budget = std::uint64_t{2048} * kTextureMiB};
    // Frustum changes cannot affect a full set below the reclamation threshold.
    const bool replan = changed || pool.small_gpu || next.dropped || next.loading_stopped ||
                        pool.pinned + next.bytes >= pool.budget / 2;
    if (!replay && replan) {
        next = storage.plan(batch, changed, pool);
        // Shrink existing objects before admitting promotions. A replacement
        // owns its old names after the swap, also on partial library failure.
        for (const bool shrink : {true, false}) {
            for (auto& [key, texture] : storage.textures) {
                if (changed && !texture.used)
                    continue;
                const auto first = texture.demand.first;
                if (shrink != (texture.name && first > texture.first) ||
                    (texture.name && first == texture.first))
                    continue;
                TextureObject replacement;
                replacement.source = texture.source;
                replacement.first = first;
                upload_texture(replacement);
                std::swap(texture.name, replacement.name);
                texture.first = first;
                ++batch.stats.uploaded_textures;
            }
            for (auto& [key, library] : storage.libraries) {
                if (changed && !library.used)
                    continue;
                const auto first = library.demand.first;
                if (shrink != (library.base && first > library.first) ||
                    (library.base && first == library.first))
                    continue;
                LibraryObject replacement;
                replacement.source = library.source;
                replacement.first = first;
                replacement.upload();
                std::swap(library.base, replacement.base);
                std::swap(library.data, replacement.data);
                library.first = first;
                batch.stats.uploaded_textures += 2;
            }
        }
        const auto bias = static_cast<float>(next.bias);
        const bool set_bias =
            next.bias != storage.residency.bias || changed || batch.stats.uploaded_textures != 0;
        if (set_bias) {
            for (const auto& [key, sampler] : storage.samplers)
                glSamplerParameterf(sampler.name, GL_TEXTURE_LOD_BIAS, bias);
        }
        for (const auto& [key, entry] : storage.textures) {
            if (!changed || entry.used)
                ++next.textures;
        }
        for (const auto& [key, entry] : storage.libraries) {
            if (changed && !entry.used)
                continue;
            if (set_bias) {
                glTextureParameterf(entry.base, GL_TEXTURE_LOD_BIAS, bias);
                glTextureParameterf(entry.data, GL_TEXTURE_LOD_BIAS, bias);
            }
            next.textures += 2;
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
    const auto& view = batch.view;
    bind_program(program);
    set_uniform(program, "u_view", glm::make_mat4(view.view().data()));
    const auto* temporal =
        batch.caller && batch.caller->temporal ? &*batch.caller->temporal : nullptr;
    set_uniform(program,
                "u_projection",
                temporal ? temporal->projection : glm::make_mat4(view.projection().data()));
    set_uniform(program, "u_temporal", temporal != nullptr);
    if (temporal) {
        set_uniform(program, "u_prev_view_proj", temporal->previous_view_projection);
        set_uniform(program,
                    "u_inv_screen_size",
                    1.0f / static_cast<float>(view.description().width),
                    1.0f / static_cast<float>(view.description().height));
        set_uniform(program, "u_jitter_ndc", temporal->jitter.x, temporal->jitter.y);
    }
    const auto wind =
        batch.caller && batch.caller->wind ? *batch.caller->wind : StaticWind{.strength = 0.0f};
    set_uniform(program, "u_time", wind.time);
    set_uniform(program, "u_prevTime", wind.previous_time);
    set_uniform(program, "u_windStrength", wind.strength);
    set_uniform(program, "u_normalView", glm::mat3(glm::make_mat4(view.view().data())));
    const auto specular_aa = batch.caller ? batch.caller->specular_aa : SpecularAntialiasing{};
    set_uniform(program, "u_mipDebug", batch.caller && batch.caller->texture_pool.debug);
    set_uniform(program, "u_specularAaVariance", specular_aa.variance);
    set_uniform(program, "u_specularAaThreshold", specular_aa.threshold);
    for (size_t i = 0; i < sampler_names.size(); ++i)
        set_uniform(program, sampler_names[i], static_cast<int>(i));

    // Both arrays stay bound across ordinary draws and changes of material index.
    const LibraryObject* bound = nullptr;
    bool grain_bound = false;
    const bool cull = batch.caller && batch.caller->frustum_cull;
    for (size_t i = 0; i < draws.size(); ++i) {
        if (draws[i].material->alpha_mode == StaticAlphaMode::Blend)
            continue;
        auto bounds = draws[i].world_bounds;
        if (storage.prepared[i].mesh->wind_vbo) {
            // The largest sway of windSway() in static_asset.vert, rounded up.
            for (const std::size_t axis : {0U, 2U}) {
                bounds.minimum[axis] -= 0.1;
                bounds.maximum[axis] += 0.1;
            }
        }
        if (cull && !visible(batch.view, bounds)) {
            ++batch.stats.culled;
            continue;
        }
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
        const auto grain = SelectStaticGrain(draws[i],
                                             storage.prepared[i].grain,
                                             storage.prepared[i].mesh->metres_per_uv,
                                             view.eye());
        if (grain.layer >= 0 && !grain_bound) {
            if (!storage.grain_tiles)
                storage.grain_tiles = make_grain_tiles();
            glBindTextureUnit(grain_unit, storage.grain_tiles);
            glBindSampler(grain_unit, 0);
            grain_bound = true;
        }
        upload_grain(program, grain);
        submit(batch,
               draws[i],
               storage.prepared[i],
               SelectStaticFinish(draws[i], view.eye()),
               batch.caller ? batch.caller->world_tick : 0);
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

namespace {
// The shadow-caster layout of shadow_map.vert over the buffers of a resident mesh.
void create_caster_layout(MeshObject& mesh, GLuint instances) {
    glCreateVertexArrays(1, &mesh.caster_vao);
    const auto vao = mesh.caster_vao;
    Gl::label_gl_object(GL_VERTEX_ARRAY, mesh.caster_vao, "static_draw_pass.caster_vao");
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
}
} // namespace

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
        glBindTextureUnit(4, texture->second.name);
        glBindSampler(4, filter->second.name);
        set_uniform(batch.program, "u_cutoutUv", uv_transform(binding));
        set_uniform(batch.program, "u_cutoutAlpha", Value(material.base_color[3]));
        set_uniform(batch.program, "u_cutoutCutoff", Value(material.alpha_cutoff));
    }
    auto& instances = storage.caster_instances.name;
    if (!instances) {
        glCreateBuffers(1, &instances);
        Gl::label_gl_object(GL_BUFFER, instances, "static_draw_pass.caster_vbo");
    }
    if (!mesh.caster_vao)
        create_caster_layout(mesh, instances);
    // A fresh store per draw; an earlier draw may still read the previous one.
    glNamedBufferData(instances,
                      static_cast<GLsizeiptr>(group.models.size() * sizeof(glm::mat4)),
                      group.models.data(),
                      GL_STREAM_DRAW);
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
    if (alpha_test == 4) {
        glBindSampler(4, 0);
        glBindTextureUnit(4, 0);
    }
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
        submit(batch, snapshot->draws[index], storage->prepared[index], {});
}
} // namespace Luminumbra::Rendering::Rhi
