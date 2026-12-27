#include "../ShadowDraw.h"

#include "../../AttributedGl.h"
#include "../../FarWorldReplay.h"
#include "../../RenderInputs.h"
#include "../../passes/PassUniformLocations.h"
#include "../PassResources.h"
#include "../Program.h"
#include "Resources.h"
#include "core/Log.h"

#include <algorithm>
#include <array>
#include <glad/glad.h>

namespace Luminumbra::Rendering::Rhi {
namespace {
using Gl::program_name;
using Gl::Resources;
constexpr auto depth_key = "shadow_depth_cascades";
constexpr auto background_key = "shadow_background";
constexpr auto tint_key = "shadow_tint_cascades";
constexpr auto quad_key = "shadow_quad";
constexpr auto local_depth_key = "local_shadow_depth";
constexpr auto local_target_key = "local_shadow_fbo";

TextureDesc cascade_desc(u32 resolution, bool depth) {
    TextureDesc desc;
    desc.width = desc.height = resolution;
    desc.layers = ShadowMap::CASCADE_COUNT;
    desc.format = depth ? StorageFormat::Depth32F : StorageFormat::RGBA8Unorm;
    desc.min_filter = desc.mag_filter = depth ? SamplerFilter::Nearest : SamplerFilter::Linear;
    desc.wrap_s = desc.wrap_t = SamplerWrap::ClampToBorder;
    desc.has_border_color = true;
    std::ranges::fill(desc.border_color, 1.f);
    desc.expected_layout = depth ? "depth_attachment" : "color_attachment";
    desc.debug_label = depth ? "shadow.depth_cascades" : "shadow.tint_cascades";
    return desc;
}

struct Atlas {
    GLuint depth, tint, depth_target, tint_target;
};

bool current(const RenderResourceRegistry& registry, ShadowTargets targets, u32 size) {
    const auto matches = [&](const char* key, TextureHandle texture, StorageFormat format) {
        const auto* desc = registry.owned_texture_desc(key);
        return desc && desc->width == size && desc->height == size &&
               desc->layers == ShadowMap::CASCADE_COUNT && desc->format == format &&
               registry.texture(key) == texture;
    };
    return matches(depth_key, targets.depth, StorageFormat::Depth32F) &&
           matches(tint_key, targets.tint, StorageFormat::RGBA8Unorm) &&
           registry.fbo("shadow_fbo") == targets.depth_target &&
           registry.fbo("shadow_tint_fbo") == targets.tint_target;
}

bool resolve(const RenderResourceRegistry& registry,
             ShadowTargets targets,
             u32 size,
             Atlas& atlas) {
    if (!current(registry, targets, size))
        return false;
    atlas = {Resources::sampled_name(registry, targets.depth, ViewDimension::Array2D),
             Resources::sampled_name(registry, targets.tint, ViewDimension::Array2D),
             Resources::name(registry, targets.depth_target),
             Resources::name(registry, targets.tint_target)};
    return atlas.depth && atlas.tint && atlas.depth_target && atlas.tint_target &&
           atlas.depth != atlas.tint && atlas.depth_target != atlas.tint_target;
}

void attach_tint(const Atlas& atlas, int layer) {
    // Never mix a single color layer with a layered depth attachment.
    glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, atlas.tint, 0, layer);
    glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, atlas.depth, 0, layer);
}

void clear_tint(const Atlas& atlas) {
    // Startup and resize may follow UI rendering. Clear the entire atlas.
    const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    GLboolean mask[4]{};
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glBindFramebuffer(GL_FRAMEBUFFER, atlas.tint_target);
    glClearColor(1, 1, 1, 1);
    for (int i = 0; i < ShadowMap::CASCADE_COUNT; ++i) {
        attach_tint(atlas, i);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glColorMask(mask[0], mask[1], mask[2], mask[3]);
    if (scissor)
        glEnable(GL_SCISSOR_TEST);
}

bool publish(const RenderResourceRegistry& registry, ShadowMap& map, u32 resolution) {
    const ShadowTargets targets{registry.texture(depth_key),
                                registry.texture(tint_key),
                                registry.fbo("shadow_fbo"),
                                registry.fbo("shadow_tint_fbo")};
    if (auto* device = PassResources::owner(targets.tint)) {
        // Shadow draws look for the images by their handles, so there are no names to find.
        if (!current(registry, targets, resolution) || !device->clear(targets.tint, 1))
            return false;
    } else {
        Atlas atlas{};
        if (!resolve(registry, targets, resolution, atlas))
            return false;
        clear_tint(atlas);
    }
    map.targets = targets;
    map.resolution = resolution;
    map.owner = &registry;
    return true;
}

void release(RenderResourceRegistry& registry, ShadowTargets targets) {
    (void)registry.release(targets.tint_target);
    (void)registry.release(targets.tint);
    (void)registry.release(targets.depth_target);
    (void)registry.release(targets.depth);
}

// Validate the borrowed position stream once at import. The pipeline owns
// this immutable quad and keeps both objects alive for the borrow.
bool valid_quad(GLuint vao) {
    if (!glIsVertexArray(vao))
        return false;
    const auto attribute = [vao](GLuint index, GLenum key) {
        GLint result = 0;
        glGetVertexArrayIndexediv(vao, index, key, &result);
        return result;
    };
    if (!attribute(0, GL_VERTEX_ATTRIB_ARRAY_ENABLED) ||
        attribute(0, GL_VERTEX_ATTRIB_ARRAY_TYPE) != GL_FLOAT ||
        attribute(0, GL_VERTEX_ATTRIB_ARRAY_SIZE) != 3 ||
        attribute(0, GL_VERTEX_ATTRIB_ARRAY_INTEGER))
        return false;
    const auto binding = static_cast<GLuint>(attribute(0, GL_VERTEX_ATTRIB_BINDING));
    const auto buffer = static_cast<GLuint>(attribute(binding, GL_VERTEX_BINDING_BUFFER));
    const GLint64 stride = attribute(binding, GL_VERTEX_BINDING_STRIDE);
    const GLint64 relative = attribute(0, GL_VERTEX_ATTRIB_RELATIVE_OFFSET);
    constexpr GLint64 width = 3 * sizeof(float);
    if (!buffer || attribute(binding, GL_VERTEX_BINDING_DIVISOR) || stride < width ||
        relative < 0 || relative > stride - width)
        return false;
    GLint64 offset = 0, bytes = 0;
    glGetVertexArrayIndexed64iv(vao, binding, GL_VERTEX_BINDING_OFFSET, &offset);
    glGetNamedBufferParameteri64v(buffer, GL_BUFFER_SIZE, &bytes);
    return offset >= 0 && bytes >= offset && bytes - offset >= relative + 5 * stride + width;
}

struct TerrainParameters {
    GLint origin, matrix;
};
struct TintParameters {
    GLint model, color, thickness, matrix;
};

// Verify the loose setter's type on a generation miss, before changing state.
GLint location(GLuint program, const char* name, GLenum type) {
    const auto index = glGetProgramResourceIndex(program, GL_UNIFORM, name);
    if (index == GL_INVALID_INDEX)
        return -1;
    const GLenum property = GL_TYPE;
    GLint actual = 0;
    glGetProgramResourceiv(program, GL_UNIFORM, index, 1, &property, 1, nullptr, &actual);
    return static_cast<GLenum>(actual) == type ? glGetUniformLocation(program, name) : -1;
}

struct DepthParameters {
    TerrainParameters terrain{};
    GLint caster = -1;
};

// Checks the programs before anything is drawn.
template<class Cache>
bool depth_parameters(Cache& cache, const ShadowLayers& draw, DepthParameters& found) {
    const auto terrain_program = program_name(draw.terrain);
    if (!terrain_program || !draw.caller.valid() || draw.matrices.size() < draw.layers.size())
        return false;
    found.terrain = cache.terrain.Get(draw.terrain, [&] {
        return TerrainParameters{location(terrain_program, "u_useInstanceOrigin", GL_INT),
                                 location(terrain_program, "u_lightSpaceMatrix", GL_FLOAT_MAT4)};
    });
    if (found.terrain.origin < 0 || found.terrain.matrix < 0)
        return false;
    if (std::ranges::none_of(draw.layers, &ShadowLayer::caster))
        return true;
    const auto caster_program = program_name(draw.caster);
    if (!caster_program)
        return false;
    found.caster = cache.caster.Get(
        draw.caster, [&] { return location(caster_program, "u_lightSpaceMatrix", GL_FLOAT_MAT4); });
    return found.caster >= 0;
}

void draw_depth(const ShadowLayers& draw,
                GLuint image,
                GLuint target,
                DepthParameters found,
                GLuint background = 0) {
    glClipControl(GL_LOWER_LEFT, GL_NEGATIVE_ONE_TO_ONE);
    const auto size = static_cast<GLsizei>(draw.resolution);
    glViewport(0, 0, size, size);
    glBindFramebuffer(GL_FRAMEBUFFER, target);
    PreserveReplayObject(ReplayObjectKind::LayerFramebuffer, target);
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glDepthFunc(GL_LESS);
    glClearDepth(1.0);
    glCullFace(GL_FRONT);
    bind_program(draw.terrain);
    glUniform1i(found.terrain.origin, 1);
    for (std::size_t index = 0; index < draw.layers.size(); ++index) {
        if (!draw.layers[index].depth)
            continue;
        const auto i = static_cast<int>(index);
        glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, image, 0, i);
        const auto load = draw.layers[index].load;
        if (load == ShadowLoad::Clear) {
            glClear(GL_DEPTH_BUFFER_BIT);
            glUniformMatrix4fv(found.terrain.matrix, 1, GL_FALSE, &draw.matrices[index][0][0]);
            draw.submit_terrain(i);
        } else if (load == ShadowLoad::Save || load == ShadowLoad::Restore) {
            const bool save = load == ShadowLoad::Save;
            glCopyImageSubData(save ? image : background,
                               GL_TEXTURE_2D_ARRAY,
                               0,
                               0,
                               0,
                               i,
                               save ? background : image,
                               GL_TEXTURE_2D_ARRAY,
                               0,
                               0,
                               0,
                               i,
                               size,
                               size,
                               1);
        }
        if (draw.layers[index].caster) {
            bind_program(draw.caster);
            glUniformMatrix4fv(found.caster, 1, GL_FALSE, &draw.matrices[index][0][0]);
            draw.submit_caster(i);
            glCullFace(GL_FRONT);
            if (draw.caller.cull_enabled)
                glEnable(GL_CULL_FACE);
            else
                glDisable(GL_CULL_FACE);
            bind_program(draw.terrain);
        }
    }
    glCullFace(GL_BACK);
}

void draw_tint(const ShadowDraw& draw, const Atlas& atlas, GLuint quad, TintParameters tint) {
    glBindFramebuffer(GL_FRAMEBUFFER, atlas.tint_target);
    PreserveReplayObject(ReplayObjectKind::LayerFramebuffer, atlas.tint_target);
    glClearColor(1, 1, 1, 1);
    glDepthMask(GL_FALSE);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_DST_COLOR, GL_ZERO);
    if (quad)
        bind_program(draw.tint);
    for (int i = 0; i < ShadowMap::CASCADE_COUNT; ++i) {
        const auto index = static_cast<std::size_t>(i);
        if (!draw.layers[index].tint)
            continue;
        attach_tint(atlas, i);
        glDisable(GL_BLEND);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_BLEND);
        if (!quad)
            continue;
        glUniformMatrix4fv(tint.matrix, 1, GL_FALSE, &draw.matrices[index][0][0]);
        glBindVertexArray(quad);
        for (const GlassPaneItem& pane : draw.panes) {
            glUniformMatrix4fv(tint.model, 1, GL_FALSE, &pane.model[0][0]);
            glUniform3fv(tint.color, 1, &pane.tint[0]);
            glUniform1f(tint.thickness, pane.thickness);
            AttributedGl::Submit(glDrawArrays, GLenum{GL_TRIANGLES}, 0, 6);
        }
        glBindVertexArray(0);
    }
    glDisable(GL_BLEND);
    glEnable(GL_CULL_FACE);
    glDepthMask(GL_TRUE);
}
} // namespace

TextureHandle
create_shadow_background(RenderResourceRegistry& registry, u32 resolution, u32 layers) {
    auto desc = cascade_desc(resolution, true);
    desc.layers = layers;
    desc.debug_label = "shadow.background";
    return registry.create_texture(background_key, desc);
}

bool ShadowLayers::valid_loads(const RenderResourceRegistry& registry) const {
    const auto* desc = background ? registry.owned_texture_desc(background_key) : nullptr;
    if (background && (!desc || registry.texture(background_key) != background ||
                       desc->format != StorageFormat::Depth32F || desc->width != resolution ||
                       desc->height != resolution)) {
        return false;
    }
    bool needsBackground = false;
    for (std::size_t i = 0; i < layers.size(); ++i) {
        const auto& layer = layers[i];
        if (layer.caster && !layer.depth) {
            return false;
        }
        if (layer.load == ShadowLoad::Clear) {
            continue;
        }
        if (layers.size() != ShadowMap::CASCADE_COUNT || !layer.depth) {
            return false;
        }
        if (layer.load != ShadowLoad::Keep) {
            if (!desc || i >= desc->layers) {
                return false;
            }
            needsBackground = true;
        }
    }
    return !background || needsBackground;
}

bool init_shadow_map(RenderResourceRegistry& registry, ShadowMap& map) {
    ShadowTargets targets;
    targets.depth = registry.create_texture(depth_key, cascade_desc(map.resolution, true));
    if (!targets.depth)
        return false;
    FboDesc depth;
    depth.attachments = {{AttachmentAspect::Depth, depth_key}};
    depth.no_color = true;
    depth.debug_label = "shadow.fbo";
    targets.depth_target = registry.create_fbo("shadow_fbo", depth);
    if (!targets.depth_target) {
        LUMINUMBRA_CORE_ERROR("Shadow Map FBO not complete!");
        release(registry, targets);
        return false;
    }
    targets.tint = registry.create_texture(tint_key, cascade_desc(map.resolution, false));
    if (!targets.tint) {
        release(registry, targets);
        return false;
    }
    FboDesc tint;
    tint.attachments = {{AttachmentAspect::Color0, tint_key}, {AttachmentAspect::Depth, depth_key}};
    tint.debug_label = "shadow.tint_fbo";
    targets.tint_target = registry.create_fbo("shadow_tint_fbo", tint);
    if (!targets.tint_target || !publish(registry, map, map.resolution)) {
        LUMINUMBRA_CORE_ERROR("Shadow tint FBO not complete!");
        release(registry, targets);
        return false;
    }
    return true;
}

bool set_shadow_resolution(RenderResourceRegistry& registry, ShadowMap& map, u32 resolution) {
    if (resolution != 1024 && resolution != 1536 && resolution != 2048)
        return false;
    if (map.resolution == resolution)
        return true;
    if (!map.targets.depth_target) {
        map.resolution = resolution;
        return true;
    }
    // A scene-wide transaction may already have replaced both generations.
    const auto* depth = registry.owned_texture_desc(depth_key);
    const auto* tint = registry.owned_texture_desc(tint_key);
    if (!depth || !tint)
        return false;
    if (depth->width != resolution || depth->height != resolution || tint->width != resolution ||
        tint->height != resolution) {
        const std::array extents{
            RenderResourceRegistry::TargetExtent{depth_key, resolution, resolution},
            RenderResourceRegistry::TargetExtent{tint_key, resolution, resolution}};
        Atlas old{};
        const bool known = PassResources::owner(map.targets.tint)
                               ? current(registry, map.targets, map.resolution)
                               : resolve(registry, map.targets, map.resolution, old);
        if (!known || !registry.replace_targets(extents))
            return false;
    }
    return publish(registry, map, resolution);
}

void destroy_shadow_map(RenderResourceRegistry& registry, ShadowMap& map) {
    release(registry, map.targets);
    // Retire the borrow before the pipeline can recycle the VAO name.
    (void)registry.release(Resources::imported_geometry(registry, quad_key));
    map.targets = {};
    map.owner = nullptr;
}

GeometryHandle shadow_quad(RenderResourceRegistry& registry, const ShadowPassInput& input) {
    return registry.valid(input.pane) ? input.pane : GeometryHandle{};
}

LocalShadowTargets create_local_shadow(RenderResourceRegistry& registry, u32 resolution) {
    auto desc = cascade_desc(resolution, true);
    desc.layers = kLocalShadowFaces;
    desc.debug_label = "shadow.local_depth";
    LocalShadowTargets made{registry.create_texture(local_depth_key, desc), {}};
    if (!made.depth)
        return {};
    FboDesc target;
    target.attachments = {{AttachmentAspect::Depth, local_depth_key}};
    target.no_color = true;
    target.debug_label = "shadow.local_fbo";
    made.target = registry.create_fbo(local_target_key, target);
    if (!made.target)
        destroy_local_shadow(registry, made);
    return made;
}

void destroy_local_shadow(RenderResourceRegistry& registry, LocalShadowTargets& targets) {
    (void)registry.release(targets.target);
    (void)registry.release(targets.depth);
    targets = {};
}

struct ShadowParameters::Storage {
    PassParameterCache<ProgramHandle, TerrainParameters> terrain;
    PassParameterCache<ProgramHandle, GLint> caster;
    PassParameterCache<ProgramHandle, TintParameters> tint;
};

ShadowParameters::ShadowParameters()
    : storage_(std::make_unique<Storage>()) {}
ShadowParameters::~ShadowParameters() = default;

bool Gl::draw_shadow(const ShadowDraw& draw) {
    Atlas atlas{};
    const auto depth_layers = draw.depth_layers();
    auto& cache = *draw.parameters.storage_;
    DepthParameters depth;
    if (!depth_layers.valid_loads(draw.resources) ||
        !depth_parameters(cache, depth_layers, depth) ||
        !resolve(draw.resources, draw.targets, draw.resolution, atlas)) {
        return false;
    }
    GLuint background = 0;
    if (draw.background) {
        background =
            Resources::sampled_name(draw.resources, draw.background, ViewDimension::Array2D);
        if (!background) {
            return false;
        }
    }
    const bool panes = !draw.panes.empty();
    const bool any_tint = std::ranges::any_of(draw.layers, &ShadowLayer::tint);
    if ((panes && !any_tint) || (!panes && (draw.quad || draw.tint)))
        return false;

    GLuint quad = 0;
    TintParameters tint{};
    if (any_tint && panes) {
        const auto tint_program = program_name(draw.tint);
        quad = Resources::name(draw.resources, draw.quad);
        if (!tint_program || !quad ||
            (draw.quad != Resources::imported_geometry(draw.resources, "glass_quad") &&
             (draw.quad != Resources::imported_geometry(draw.resources, quad_key) ||
              !valid_quad(quad))))
            return false;
        tint = cache.tint.Get(draw.tint, [&] {
            return TintParameters{location(tint_program, "u_model", GL_FLOAT_MAT4),
                                  location(tint_program, "u_tint", GL_FLOAT_VEC3),
                                  location(tint_program, "u_thickness", GL_FLOAT),
                                  location(tint_program, "u_lightSpaceMatrix", GL_FLOAT_MAT4)};
        });
        if (tint.model < 0 || tint.color < 0 || tint.thickness < 0 || tint.matrix < 0)
            return false;
    }

    ReplayRollback restore_raster([&draw]() noexcept { draw.caller.Restore(); });
    draw_depth(depth_layers, atlas.depth, atlas.depth_target, depth, background);
    if (any_tint)
        draw_tint(draw, atlas, quad, tint);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return true;
}

bool Gl::draw_local_shadow(const LocalShadowDraw& draw) {
    const auto& registry = draw.resources;
    const auto* desc = registry.owned_texture_desc(local_depth_key);
    DepthParameters depth;
    if (!desc || desc->width != draw.faces.resolution || desc->height != draw.faces.resolution ||
        desc->layers != kLocalShadowFaces || draw.faces.layers.size() != kLocalShadowFaces ||
        registry.texture(local_depth_key) != draw.targets.depth ||
        registry.fbo(local_target_key) != draw.targets.target ||
        !draw.faces.valid_loads(registry) ||
        !depth_parameters(*draw.parameters.storage_, draw.faces, depth)) {
        return false;
    }
    const auto image =
        Resources::sampled_name(registry, draw.targets.depth, ViewDimension::Array2D);
    const auto target = Resources::name(registry, draw.targets.target);
    if (!image || !target)
        return false;
    ReplayRollback restore_raster([&draw]() noexcept { draw.faces.caller.Restore(); });
    draw_depth(draw.faces, image, target, depth);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return true;
}

} // namespace Luminumbra::Rendering::Rhi
