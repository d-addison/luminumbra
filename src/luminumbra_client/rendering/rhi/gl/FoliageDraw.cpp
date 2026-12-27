#include "../FoliageDraw.h"
#include "../../AttributedGl.h"
#include "../../FarWorldReplay.h"
#include "../../FoliageEvidence.h"
#include "../../RenderContext.h"
#include "../../SurfaceWeatherFrame.h"
#include "../AsyncReadbackRing.h"
#include "../ClientBackend.h"
#include "../PassResources.h"
#include "../Program.h"
#include "Compute.h"
#include "FrameBuffers.h"
#include "LegacyLabels.h"
#include "Resources.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <glad/glad.h>
#include <glm/gtc/type_ptr.hpp>
#include <memory>
#include <utility>

namespace Luminumbra::Rendering::Rhi {
namespace {
constexpr auto blade_bytes = FoliageBuffers::capacity * sizeof(FoliageInstance);
constexpr GLsizei vertices = 12;
// Texture units that hold the cover colour, normal and surface page arrays during the draw.
constexpr GLuint cover_first_unit = 12;
constexpr GLbitfield mapping = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;

// A linked graphics program may support ordinary rendering without exporting
// the exact interleaved qualification record. Check the actual link (including
// binary hits) once per generation before allowing a feedback draw.
bool feedback_layout(GLuint program) {
    if (!foliage_feedback_supported())
        return false;
    GLint count = 0, mode = 0;
    glGetProgramiv(program, GL_TRANSFORM_FEEDBACK_VARYINGS, &count);
    glGetProgramiv(program, GL_TRANSFORM_FEEDBACK_BUFFER_MODE, &mode);
    if (count != 3 || mode != GL_INTERLEAVED_ATTRIBS)
        return false;
    constexpr std::array names{"VS_OUT.worldPos", "VS_OUT.heightT", "gl_Position"};
    constexpr std::array<GLenum, 3> types{GL_FLOAT_VEC3, GL_FLOAT, GL_FLOAT_VEC4};
    for (GLuint i = 0; i < names.size(); ++i) {
        GLchar name[64]{};
        GLint size = 0;
        GLenum type = 0;
        glGetTransformFeedbackVarying(program, i, sizeof(name), nullptr, &size, &type, name);
        if (size != 1 || type != types[i] || std::string_view(name) != names[i])
            return false;
    }
    return true;
}

bool instance_layout(GLuint program) {
    constexpr auto names = std::to_array<const char*>(
        {"aPos", "aSize", "aColor", "aSway", "aPhase", "aFacing", "aRampIndex"});
    constexpr auto types = std::to_array<GLint>(
        {GL_FLOAT_VEC3, GL_FLOAT_VEC2, GL_FLOAT_VEC4, GL_FLOAT_VEC2, GL_FLOAT, GL_FLOAT, GL_FLOAT});
    constexpr GLenum properties[]{GL_LOCATION, GL_TYPE, GL_ARRAY_SIZE};
    for (std::size_t i = 0; i < names.size(); ++i) {
        const auto index = glGetProgramResourceIndex(program, GL_PROGRAM_INPUT, names[i]);
        if (index == GL_INVALID_INDEX)
            return false;
        GLint values[3]{};
        glGetProgramResourceiv(program, GL_PROGRAM_INPUT, index, 3, properties, 3, nullptr, values);
        if (values[0] != static_cast<GLint>(i) || values[1] != types[i] || values[2] != 1)
            return false;
    }
    return true;
}

struct Bindings {
    ProgramHandle handle;
    bool valid = false;
    bool feedback = false;
    struct DrawUniforms {
        int view = -1;
        int projection = -1;
        int camera_pos = -1;
        int prev_camera_pos = -1;
        int time = -1;
        int prev_time = -1;
        int prev_view_proj = -1;
        int unjittered_view_proj = -1;
        int jitter_ndc = -1;
        int render_size = -1;
        int sway_motion_enabled = -1;
        int season_phase = -1;
        int season_ramps = -1;
        int sway_amplitude = -1;
        int sway_speed = -1;
        int fade_start = -1;
        int fade_end = -1;
        int sun_direction = -1;
        int sun_color = -1;
        int sun_intensity = -1;
        int ambient_color = -1;
        int moon_dir = -1;
        int moon_radiance = -1;
        int moon_illumination = -1;
        int cloud_shadow_enabled = -1;
        int cloud_field_map = -1;
        int cloud_coverage_amount = -1;
        int cloud_plane_height = -1;
        int cloud_shadow_strength = -1;
        int cloud_sun_dir = -1;
        int surface_history = -1;
        int surface_grid = -1;
        int surface_response = -1;
        int surface_ground = -1;
        int surface_roof = -1;
        int surface_heights = -1;
        int surface_catchment = -1;
        int surface_film = -1;
        int surface_pores = -1;
        int surface_dust = -1;
        int surface_moss = -1;
        int snow_cover = -1;
        int cover_pages = -1;
        std::array<int, 3> cover_images{-1, -1, -1};
    } m_draw_uniforms;

    void cache_draw_uniforms(ProgramHandle next, GLuint program) {
        if (handle == next)
            return;
        handle = next;
        valid = instance_layout(program);
        if (!valid)
            return;
        feedback = feedback_layout(program);
        m_draw_uniforms = {
            .view = glGetUniformLocation(program, "u_view"),
            .projection = glGetUniformLocation(program, "u_projection"),
            .camera_pos = glGetUniformLocation(program, "u_cameraPos"),
            .prev_camera_pos = glGetUniformLocation(program, "u_prevCameraPos"),
            .time = glGetUniformLocation(program, "u_time"),
            .prev_time = glGetUniformLocation(program, "u_prevTime"),
            .prev_view_proj = glGetUniformLocation(program, "u_prev_view_proj"),
            .unjittered_view_proj = glGetUniformLocation(program, "u_unjittered_view_proj"),
            .jitter_ndc = glGetUniformLocation(program, "u_jitter_ndc"),
            .render_size = glGetUniformLocation(program, "u_renderSize"),
            .sway_motion_enabled = glGetUniformLocation(program, "u_swayMotionEnabled"),
            .season_phase = glGetUniformLocation(program, "u_seasonPhase"),
            .season_ramps = glGetUniformLocation(program, "u_seasonRamps[0]"),
            .sway_amplitude = glGetUniformLocation(program, "u_swayAmplitude"),
            .sway_speed = glGetUniformLocation(program, "u_swaySpeed"),
            .fade_start = glGetUniformLocation(program, "u_fadeStart"),
            .fade_end = glGetUniformLocation(program, "u_fadeEnd"),
            .sun_direction = glGetUniformLocation(program, "u_sunDirection"),
            .sun_color = glGetUniformLocation(program, "u_sunColor"),
            .sun_intensity = glGetUniformLocation(program, "u_sunIntensity"),
            .ambient_color = glGetUniformLocation(program, "u_ambientColor"),
            .moon_dir = glGetUniformLocation(program, "u_moonDir"),
            .moon_radiance = glGetUniformLocation(program, "u_moonRadiance"),
            .moon_illumination = glGetUniformLocation(program, "u_moonIllum"),
            .cloud_shadow_enabled = glGetUniformLocation(program, "u_cloudShadowEnabled"),
            .cloud_field_map = glGetUniformLocation(program, "u_cloudFieldMap"),
            .cloud_coverage_amount = glGetUniformLocation(program, "u_cloudCoverageAmount"),
            .cloud_plane_height = glGetUniformLocation(program, "u_cloudPlaneHeight"),
            .cloud_shadow_strength = glGetUniformLocation(program, "u_cloudShadowStrength"),
            .cloud_sun_dir = glGetUniformLocation(program, "u_cloudSunDir"),
            .surface_history = glGetUniformLocation(program, "u_surfaceHistory"),
            .surface_grid = glGetUniformLocation(program, "u_surfaceGrid"),
            .surface_response = glGetUniformLocation(program, "u_surfaceResponse"),
            .surface_ground = glGetUniformLocation(program, "u_surfaceGround"),
            .surface_roof = glGetUniformLocation(program, "u_surfaceRoof"),
            .surface_heights = glGetUniformLocation(program, "u_surfaceHeights"),
            .surface_catchment = glGetUniformLocation(program, "u_surfaceCatchment"),
            .surface_film = glGetUniformLocation(program, "u_surfaceFilm"),
            .surface_pores = glGetUniformLocation(program, "u_surfacePores"),
            .surface_dust = glGetUniformLocation(program, "u_surfaceDust"),
            .surface_moss = glGetUniformLocation(program, "u_surfaceMoss"),
            .snow_cover = glGetUniformLocation(program, "u_snowCover"),
            .cover_pages = glGetUniformLocation(program, "u_coverPage[0]"),
            .cover_images = {glGetUniformLocation(program, "u_coverColor"),
                             glGetUniformLocation(program, "u_coverNormal"),
                             glGetUniformLocation(program, "u_coverOrm")},
        };
    }

    // Every vec4 of the page array is written, zero when no pages are drawn, so a page's enable
    // flag never carries over from an earlier draw that used the same program.
    void upload_cover(const FoliageDraw& draw) const {
        constexpr std::size_t count = CoverMaps::max_pages * CoverMaps::vectors_per_page;
        std::array<glm::vec4, count> pages{};
        const auto given = std::min(draw.cover.pages.size(), count);
        for (std::size_t i = 0; i < given; ++i)
            pages[i] = draw.cover.pages[i];
        if (m_draw_uniforms.cover_pages >= 0)
            glUniform4fv(
                m_draw_uniforms.cover_pages, static_cast<GLsizei>(count), glm::value_ptr(pages[0]));
        for (std::size_t i = 0; i < m_draw_uniforms.cover_images.size(); ++i)
            if (m_draw_uniforms.cover_images[i] >= 0)
                glUniform1i(m_draw_uniforms.cover_images[i],
                            static_cast<GLint>(cover_first_unit + i));
    }

    void upload(const FoliageDraw& draw) const {
        const auto& ctx = draw.inputs;
        glUniformMatrix4fv(m_draw_uniforms.view, 1, GL_FALSE, glm::value_ptr(draw.view));
        glUniformMatrix4fv(
            m_draw_uniforms.projection, 1, GL_FALSE, glm::value_ptr(draw.projection));
        glUniform3fv(m_draw_uniforms.camera_pos, 1, glm::value_ptr(draw.camera));
        glUniform3fv(m_draw_uniforms.prev_camera_pos, 1, glm::value_ptr(draw.prev_camera));
        glUniform1f(m_draw_uniforms.time, draw.time);
        glUniform1f(m_draw_uniforms.prev_time, draw.prev_time);
        glUniformMatrix4fv(
            m_draw_uniforms.prev_view_proj, 1, GL_FALSE, glm::value_ptr(draw.prev_view_proj));
        glm::mat4 unjit_proj = draw.projection;
        unjit_proj[2][0] -= draw.jitter_ndc.x;
        unjit_proj[2][1] -= draw.jitter_ndc.y;
        const glm::mat4 unjit_vp = unjit_proj * draw.view;
        glUniformMatrix4fv(
            m_draw_uniforms.unjittered_view_proj, 1, GL_FALSE, glm::value_ptr(unjit_vp));
        glUniform2fv(m_draw_uniforms.jitter_ndc, 1, glm::value_ptr(draw.jitter_ndc));
        glUniform2f(m_draw_uniforms.render_size,
                    static_cast<float>(draw.extent.width),
                    static_cast<float>(draw.extent.height));
        glUniform1i(m_draw_uniforms.sway_motion_enabled, draw.sway_motion_enabled ? 1 : 0);
        glUniform1f(m_draw_uniforms.season_phase, draw.season_phase);
        if (!draw.packed_ramps.empty())
            glUniform3uiv(m_draw_uniforms.season_ramps,
                          static_cast<GLsizei>(draw.packed_ramps.size() / 3),
                          draw.packed_ramps.data());
        glUniform1f(m_draw_uniforms.sway_amplitude, draw.sway_amplitude);
        glUniform1f(m_draw_uniforms.sway_speed, draw.sway_speed);
        glUniform1f(m_draw_uniforms.fade_start, draw.fade_start);
        glUniform1f(m_draw_uniforms.fade_end, draw.fade_end);

        glUniform3fv(m_draw_uniforms.sun_direction, 1, glm::value_ptr(ctx.sun.direction));
        glUniform3fv(m_draw_uniforms.sun_color, 1, glm::value_ptr(ctx.sun.color));
        glUniform1f(m_draw_uniforms.sun_intensity, ctx.sun.intensity);
        glUniform3fv(m_draw_uniforms.ambient_color, 1, glm::value_ptr(ctx.sky_ambient_color));
        // Use the deferred terrain pass's moon and cloud lighting for blades.
        glUniform3fv(m_draw_uniforms.moon_dir, 1, glm::value_ptr(ctx.moon_light_dir));
        glUniform3fv(m_draw_uniforms.moon_radiance, 1, glm::value_ptr(ctx.moon_radiance));
        glUniform1f(m_draw_uniforms.moon_illumination, ctx.moon_illumination);

        const auto& cloud = ctx.cloud_state;
        const bool cloud_on = cloud.enabled && cloud.shadow_enabled;
        glUniform1i(m_draw_uniforms.cloud_shadow_enabled, cloud_on ? 1 : 0);
        glUniform3fv(m_draw_uniforms.cloud_field_map, 1, glm::value_ptr(ctx.cloud_field.map));
        glUniform1f(m_draw_uniforms.cloud_coverage_amount, cloud.coverage_amount);
        glUniform1f(m_draw_uniforms.cloud_plane_height, cloud.plane_height);
        glUniform1f(m_draw_uniforms.cloud_shadow_strength, cloud.shadow_strength);
        glUniform3fv(m_draw_uniforms.cloud_sun_dir, 1, glm::value_ptr(cloud.sun_travel_dir));

        const auto* surface = draw.surface_weather;
        const glm::vec4 history = surface ? surface->history : glm::vec4(0);
        const glm::vec3 grid = surface ? surface->grid : glm::vec3(0);
        glUniform4fv(m_draw_uniforms.surface_history, 1, glm::value_ptr(history));
        glUniform3fv(m_draw_uniforms.surface_grid, 1, glm::value_ptr(grid));
        glUniform1f(m_draw_uniforms.snow_cover, surface ? surface->snow_cover : 0.0f);
        upload_cover(draw);
        if (surface) {
            const glm::vec4 profile = surface->Profile("fibre");
            glUniform4fv(m_draw_uniforms.surface_response, 1, glm::value_ptr(profile));
            glUniformMatrix4fv(
                m_draw_uniforms.surface_ground, 1, GL_FALSE, glm::value_ptr(surface->ground));
            glUniform4fv(m_draw_uniforms.surface_roof, 1, glm::value_ptr(surface->local.roof));
            glUniformMatrix4fv(m_draw_uniforms.surface_heights,
                               1,
                               GL_FALSE,
                               glm::value_ptr(surface->local.heights));
            glUniformMatrix4fv(m_draw_uniforms.surface_catchment,
                               1,
                               GL_FALSE,
                               glm::value_ptr(surface->local.catchment));
            if (surface->grid.z > 0) {
                glUniformMatrix4fv(
                    m_draw_uniforms.surface_film, 1, GL_FALSE, glm::value_ptr(surface->film));
                glUniformMatrix4fv(
                    m_draw_uniforms.surface_pores, 1, GL_FALSE, glm::value_ptr(surface->pores));
                glUniformMatrix4fv(
                    m_draw_uniforms.surface_dust, 1, GL_FALSE, glm::value_ptr(surface->dust));
                glUniformMatrix4fv(
                    m_draw_uniforms.surface_moss, 1, GL_FALSE, glm::value_ptr(surface->moss));
            }
        }
    }
};

struct Feedback {
    BufferHandle buffer;
    GLuint object = 0;

    void reset() {
        if (object)
            glDeleteTransformFeedbacks(1, &object);
        object = 0;
        Gl::release_buffer(std::exchange(buffer, {}));
    }

    bool prepare(const FoliageFeedback& sample) {
        GLboolean active = GL_FALSE;
        glGetBooleanv(GL_TRANSFORM_FEEDBACK_ACTIVE, &active);
        if (active || glIsEnabled(GL_RASTERIZER_DISCARD) || !foliage_feedback_supported())
            return false;
        if (!buffer) {
            GLuint name = 0;
            glCreateBuffers(1, &name);
            if (!name)
                return false;
            glNamedBufferData(name, FoliageFeedback::bytes, nullptr, GL_STREAM_READ);
            GLint64 size = 0;
            glGetNamedBufferParameteri64v(name, GL_BUFFER_SIZE, &size);
            if (size == FoliageFeedback::bytes)
                glGenTransformFeedbacks(1, &object);
            if (!object) {
                glDeleteBuffers(1, &name);
                return false;
            }
            Gl::label_gl_object(GL_BUFFER, name, "foliage_pass.vertex_feedback_buffer");
            buffer = Gl::frame_buffers().insert_buffer(name, FoliageFeedback::bytes);
        }
        return sample.readback.ensure(FoliageFeedback::bytes, 2) && sample.readback.begin();
    }

    FoliageResult capture_vertices(const FoliageFeedback& sample) const {
        GLint previous_feedback = 0, previous_buffer = 0;
        glGetIntegerv(GL_TRANSFORM_FEEDBACK_BINDING, &previous_feedback);
        glGetIntegerv(GL_TRANSFORM_FEEDBACK_BUFFER_BINDING, &previous_buffer);
        glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, object);
        glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, Gl::buffer_name(buffer));
        // Partition the original draw. Rasterization stays enabled for all ranges.
        FoliageResult result;
        const auto submit = [&](GLuint first, std::size_t count) {
            AttributedGl::Submit(glDrawArraysInstancedBaseInstance,
                                 GLenum{GL_TRIANGLES},
                                 0,
                                 vertices,
                                 static_cast<GLsizei>(count),
                                 first);
            ++result.draws;
        };
        if (sample.first)
            submit(0, sample.first);
        glBeginTransformFeedback(GL_TRIANGLES);
        submit(sample.first, FoliageFeedback::samples);
        glEndTransformFeedback();
        const auto after = sample.first + FoliageFeedback::samples;
        if (after < sample.total)
            submit(after, sample.total - after);
        glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, static_cast<GLuint>(previous_feedback));
        glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, static_cast<GLuint>(previous_buffer));
        glMemoryBarrier(GL_TRANSFORM_FEEDBACK_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
        result.captured = sample.readback.copy_region(buffer, 0, 0, FoliageFeedback::bytes);
        sample.readback.submit(sample.frame);
        return result;
    }
};

struct MotionTarget {
    GLuint color = 0;
    GLenum color_kind = GL_NONE;
    GLuint depth = 0;
    GLenum depth_kind = GL_NONE;
    GLuint motion = 0;
};

struct Storage {
    GLuint vao = 0;
    mutable GLuint motion_fbo = 0;
    std::array<GLuint, FoliageBuffers::rings> buffers{};
    std::array<void*, FoliageBuffers::rings> mapped{};
    mutable std::size_t cursor = 0, uploaded = 0;
    mutable Bindings bindings;
    mutable Feedback feedback;

    ~Storage() {
        feedback.reset();
        if (motion_fbo)
            glDeleteFramebuffers(1, &motion_fbo);
        if (vao)
            glDeleteVertexArrays(1, &vao);
        for (std::size_t i = 0; i < buffers.size(); ++i) {
            if (mapped[i])
                glUnmapNamedBuffer(buffers[i]);
            if (buffers[i])
                glDeleteBuffers(1, &buffers[i]);
        }
    }
};

auto& foliage() {
    static thread_local ResourcePool<ResourceKind::Geometry, Storage> pool;
    return pool;
}

bool resolve_motion_target(const FoliageDraw& draw, GLuint target, MotionTarget& out) {
    out = {};
    if (!draw.inputs.motion_vectors)
        return true;
    const auto motion = Gl::Resources::name(draw.resources, draw.inputs.motion_vectors);
    if (!motion || !glIsTexture(motion))
        return false;
    GLint tex_target = 0, width = 0, height = 0, format = 0;
    glGetTextureParameteriv(motion, GL_TEXTURE_TARGET, &tex_target);
    if (static_cast<GLenum>(tex_target) != GL_TEXTURE_2D)
        return false;
    glGetTextureLevelParameteriv(motion, 0, GL_TEXTURE_WIDTH, &width);
    glGetTextureLevelParameteriv(motion, 0, GL_TEXTURE_HEIGHT, &height);
    glGetTextureLevelParameteriv(motion, 0, GL_TEXTURE_INTERNAL_FORMAT, &format);
    if (width != static_cast<GLint>(draw.extent.width) ||
        height != static_cast<GLint>(draw.extent.height) || format != GL_RG16F)
        return false;
    GLint color_kind = GL_NONE, color_name = 0;
    glGetNamedFramebufferAttachmentParameteriv(
        target, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &color_kind);
    glGetNamedFramebufferAttachmentParameteriv(
        target, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &color_name);
    if ((color_kind != GL_TEXTURE && color_kind != GL_RENDERBUFFER) || color_name <= 0)
        return false;
    if (color_kind == GL_TEXTURE && static_cast<GLuint>(color_name) == motion)
        return false;
    GLint depth_kind = GL_NONE, depth_name = 0;
    glGetNamedFramebufferAttachmentParameteriv(
        target, GL_DEPTH_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &depth_kind);
    if (depth_kind == GL_TEXTURE || depth_kind == GL_RENDERBUFFER) {
        glGetNamedFramebufferAttachmentParameteriv(
            target, GL_DEPTH_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &depth_name);
    }
    out.color = static_cast<GLuint>(color_name);
    out.color_kind = static_cast<GLenum>(color_kind);
    out.depth = depth_name > 0 ? static_cast<GLuint>(depth_name) : 0;
    out.depth_kind = depth_name > 0 ? static_cast<GLenum>(depth_kind) : GL_NONE;
    out.motion = motion;
    return true;
}

GLuint prepare_motion_fbo(GLuint& motion_fbo, const MotionTarget& mt) {
    if (!motion_fbo) {
        glCreateFramebuffers(1, &motion_fbo);
        if (!motion_fbo)
            return 0;
        Gl::label_gl_object(GL_FRAMEBUFFER, motion_fbo, "foliage_pass.motion_fbo");
    }
    if (mt.color_kind == GL_TEXTURE) {
        glNamedFramebufferTexture(motion_fbo, GL_COLOR_ATTACHMENT0, mt.color, 0);
    } else {
        glNamedFramebufferRenderbuffer(motion_fbo, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, mt.color);
    }
    glNamedFramebufferTexture(motion_fbo, GL_COLOR_ATTACHMENT1, mt.motion, 0);
    if (mt.depth_kind == GL_TEXTURE && mt.depth) {
        glNamedFramebufferTexture(motion_fbo, GL_DEPTH_ATTACHMENT, mt.depth, 0);
    } else if (mt.depth_kind == GL_RENDERBUFFER && mt.depth) {
        glNamedFramebufferRenderbuffer(motion_fbo, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, mt.depth);
    } else {
        glNamedFramebufferRenderbuffer(motion_fbo, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, 0);
    }
    constexpr GLenum draw_bufs[2]{GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
    glNamedFramebufferDrawBuffers(motion_fbo, 2, draw_bufs);
    if (glCheckNamedFramebufferStatus(motion_fbo, GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return 0;
    return motion_fbo;
}

bool valid_target(const FoliageDraw& draw, GLuint target) {
    if (!target || !glIsFramebuffer(target))
        return false;
    Extent actual{};
    GLuint color = 0;
    if (!Gl::color_attachment(target, 0, actual, color)) {
        // The ground-cover inspection host uses an attachmentless framebuffer
        // with rasterization disabled to count generated primitives.
        return !draw.inputs.scene.color && !draw.inputs.scene.depth &&
               glIsEnabled(GL_RASTERIZER_DISCARD) &&
               glCheckNamedFramebufferStatus(target, GL_DRAW_FRAMEBUFFER) ==
                   GL_FRAMEBUFFER_COMPLETE;
    }
    if (actual.width != draw.extent.width || actual.height != draw.extent.height ||
        (draw.inputs.scene.color &&
         (!color || Gl::Resources::name(draw.resources, draw.inputs.scene.color) != color)))
        return false;
    if (draw.inputs.scene.depth) {
        const auto depth = Gl::Resources::name(draw.resources, draw.inputs.scene.depth);
        GLint kind = 0, name = 0;
        glGetNamedFramebufferAttachmentParameteriv(
            target, GL_DEPTH_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &kind);
        glGetNamedFramebufferAttachmentParameteriv(
            target, GL_DEPTH_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &name);
        if (!depth || kind != GL_RENDERBUFFER || static_cast<GLuint>(name) != depth)
            return false;
    }
    return true;
}

} // namespace

FoliageInputs foliage_inputs(const RenderContext& ctx, RenderResourceRegistry& resources) {
    // Handles from another registry are dropped; drawing refuses the empty target.
    const bool owned = ctx.registry == &resources;
    return {owned ? ctx.fullscreen.scene : LitScene{},
            ctx.sun,
            ctx.sky_ambient_color,
            ctx.moon_light_dir,
            ctx.moon_radiance,
            ctx.moon_illumination,
            ctx.cloud_state,
            owned ? ctx.motion_vectors : TextureHandle{},
            owned ? ctx.cloud_field : CloudShadowField{}};
}

bool foliage_feedback_supported() {
    if (without_opengl())
        return true; // The program says so if the device cannot.
    return glTransformFeedbackVaryings && glGetTransformFeedbackVarying &&
           glGenTransformFeedbacks && glBindTransformFeedback && glBeginTransformFeedback &&
           glEndTransformFeedback && glDeleteTransformFeedbacks &&
           glDrawArraysInstancedBaseInstance;
}

void foliage_identity(FoliageQualificationEvidence& evidence) {
    if (const auto* client = ClientBackend::current()) {
        const auto adapter = client->identity();
        evidence.gl_vendor = adapter.inputs.vendor;
        evidence.gl_renderer = adapter.inputs.renderer;
        evidence.gl_version = adapter.inputs.version;
        return;
    }
    const auto identity = [](GLenum name) {
        const auto* value = glGetString(name);
        return value ? std::string(reinterpret_cast<const char*>(value)) : std::string();
    };
    evidence.gl_vendor = identity(GL_VENDOR);
    evidence.gl_renderer = identity(GL_RENDERER);
    evidence.gl_version = identity(GL_VERSION);
}

FoliageBuffers::~FoliageBuffers() {
    reset();
}

void FoliageBuffers::init() {
    if (auto* device = PassResources::current()) {
        reset();
        handle_ = device->create_stream();
        return;
    }
    auto storage = std::make_unique<Storage>();
    glGenVertexArrays(1, &storage->vao);
    if (!storage->vao)
        return;
    glBindVertexArray(storage->vao);
    Gl::label_gl_object(GL_VERTEX_ARRAY, storage->vao, "foliage.vao");
    for (std::size_t i = 0; i < rings; ++i) {
        auto& buffer = storage->buffers[i];
        glGenBuffers(1, &buffer);
        if (!buffer) {
            glBindVertexArray(0);
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            return;
        }
        glBindBuffer(GL_ARRAY_BUFFER, buffer);
        glBufferStorage(GL_ARRAY_BUFFER, blade_bytes, nullptr, mapping);
        storage->mapped[i] = glMapBufferRange(GL_ARRAY_BUFFER, 0, blade_bytes, mapping);
        Gl::label_gl_object(GL_BUFFER, buffer, "foliage.instances." + std::to_string(i));
    }
    glVertexBindingDivisor(0, 1);
    const auto attribute = [](GLuint location, GLint lanes, GLenum type, GLuint offset) {
        glEnableVertexAttribArray(location);
        glVertexAttribFormat(location, lanes, type, type == GL_UNSIGNED_BYTE, offset);
        glVertexAttribBinding(location, 0);
    };
    attribute(0, 3, GL_FLOAT, offsetof(FoliageInstance, pos));
    attribute(1, 2, GL_FLOAT, offsetof(FoliageInstance, size));
    attribute(2, 4, GL_UNSIGNED_BYTE, offsetof(FoliageInstance, color));
    attribute(3, 2, GL_FLOAT, offsetof(FoliageInstance, sway));
    attribute(4, 1, GL_HALF_FLOAT, offsetof(FoliageInstance, phase));
    attribute(5, 1, GL_HALF_FLOAT, offsetof(FoliageInstance, facing));
    attribute(6, 1, GL_FLOAT, offsetof(FoliageInstance, rampIndex));
    glBindVertexBuffer(0, storage->buffers.front(), 0, sizeof(FoliageInstance));
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    reset();
    const auto name = storage->vao;
    handle_ = foliage().insert(name, std::move(storage));
}

void FoliageBuffers::reset() {
    if (auto* device = PassResources::owner(handle_)) {
        device->release(std::exchange(handle_, {}));
        return;
    }
    if (handle_) {
        foliage().retire(std::exchange(handle_, {}));
        glBindBuffer(GL_ARRAY_BUFFER, 0);
    }
}

void FoliageBuffers::reset_feedback() {
    if (const auto* storage = foliage().find(handle_))
        storage->feedback.reset();
}

void FoliageBuffers::cache_draw_uniforms(ProgramHandle program) {
    const auto* storage = foliage().find(handle_);
    const auto name = Gl::program_name(program);
    if (storage && name)
        storage->bindings.cache_draw_uniforms(program, name);
}

std::size_t FoliageBuffers::upload(std::span<const FoliageInstance> instances) {
    if (auto* device = PassResources::owner(handle_)) {
        const auto blades = instances.first(std::min(capacity, instances.size()));
        return !blades.empty() && device->write(handle_, blades) ? blades.size() : 0;
    }
    const auto* storage = foliage().find(handle_);
    if (!storage)
        return 0;
    storage->cursor = (storage->cursor + 1) % rings;
    void* destination = storage->mapped[storage->cursor];
    storage->uploaded = destination ? std::min(capacity, instances.size()) : 0;
    if (storage->uploaded)
        std::memcpy(destination, instances.data(), storage->uploaded * sizeof(FoliageInstance));
    return storage->uploaded;
}

u32 FoliageBuffers::vao() const {
    const auto* storage = foliage().find(handle_);
    return storage ? storage->vao : 0;
}

u32 FoliageBuffers::instance_buffer(std::size_t ring) const {
    const auto* storage = foliage().find(handle_);
    return storage ? storage->buffers[ring % rings] : 0;
}

FoliageResult Gl::draw_foliage(const FoliageDraw& draw) {
    const auto* storage = foliage().find(draw.geometry);
    const auto target = Resources::name(draw.resources, draw.inputs.scene.target);
    const auto program = program_name(draw.program);
    MotionTarget motion_target{};
    if (!storage || !program || !draw.instance_limit ||
        draw.instance_limit > FoliageBuffers::capacity || draw.packed_ramps.size() > 256 * 3 ||
        draw.packed_ramps.size() % 3 != 0 || !valid_target(draw, target) ||
        !resolve_motion_target(draw, target, motion_target))
        return {};

    GLuint stream = 0, command = 0;
    if (draw.indirect) {
        const auto& args = *draw.indirect;
        if (args.offset != sizeof(u32) || draw.instance_limit != FoliageBuffers::capacity)
            return {};
        stream = transitioned_buffer(args.blades,
                                     BufferUsage::Vertex,
                                     NextUse::Vertex | NextUse::CopySource | NextUse::Storage,
                                     blade_bytes);
        command = transitioned_buffer(args.command,
                                      BufferUsage::Indirect,
                                      NextUse::Indirect | NextUse::CopySource,
                                      args.offset + 4 * sizeof(u32));
        if (!stream || !command || stream == command)
            return {};
        if (draw.feedback) {
            const auto& sample = *draw.feedback;
            if (sample.total > draw.instance_limit || sample.first > sample.total ||
                sample.total - sample.first < FoliageFeedback::samples)
                return {};
        }
    } else {
        if (draw.feedback || draw.instance_limit > storage->uploaded)
            return {};
        stream = storage->buffers[storage->cursor];
    }

    const auto field = draw.inputs.cloud_field.texture;
    const auto shadow = field ? Gl::sampled_image_name(field, ViewDimension::Image2D) : 0;
    if (field && !shadow)
        return {};
    storage->bindings.cache_draw_uniforms(draw.program, program);
    if (!storage->bindings.valid)
        return {};
    GLuint draw_target = target;
    if (motion_target.motion) {
        draw_target = prepare_motion_fbo(storage->motion_fbo, motion_target);
        if (!draw_target)
            return {};
    }
    glBindFramebuffer(GL_FRAMEBUFFER, draw_target);
    glViewport(
        0, 0, static_cast<GLsizei>(draw.extent.width), static_cast<GLsizei>(draw.extent.height));
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glDepthFunc(GL_GEQUAL);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    if (motion_target.motion)
        glDisablei(GL_BLEND, 1);
    if (draw.cull_enabled)
        glDisable(GL_CULL_FACE);
    bind_program(draw.program);
    storage->bindings.upload(draw);
    if (shadow)
        glBindTextureUnit(15, shadow);
    std::array<GLuint, 3> cover_names{};
    for (std::size_t i = 0; i < cover_names.size(); ++i)
        if (draw.cover.maps[i]) {
            cover_names[i] = Resources::name(draw.resources, draw.cover.maps[i]);
            glBindTextureUnit(cover_first_unit + static_cast<GLuint>(i), cover_names[i]);
        }
    glBindVertexArray(storage->vao);
    PreserveReplayObject(ReplayObjectKind::VertexArray, storage->vao);
    glBindVertexBuffer(0, stream, 0, sizeof(FoliageInstance));
    FoliageResult result{1, false};
    if (draw.feedback && storage->bindings.feedback && storage->feedback.prepare(*draw.feedback)) {
        result = storage->feedback.capture_vertices(*draw.feedback);
    } else if (draw.indirect) {
        glBindBuffer(GL_DRAW_INDIRECT_BUFFER, command);
        AttributedGl::Submit(glDrawArraysIndirect,
                             GLenum{GL_TRIANGLES},
                             reinterpret_cast<const void*>(draw.indirect->offset));
        glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
    } else {
        AttributedGl::Submit(glDrawArraysInstanced,
                             GLenum{GL_TRIANGLES},
                             0,
                             vertices,
                             static_cast<GLsizei>(draw.instance_limit));
    }
    glBindVertexArray(0);
    for (std::size_t i = 0; i < cover_names.size(); ++i)
        if (cover_names[i])
            glBindTextureUnit(cover_first_unit + static_cast<GLuint>(i), 0);
    if (shadow)
        glBindTextureUnit(15, 0);
    if (draw.cull_enabled)
        glEnable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    glDepthMask(GL_TRUE);
    glDepthFunc(GL_GREATER);
    if (motion_target.motion)
        glBindFramebuffer(GL_FRAMEBUFFER, target);
    return result;
}
} // namespace Luminumbra::Rendering::Rhi
