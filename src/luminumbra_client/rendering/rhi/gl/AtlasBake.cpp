#include "../AtlasBake.h"
#include "../../AttributedGl.h"
#include "../../ImpostorBake.h"
#include "../../Mesh.h"
#include "../../UploadBudget.h"
#include "../PassResources.h"
#include "KitTexture.h"
#include "LegacyLabels.h"
#include "Resources.h"
#include "app/FrameAttribution.h"
#include "core/Profiler.h"
#include "rendering/TreeAtlasBake.h"

#include <algorithm>
#include <bit>
#include <glad/glad.h>
#include <limits>
#include <span>
#include <utility>

namespace Luminumbra::Rendering {

void DeleteImpostorTextures(unsigned int albedo, unsigned int normal) {
    const GLuint textures[] = {albedo, normal};
    glDeleteTextures(2, textures);
}

// Another device than OpenGL gets the same image: smooth in every direction, and with edges.
static bool upload_to(Rhi::PassResources& device,
                      const StaticTexture& map,
                      unsigned first,
                      Rhi::TextureHandle& image) {
    if (!device.block_compression())
        return false;
    TextureDesc desc;
    desc.width = desc.height = map.mips[first].width;
    desc.format = Rhi::StorageFormat::BC7Unorm;
    desc.min_filter = Rhi::SamplerFilter::LinearMipmapLinear;
    desc.mag_filter = Rhi::SamplerFilter::Linear;
    desc.wrap_s = desc.wrap_t = Rhi::SamplerWrap::ClampToEdge;
    const auto levels = static_cast<u32>(map.mips.size()) - first;
    image = device.create_texture(desc, "tree_impostor", levels);
    for (u32 level = 0; image && level < levels; ++level)
        if (!device.write(image, level, 0, std::as_bytes(std::span(map.mips[first + level].rgba8))))
            return false;
    return bool(image);
}

ImpostorAtlasTextures TreeAtlasBake::upload(unsigned first) const {
    ImpostorAtlasTextures result;
    result.alpha_coverage = coverage;
    result.center = center;
    result.radius = radius;
    result.grid = grid;
    const auto valid = [&](const StaticTexture& map) {
        if (map.storage != StaticStorage::Bc7 || map.encoding != StaticEncoding::Linear ||
            first >= map.mips.size())
            return false;
        auto side = map.mips[first].width;
        if (!ValidTreeAtlasGrid(side, grid) || !std::has_single_bit(side))
            return false;
        for (auto i = first; i < map.mips.size(); ++i) {
            const auto& mip = map.mips[i];
            if (!side || mip.width != side || mip.height != side ||
                mip.rgba8.size() != TreeAtlasLevelBytes(side))
                return false;
            side >>= 1;
        }
        return side == 0;
    };
    if (!coverage.usable() || !valid(albedo) || !valid(normal) ||
        albedo.mips.size() != normal.mips.size()) {
        result.error = error.empty() ? "invalid atlas mip chain" : error;
        return result;
    }
    if (auto* device = Rhi::PassResources::current()) {
        result.imageSide = albedo.mips[first].width;
        result.imagePacked = true;
        result.ok = upload_to(*device, albedo, first, result.albedoImage) &&
                    upload_to(*device, normal, first, result.normalImage);
        if (!result.ok) {
            result.discard();
            result.error = "impostor upload failed";
        }
        return result;
    }
    const Rhi::Gl::TextureUnpack unpack;
    const StaticSampler sampler{
        GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE, GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR};
    const auto uploadMap = [&](const StaticTexture& map, GLuint& name) {
        return Rhi::Gl::UploadSampledTexture(map, sampler, name, "tree_impostor", first);
    };
    if (!uploadMap(albedo, result.albedoTex) || !uploadMap(normal, result.normalTex)) {
        result.discard();
        result.error = "impostor upload failed";
        return result;
    }
    result.ok = true;
    return result;
}

namespace Rhi {

namespace {
// Images of another device need no import: that device knows them by their handles.
AtlasInputs kept_elsewhere(const std::array<TextureHandle, 3>& images) {
    if (!std::ranges::all_of(images, [](auto image) { return PassResources::owner(image); }))
        return {};
    return {images[0], images[1], images[2]};
}
} // namespace

AtlasInputs atlas_inputs(RenderResourceRegistry& registry, const TreeBakeMaterials& materials) {
    if (const auto images = kept_elsewhere(materials.images); images.albedo)
        return images;
    const auto borrow = [&](std::string_view key, u32 name) {
        return Gl::Resources::import_texture(registry, key, name, ViewDimension::Array2D);
    };
    return {borrow("atlas.albedo", materials.albedo),
            borrow("atlas.normal", materials.normal),
            borrow("atlas.surface", materials.surface)};
}

AtlasInputs
atlas_page(RenderResourceRegistry& registry, std::size_t part, const std::array<u32, 3>& names) {
    if (!names[0] && !names[1] && !names[2])
        return {};
    const auto borrow = [&](const char* map, u32 name) {
        return Gl::Resources::import_texture(registry,
                                             "atlas.page" + std::to_string(part) + "." + map,
                                             name,
                                             ViewDimension::Array2D);
    };
    return {borrow("albedo", names[0]), borrow("normal", names[1]), borrow("surface", names[2])};
}

AtlasInputs
atlas_page(RenderResourceRegistry& registry, std::size_t part, const StaticModelTex& maps) {
    if (const auto images = kept_elsewhere(maps.maps); images.albedo)
        return images;
    return atlas_page(registry, part, maps.mapNames);
}

BakedAtlas::BakedAtlas() = default;
BakedAtlas::BakedAtlas(std::unique_ptr<Images> images)
    : images_(std::move(images)) {}
BakedAtlas::~BakedAtlas() = default;
BakedAtlas::BakedAtlas(BakedAtlas&&) noexcept = default;
BakedAtlas& BakedAtlas::operator=(BakedAtlas&&) noexcept = default;

bool BakedAtlas::read_normal_rgb(std::span<u8> pixels, bool include_alpha) const {
    return images_ && images_->read_normal_rgb(pixels, include_alpha);
}

void BakedAtlas::release_to(ImpostorAtlasTextures& result) {
    if (!images_)
        return;
    images_->release_to(result);
    images_.reset();
}

namespace {
// Bake/readback is startup or explicitly requested work, never a frame operation.
// Preserve pixel transfer state as well as the bindings changed by mesh upload.
struct BakeGlState {
    GLint program{}, vao{}, array_buffer{}, draw_fbo{}, read_fbo{}, renderbuffer{}, active{};
    GLint depth_func{}, clip_origin{}, clip_depth{}, pack_buffer{}, unpack_buffer{};
    GLboolean depth_mask{};
    std::array<GLint, 4> viewport{};
    std::array<GLfloat, 4> clear_color{};
    std::array<std::array<GLboolean, 4>, 2> color_masks{};
    std::array<GLboolean, 2> blends{};
    GLboolean scissor{};
    GLdouble clear_depth{};
    std::array<GLint, 3> texture_arrays{}, samplers{};
    static constexpr auto pack_names = std::to_array<GLenum>({GL_PACK_ALIGNMENT,
                                                              GL_PACK_ROW_LENGTH,
                                                              GL_PACK_SKIP_ROWS,
                                                              GL_PACK_SKIP_PIXELS,
                                                              GL_PACK_IMAGE_HEIGHT,
                                                              GL_PACK_SKIP_IMAGES,
                                                              GL_PACK_SWAP_BYTES,
                                                              GL_PACK_LSB_FIRST});
    static constexpr std::array<GLenum, 5> enable_names{
        GL_DEPTH_TEST, GL_CULL_FACE, GL_RASTERIZER_DISCARD, GL_COLOR_LOGIC_OP, GL_FRAMEBUFFER_SRGB};
    std::array<GLint, pack_names.size()> pack_values{};
    std::array<GLboolean, enable_names.size()> enable_values{};

    BakeGlState(const BakeGlState&) = delete;
    BakeGlState& operator=(const BakeGlState&) = delete;
    BakeGlState() {
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &array_buffer);
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_fbo);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_fbo);
        glGetIntegerv(GL_RENDERBUFFER_BINDING, &renderbuffer);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        glGetIntegerv(GL_DEPTH_FUNC, &depth_func);
        glGetIntegerv(GL_CLIP_ORIGIN, &clip_origin);
        glGetIntegerv(GL_CLIP_DEPTH_MODE, &clip_depth);
        glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask);
        glGetIntegerv(GL_VIEWPORT, viewport.data());
        glGetFloatv(GL_COLOR_CLEAR_VALUE, clear_color.data());
        for (GLuint attachment = 0; attachment < color_masks.size(); ++attachment) {
            glGetBooleani_v(GL_COLOR_WRITEMASK, attachment, color_masks[attachment].data());
            blends[attachment] = glIsEnabledi(GL_BLEND, attachment);
        }
        scissor = glIsEnabledi(GL_SCISSOR_TEST, 0);
        glGetDoublev(GL_DEPTH_CLEAR_VALUE, &clear_depth);
        glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack_buffer);
        glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpack_buffer);
        for (std::size_t i = 0; i < pack_names.size(); ++i) {
            glGetIntegerv(pack_names[i], &pack_values[i]);
            glPixelStorei(pack_names[i], i == 0 ? 1 : 0);
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        for (std::size_t i = 0; i < enable_names.size(); ++i) {
            enable_values[i] = glIsEnabled(enable_names[i]);
        }
        for (GLuint unit = 0; unit < texture_arrays.size(); ++unit) {
            glActiveTexture(GL_TEXTURE0 + unit);
            glGetIntegerv(GL_TEXTURE_BINDING_2D_ARRAY, &texture_arrays[unit]);
            glGetIntegeri_v(GL_SAMPLER_BINDING, unit, &samplers[unit]);
            glBindSampler(unit, 0);
        }
    }
    ~BakeGlState() {
        for (GLuint unit = 0; unit < texture_arrays.size(); ++unit) {
            glActiveTexture(GL_TEXTURE0 + unit);
            glBindTexture(GL_TEXTURE_2D_ARRAY, static_cast<GLuint>(texture_arrays[unit]));
            glBindSampler(unit, static_cast<GLuint>(samplers[unit]));
        }
        glActiveTexture(static_cast<GLenum>(active));
        AttributedGl::UseProgram(glUseProgram, static_cast<GLuint>(program));
        glBindVertexArray(static_cast<GLuint>(vao));
        glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(array_buffer));
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(draw_fbo));
        glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(read_fbo));
        glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(renderbuffer));
        glDepthFunc(static_cast<GLenum>(depth_func));
        glDepthMask(depth_mask);
        glClipControl(static_cast<GLenum>(clip_origin), static_cast<GLenum>(clip_depth));
        glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        glClearColor(clear_color[0], clear_color[1], clear_color[2], clear_color[3]);
        glClearDepth(clear_depth);
        for (GLuint attachment = 0; attachment < color_masks.size(); ++attachment) {
            const auto& mask = color_masks[attachment];
            glColorMaski(attachment, mask[0], mask[1], mask[2], mask[3]);
            if (blends[attachment]) {
                glEnablei(GL_BLEND, attachment);
            } else {
                glDisablei(GL_BLEND, attachment);
            }
        }
        if (scissor) {
            glEnablei(GL_SCISSOR_TEST, 0);
        } else {
            glDisablei(GL_SCISSOR_TEST, 0);
        }
        for (std::size_t i = 0; i < enable_names.size(); ++i) {
            if (enable_values[i]) {
                glEnable(enable_names[i]);
            } else {
                glDisable(enable_names[i]);
            }
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(pack_buffer));
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(unpack_buffer));
        for (std::size_t i = 0; i < pack_names.size(); ++i) {
            glPixelStorei(pack_names[i], pack_values[i]);
        }
    }
};

} // namespace

const AtlasInputs& part_maps(const AtlasBake& command, const AtlasPart& part) {
    const auto& own = part.maps;
    return own.albedo || own.normal || own.surface ? own : command.inputs;
}

bool can_bake(const AtlasBake& command, const std::array<AtlasLayers, 3>& layers) {
    const int grid = command.grid;
    const int tile = command.tile;
    if (grid <= 0 || grid > kImpostorMaxGrid || tile <= 0 || tile > kImpostorMaxAtlasSide / grid ||
        command.views.size() != static_cast<std::size_t>(grid * grid) ||
        command.rgba.size() != ImpostorRgbaBytes(grid * tile, grid * tile, grid))
        return false;

    for (std::size_t i = 0; i < layers.size(); ++i) {
        const auto& part = command.parts[i];
        if (part.absent)
            continue;
        const auto [albedo, normal, surface] = layers[i];
        constexpr auto limit = std::numeric_limits<std::int32_t>::max();
        std::size_t bytes = 0;
        if (part.layer < 0 || part.layer >= albedo || part.layer >= surface ||
            part.normal_layer < 0 || part.normal_layer >= normal || part.vertices.empty() ||
            part.vertices.size() > limit || part.indices.empty() || part.indices.size() > limit ||
            part.indices.size() % 3 != 0 ||
            !mesh_upload_bytes(part.vertices.size(), sizeof(Vertex), part.indices.size(), bytes) ||
            std::ranges::any_of(part.indices,
                                [&](u32 index) { return index >= part.vertices.size(); }))
            return false;
    }
    return !std::ranges::all_of(command.parts, &AtlasPart::absent);
}

AtlasShader atlas_shader() {
    const char* kVert = R"GLSL(#version 450 core
layout(location=0) in vec3 aPos;
layout(location=1) in vec3 aNorm;
layout(location=2) in vec2 aUV;
uniform mat4 uMVP;
out vec2 vUV;
out vec3 vNorm;
out vec3 vPos;
out float vShare;
void main() {
    vUV = aUV; vNorm = aNorm; vPos = aPos; gl_Position = uMVP * vec4(aPos, 1.0);
    vShare = clamp(length(aNorm) - 1.0, 0.0, 1.0);
}
)GLSL";
    const char* kFrag = R"GLSL(#version 450 core
in vec2 vUV;
in vec3 vNorm;
in vec3 vPos;
in float vShare;
uniform int uLeafLight;
uniform float uTransmitted;
uniform sampler2DArray uTex;
uniform sampler2DArray uNormals;
uniform sampler2DArray uSurface;
uniform int uLayer;
uniform int uNormalLayer;
uniform int uAlphaTest;
uniform int uDoubleSided;
layout(location=0) out vec4 oAlbedo;
layout(location=1) out vec4 oNormal;
vec2 encodeNormal(vec3 n) {
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    vec2 p = n.xy;
    if (n.z < 0.0) p = (1.0 - abs(p.yx)) * (step(0.0, p.xy) * 2.0 - 1.0);
    return p * 0.5 + 0.5;
}
void main() {
    vec4 color = texture(uTex, vec3(vUV, float(uLayer)));
    if (uAlphaTest == 1 && color.a < 0.5) discard;
    vec3 normal = normalize(vNorm);
    vec3 tn = texture(uNormals, vec3(vUV, float(uNormalLayer))).xyz * 2.0 - 1.0;
    vec3 dp1 = dFdx(vPos), dp2 = dFdy(vPos);
    vec2 duv1 = dFdx(vUV), duv2 = dFdy(vUV);
    vec3 perpendicular2 = cross(dp2, normal), perpendicular1 = cross(normal, dp1);
    vec3 tangent = perpendicular2 * duv1.x + perpendicular1 * duv2.x;
    vec3 bitangent = perpendicular2 * duv1.y + perpendicular1 * duv2.y;
    float extent = max(dot(tangent, tangent), dot(bitangent, bitangent));
    if (extent > 1e-12) {
        float scale = inversesqrt(extent);
        normal = normalize(tangent * (tn.x * scale) + bitangent * (tn.y * scale) + normal * tn.z);
    }
    if (uDoubleSided == 1 && !gl_FrontFacing) normal = -normal;
    vec3 surface = texture(uSurface, vec3(vUV, float(uLayer))).rgb;
    // Both atlases have zero outside the silhouette. Coverage in albedo alpha
    // lets the runtime undo the black contribution after bilinear filtering.
    oAlbedo = vec4(color.rgb, 1.0);
    float lane = uLeafLight == 1 ? uTransmitted * vShare * color.a : surface.g;
    oNormal = vec4(encodeNormal(normal), lane, surface.r);
}
)GLSL";
    return {kVert, kFrag};
}

namespace {
AttributedGl::Program CompileBakeProgram(std::string& err) {
    const Luminumbra::Client::Attribution::PhaseScope shader_phase(
        Luminumbra::Client::Attribution::Phase::ShaderLoad);
    const auto [kVert, kFrag] = atlas_shader();
    auto compile = [&](GLenum type, const char* src) -> GLuint {
        GLuint s = glCreateShader(type);
        if (!s) {
            err = "shader creation failed";
            return 0;
        }
        glShaderSource(s, 1, &src, nullptr);
        {
            LUMIN_PROFILE_ZONE_N("Shader compile");
            glCompileShader(s);
        }
        GLint ok = 0;
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[512];
            glGetShaderInfoLog(s, sizeof(log), nullptr, log);
            err = log;
            glDeleteShader(s);
            return 0;
        }
        return s;
    };
    GLuint vs = compile(GL_VERTEX_SHADER, kVert);
    if (!vs)
        return {};
    GLuint fs = compile(GL_FRAGMENT_SHADER, kFrag);
    if (!fs) {
        glDeleteShader(vs);
        return {};
    }
    auto prog = AttributedGl::CreateProgram(glCreateProgram);
    if (!prog) {
        glDeleteShader(vs);
        glDeleteShader(fs);
        err = "program creation failed";
        return {};
    }
    Gl::label_gl_object(GL_PROGRAM, prog, "shader.impostor_bake");
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    {
        LUMIN_PROFILE_ZONE_N("Shader link");
        glLinkProgram(prog);
    }
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
        err = log;
        AttributedGl::DeleteProgram(glDeleteProgram, prog);
        return {};
    }
    return prog;
}

struct Materials {
    GLuint albedo, normal, surface;
};

bool resolve(const AtlasBake& command, std::array<Materials, 3>& materials) {
    const auto texture = [&](TextureHandle handle) {
        return Gl::Resources::sampled_name(command.resources, handle, ViewDimension::Array2D);
    };
    const auto layers = [](GLuint name, bool color) {
        if (!name || !glIsTexture(name))
            return 0;
        GLint target = 0, format = 0, depth = 0;
        glGetTextureParameteriv(name, GL_TEXTURE_TARGET, &target);
        if (target != GL_TEXTURE_2D_ARRAY)
            return 0;
        glGetTextureLevelParameteriv(name, 0, GL_TEXTURE_INTERNAL_FORMAT, &format);
        if (format != GL_RGBA8 && format != GL_COMPRESSED_RGBA_BPTC_UNORM &&
            !(color &&
              (format == GL_SRGB8_ALPHA8 || format == GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM)))
            return 0;
        glGetTextureLevelParameteriv(name, 0, GL_TEXTURE_DEPTH, &depth);
        return depth;
    };
    std::array<AtlasLayers, 3> counts{};
    for (std::size_t i = 0; i < counts.size(); ++i) {
        const auto& maps = part_maps(command, command.parts[i]);
        materials[i] = {texture(maps.albedo), texture(maps.normal), texture(maps.surface)};
        counts[i] = {layers(materials[i].albedo, true),
                     layers(materials[i].normal, false),
                     layers(materials[i].surface, false)};
    }
    return can_bake(command, counts);
}

struct Colors final : BakedAtlas::Images {
    GLuint albedo = 0, normal = 0;
    int side = 0;

    ~Colors() override {
        if (albedo || normal)
            DeleteImpostorTextures(albedo, normal);
    }
    bool read_normal_rgb(std::span<u8> pixels, bool include_alpha) const override {
        const auto channels = include_alpha ? 4u : 3u;
        if (pixels.size() != ImpostorRgbaBytes(side, side, 1) / 4 * channels)
            return false;
        const BakeGlState gl_state;
        glGetTextureImage(normal,
                          0,
                          include_alpha ? GL_RGBA : GL_RGB,
                          GL_UNSIGNED_BYTE,
                          static_cast<GLsizei>(pixels.size()),
                          pixels.data());
        return true;
    }
    void release_to(ImpostorAtlasTextures& result) override {
        result.albedoTex = std::exchange(albedo, 0);
        result.normalTex = std::exchange(normal, 0);
    }
};

struct BakeTarget {
    BakeTarget() = default;
    BakeTarget(const BakeTarget&) = delete;
    BakeTarget& operator=(const BakeTarget&) = delete;

    GLuint fbo = 0, depthRb = 0;
    AttributedGl::Program prog;

    ~BakeTarget() {
        if (fbo)
            glDeleteFramebuffers(1, &fbo);
        if (depthRb)
            glDeleteRenderbuffers(1, &depthRb);
        if (prog)
            AttributedGl::DeleteProgram(glDeleteProgram, prog);
    }

    bool create(GLuint& albedo, GLuint& normal, int atlas) {
        glGenFramebuffers(1, &fbo);
        if (!fbo)
            return false;
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        Gl::label_gl_object(GL_FRAMEBUFFER, fbo, "impostor_bake.fbo");
        auto makeColor = [&](GLuint& tex, GLenum attach) {
            glCreateTextures(GL_TEXTURE_2D, 1, &tex);
            if (!tex)
                return;
            Gl::label_gl_object(GL_TEXTURE, tex, "impostor_bake.tex");
            glTextureStorage2D(tex, 1, GL_RGBA8, atlas, atlas);
            glTextureParameteri(tex, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTextureParameteri(tex, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTextureParameteri(tex, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTextureParameteri(tex, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glFramebufferTexture2D(
                GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + attach, GL_TEXTURE_2D, tex, 0);
        };
        makeColor(albedo, 0);
        makeColor(normal, 1);
        if (!albedo || !normal)
            return false;
        const GLenum drawBufs[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
        glDrawBuffers(2, drawBufs);
        glGenRenderbuffers(1, &depthRb);
        if (!depthRb)
            return false;
        glBindRenderbuffer(GL_RENDERBUFFER, depthRb);
        Gl::label_gl_object(GL_RENDERBUFFER, depthRb, "impostor_bake.depthrb");
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT32F, atlas, atlas);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depthRb);
        return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    }
};

} // namespace

BakedAtlas Gl::bake_atlas(const AtlasBake& command, std::string& error) {
    std::array<Materials, 3> materials{};
    if (!resolve(command, materials)) {
        error = "invalid impostor atlas input";
        return {};
    }

    const BakeGlState gl_state;
    std::array<SceneGeometry, 3> meshes;
    std::array<GLuint, 3> vaos{};
    for (std::size_t i = 0; i < meshes.size(); ++i) {
        const auto& part = command.parts[i];
        if (part.absent)
            continue;
        meshes[i] = SceneGeometry::upload(part.vertices, part.indices);
        vaos[i] = Resources::mesh_names(meshes[i].handle()).vao;
        if (!vaos[i]) {
            error = "failed to upload tree part";
            return {};
        }
    }
    BakeTarget target;
    target.prog = CompileBakeProgram(error);
    const auto prog = target.prog;
    if (!prog) {
        error = "bake shader: " + error;
        return {};
    }

    const int n = command.grid;
    const int tile = command.tile;
    const int atlas = n * tile;
    auto colors = std::make_unique<Colors>();
    auto& out = *colors;
    out.side = atlas;
    if (!target.create(out.albedo, out.normal, atlas)) {
        error = "impostor atlas FBO incomplete";
        return {};
    }

    AttributedGl::UseProgram(glUseProgram, prog);
    const GLint locMVP = glGetUniformLocation(prog, "uMVP");
    const GLint locLayer = glGetUniformLocation(prog, "uLayer");
    const GLint locNormal = glGetUniformLocation(prog, "uNormalLayer");
    const GLint locAlpha = glGetUniformLocation(prog, "uAlphaTest");
    const GLint locDoubleSided = glGetUniformLocation(prog, "uDoubleSided");
    glUniform1i(glGetUniformLocation(prog, "uSurface"), 2);
    glUniform1i(glGetUniformLocation(prog, "uTex"), 0);
    glUniform1i(glGetUniformLocation(prog, "uNormals"), 1);
    glUniform1i(glGetUniformLocation(prog, "uLeafLight"), command.leaf_light ? 1 : 0);
    const GLint locTransmitted = glGetUniformLocation(prog, "uTransmitted");
    glActiveTexture(GL_TEXTURE0);
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glClearDepth(0.0);
    glDepthFunc(GL_GREATER);
    glDepthMask(GL_TRUE);
    for (const GLenum capability :
         std::array<GLenum, 3>{GL_RASTERIZER_DISCARD, GL_COLOR_LOGIC_OP, GL_FRAMEBUFFER_SRGB}) {
        glDisable(capability);
    }
    glDisablei(GL_SCISSOR_TEST, 0);
    for (GLuint attachment = 0; attachment < 2; ++attachment) {
        glDisablei(GL_BLEND, attachment);
        glColorMaski(attachment, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    }
    glEnable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glViewport(0, 0, atlas, atlas);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    std::size_t view = 0;
    for (int j = 0; j < n; ++j) {
        for (int i = 0; i < n; ++i) {
            const auto& mvp = command.views[view++];
            glViewport(i * tile, j * tile, tile, tile);
            glUniformMatrix4fv(locMVP, 1, GL_FALSE, &mvp[0][0]);
            for (std::size_t index = 0; index < command.parts.size(); ++index) {
                const auto& lp = command.parts[index];
                if (lp.absent)
                    continue;
                glUniform1i(locLayer, lp.layer);
                glUniform1i(locAlpha, lp.alpha_test ? 1 : 0);
                glUniform1i(locDoubleSided, lp.double_sided ? 1 : 0);
                glUniform1i(locNormal, lp.normal_layer);
                glUniform1f(locTransmitted, lp.transmitted_light);
                const auto& maps = materials[index];
                glBindTextureUnit(0, maps.albedo);
                glBindTextureUnit(1, maps.normal);
                glBindTextureUnit(2, maps.surface);
                glBindVertexArray(vaos[index]);
                AttributedGl::Submit(glDrawElements,
                                     static_cast<GLenum>(GL_TRIANGLES),
                                     static_cast<GLsizei>(lp.indices.size()),
                                     static_cast<GLenum>(GL_UNSIGNED_INT),
                                     nullptr);
            }
        }
    }
    glBindVertexArray(0);
    // DSA keeps texture bindings intact. Zero-initialized storage fails closed
    // (empty coverage) if the driver cannot supply the readback.
    glGetTextureImage(out.albedo,
                      0,
                      GL_RGBA,
                      GL_UNSIGNED_BYTE,
                      static_cast<GLsizei>(command.rgba.size()),
                      command.rgba.data());
    return BakedAtlas(std::move(colors));
}

} // namespace Rhi
} // namespace Luminumbra::Rendering
