#include "WaterPass.h"
#include "../DiagnosticDrawTable.h"
#include "../GBufferTargets.h"
#include "core/Profiler.h"
#include "rendering/AttributedGl.h"
#include "rendering/PerfLeverEnvironment.h"
#include "rendering/rhi/gl/Resources.h"

#include "../PassShaderLayouts.h" // enumerable ExpectedLayout registry
#include "../RenderResourceRegistry.h"
#include "PassGlHelpers.h"
#include "rendering/Camera.h"
#include "rendering/Shader.h"

#include <GLFW/glfw3.h>
#include <glm/gtc/matrix_transform.hpp>
#include <limits>
#include <string>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <string_view>

namespace Luminumbra::Rendering {

namespace {

// Uniforms written for every water chunk draw.
constexpr std::array<const char*, 1> kWaterDrawUniformNames{"u_model"};

// GL query handed to ResolvePassUniformLocations.
GLint QueryUniformLocation(std::uint32_t program, const char* name) {
    return glGetUniformLocation(program, name);
}

GLsizei WaterElementCount(u32 count) {
    static_assert(std::numeric_limits<GLsizei>::max() == std::numeric_limits<std::int32_t>::max());
    if (count > static_cast<u32>(std::numeric_limits<GLsizei>::max())) {
        return 0;
    }
    return static_cast<GLsizei>(count);
}

GLuint make_solid_rgba_texture(const unsigned char rgba[4], const std::string& label) {
    GLuint texture = 0;
    glGenTextures(1, &texture);

    glBindTexture(GL_TEXTURE_2D, texture);
    PassGl::label_gl_object(GL_TEXTURE, texture, label);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glBindTexture(GL_TEXTURE_2D, 0);
    return texture;
}

} // namespace

WaterPass::WaterPass() = default;
WaterPass::~WaterPass() = default;

void WaterPass::init_shader(const std::filesystem::path& root_path) {
    m_caustics_valid = false;
    m_model_location.Reset();
    m_water_shader =
        std::make_unique<Shader>((root_path / "res/shaders/water.vert").string().c_str(),
                                 (root_path / "res/shaders/water.frag").string().c_str());
    // validate water.frag's sampler bindings (the caustics generator
    // program binds no samplers, so it has no registry entry).
    if (m_water_shader && m_water_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("water");
            layout && !m_water_shader->ValidateLayout(*layout)) {
            m_water_shader.reset();
        }
    }
    // offscreen caustics generation reuses the shared fullscreen
    // quad layout (lighting_pass.vert) with the dormant caustics fragment
    // shader.
    m_caustics_shader = std::make_unique<Shader>(
        (root_path / "res/shaders/lighting_pass.vert").string().c_str(),
        (root_path / "res/shaders/caustics_generator.frag").string().c_str());
}

void WaterPass::init_water_fallback_textures(RenderResourceRegistry& registry) {
    m_caustics_valid = false;
    const unsigned char flat_normal[4] = {128, 128, 255, 255};
    const unsigned char neutral_flow[4] = {128, 128, 0, 0};
    const unsigned char black[4] = {0, 0, 0, 255};
    const unsigned char underwater[4] = {5, 28, 48, 255};

    // Fallback textures stay PASS-OWNED: 1x1 solid-color inputs with uploaded
    // pixel data, not render targets.
    m_water_flat_normal_texture =
        make_solid_rgba_texture(flat_normal, "water.fallback.flat_normal");
    m_water_neutral_flow_texture =
        make_solid_rgba_texture(neutral_flow, "water.fallback.neutral_flow");
    m_water_black_texture = make_solid_rgba_texture(black, "water.fallback.black");
    m_water_underwater_texture = make_solid_rgba_texture(underwater, "water.fallback.underwater");

    // the offscreen caustics target is registry-owned. The desc
    // reproduces the retired glTexImage2D/glTexParameter call (RGBA8, LINEAR,
    // MIRRORED_REPEAT - mirrored repeat avoids hard tile seams since the
    //  pattern is not toroidally tileable). It is then cleared to
    // (0,0,0,0), byte-identical to the retired zero-initialized upload, so
    // consumers that sample it before the first generated frame read black.
    TextureDesc caustics;
    caustics.width = kCausticsResolution;
    caustics.height = kCausticsResolution;
    caustics.internal_format = GL_RGBA8;
    caustics.format = GL_RGBA;
    caustics.type = GL_UNSIGNED_BYTE;
    caustics.min_filter = GL_LINEAR;
    caustics.mag_filter = GL_LINEAR;
    caustics.wrap_s = GL_MIRRORED_REPEAT;
    caustics.wrap_t = GL_MIRRORED_REPEAT;
    caustics.expected_layout = "color_attachment";
    caustics.debug_label = "water.caustics.texture";
    m_caustics_texture =
        Rhi::Gl::Resources::name(registry, registry.create_texture("water_caustics", caustics));

    FboDesc caustics_fbo;
    caustics_fbo.attachments = {{GL_COLOR_ATTACHMENT0, "water_caustics"}};
    caustics_fbo.debug_label = "water.caustics.fbo";
    m_caustics_fbo =
        Rhi::Gl::Resources::name(registry, registry.create_fbo("water_caustics_fbo", caustics_fbo));
    if (m_caustics_fbo == 0) {
        // Match the retired failure path: drop both so consumers fall back to black.
        registry.destroy_owned("water_caustics");
        m_caustics_texture = 0;
        return;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, m_caustics_fbo);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void WaterPass::destroy_water_fallback_textures(RenderResourceRegistry& registry) {
    m_caustics_valid = false;
    if (m_water_flat_normal_texture) {
        glDeleteTextures(1, &m_water_flat_normal_texture);
        m_water_flat_normal_texture = 0;
    }
    if (m_water_neutral_flow_texture) {
        glDeleteTextures(1, &m_water_neutral_flow_texture);
        m_water_neutral_flow_texture = 0;
    }
    if (m_water_black_texture) {
        glDeleteTextures(1, &m_water_black_texture);
        m_water_black_texture = 0;
    }
    if (m_water_underwater_texture) {
        glDeleteTextures(1, &m_water_underwater_texture);
        m_water_underwater_texture = 0;
    }
    // The caustics target is registry-owned.
    registry.destroy_owned("water_caustics_fbo");
    registry.destroy_owned("water_caustics");
    m_caustics_fbo = 0;
    m_caustics_texture = 0;
}

void WaterPass::reset_shader() {
    m_caustics_valid = false;
    m_model_location.Reset();
    m_water_shader.reset();
    m_caustics_shader.reset();
}

// Renders the animated caustics pattern into the offscreen target. Runs at
// the start of a consuming execute, inside water_gpu_ms. The generator has no
// samplers or history: only u_time and the fixed resolution affect its output.
// Regenerating on every consuming frame therefore also handles gaps in demand.
void WaterPass::generate_caustics(const RenderContext& ctx) {
    if (m_caustics_fbo == 0 || !m_caustics_shader || !m_caustics_shader->IsValid()) {
        return;
    }

    glBindFramebuffer(GL_FRAMEBUFFER, m_caustics_fbo);
    glViewport(0, 0, kCausticsResolution, kCausticsResolution);
    glDisable(GL_DEPTH_TEST);

    m_caustics_shader->use();
    m_caustics_shader->setFloat("u_time", ctx.time_seconds);
    m_caustics_shader->setVec2("u_resolution", glm::vec2(kCausticsResolution, kCausticsResolution));

    glBindVertexArray(ctx.screen_quad_vao);
    Luminumbra::Rendering::AttributedGl::Submit(
        glDrawArrays, static_cast<GLenum>(GL_TRIANGLE_STRIP), 0, 4);
    glBindVertexArray(0);

    glEnable(GL_DEPTH_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, ctx.lit_scene.id);
    glViewport(
        0, 0, static_cast<GLsizei>(ctx.internal_w()), static_cast<GLsizei>(ctx.internal_h()));
    m_caustics_valid = true;
    if (auto* probe = PerfLeverProbe::current)
        ++probe->caustics_draws;
}

WaterDrawStats WaterPass::execute(const RenderContext& ctx,
                                  const WaterPassInput& input,
                                  const Camera& camera,
                                  bool capture_visibility_requested) {
    LUMIN_PROFILE_ZONE_N("GL WaterPass.execute");
    const PerfLeverProbe::Interval timing(PerfLeverProbe::Pass::Water);
    m_visibility_mask = {};
    WaterDrawStats stats;
    if ((!m_water_shader || !m_water_shader->IsValid()) && !GBufferDiagnosticCapture::Current()) {
        return stats;
    }
    // --- 0. Generate the animated caustics pattern (offscreen) ---
    m_caustics_valid = false;
    // Bound: the prepared water draw list, with the exact submission count rule.
    const bool water_draws =
        std::any_of(input.draw_items.begin(), input.draw_items.end(), [](const auto& item) {
            return WaterPreparationDrawConsumes(item.element_count);
        });
    const WaterPreparationConsumers consumers{.water = water_draws,
                                              .capture = capture_visibility_requested};
    if (consumers.caustics() || !PerformanceLevers().Enabled(PerfLever::WaterCausticsSkip)) {
        generate_caustics(ctx);
    }

    // --- 1. Set OpenGL State ---
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_GREATER);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDepthMask(GL_FALSE);
    glDisable(GL_CULL_FACE);

    Shader* draw_shader = m_water_shader.get();
    std::optional<GBufferDiagnosticAttachment> diagnostic_attachment;
    if (auto* capture = GBufferDiagnosticCapture::Current()) {
        if (!draw_shader || !draw_shader->IsValid()) {
            // Refuse coverage and leave the pass the way a normal exit does. Throwing here would
            // skip the state restore below and abort the whole water pass.
            capture->unsupported(
                "water_shader_unavailable", 0, DiagnosticOwnership::Live, DiagnosticPass::Forward);
            glDepthMask(GL_TRUE);
            glDisable(GL_BLEND);
            glEnable(GL_CULL_FACE);
            return stats;
        }
        // Only submitted water needs a contributor plane. Scan at most the prepared draw list,
        // only while capturing, using the same count conversion as the draw loop.
        if (std::any_of(input.draw_items.begin(), input.draw_items.end(), [](const auto& item) {
                return WaterElementCount(item.element_count) != 0;
            })) {
            GLint color_texture = 0;
            GLint attachment_type = 0;
            glGetNamedFramebufferAttachmentParameteriv(ctx.lit_scene.id,
                                                       GL_COLOR_ATTACHMENT0,
                                                       GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE,
                                                       &attachment_type);
            if (attachment_type == GL_TEXTURE) {
                glGetNamedFramebufferAttachmentParameteriv(ctx.lit_scene.id,
                                                           GL_COLOR_ATTACHMENT0,
                                                           GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,
                                                           &color_texture);
            }
            diagnostic_attachment.emplace(ctx.lit_scene.id,
                                          static_cast<GLuint>(color_texture),
                                          DiagnosticExtent{ctx.internal_w(), ctx.internal_h()});
            draw_shader = capture->variant(draw_shader, false);
        }
    }

    // --- 2. Activate Shader and Set Uniforms ---
    draw_shader->use();

    glm::mat4 projection =
        ctx.far_world_ladder
            ? ctx.gbuffer_projection
            : ReversedZPerspective(glm::radians(camera.Zoom),
                                   (float)ctx.screen_width / (float)ctx.screen_height,
                                   camera.GetNearPlane(),
                                   camera.GetFarPlane());
    glm::mat4 view = camera.GetViewMatrix();

    // Set matrices
    draw_shader->setMat4("u_view", view);
    draw_shader->setMat4("u_projection", projection);
    draw_shader->setMat4("u_inverse_view", glm::inverse(view));
    draw_shader->setMat4("u_inverse_projection", glm::inverse(projection));
    // <<< OPTIMIZATION: Set the new pre-combined matrix for the SSR loop
    draw_shader->setMat4("u_view_projection", projection * view);

    // Set scene and material properties (as before)
    draw_shader->setVec3("u_camera_pos", camera.Position);
    draw_shader->setVec2(
        "u_screen_size",
        glm::vec2(ctx.internal_w(), ctx.internal_h())); // samples the internal scene
    draw_shader->setFloat("u_time", ctx.time_seconds);
    draw_shader->setVec3("u_sun_direction", ctx.sun.direction);
    draw_shader->setVec3("u_sun_color", ctx.sun.color);
    draw_shader->setVec3("u_sky_color", approximate_sky_reflection_color(ctx.sun.intensity));
    draw_shader->setVec3("u_shallow_color", glm::vec3(0.3, 0.8, 0.7));
    draw_shader->setVec3("u_deep_color", glm::vec3(0.02, 0.18, 0.34));
    draw_shader->setFloat("u_water_depth_scaler", 0.2f);
    draw_shader->setFloat("u_reflection_power", 0.7f);

    // Bind textures (as before)
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, ctx.opaque_scene.id);
    draw_shader->setInt("u_opaque_scene_color", 0);

    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, ctx.gbuffer_depth.id);
    draw_shader->setInt("u_opaque_depth", 1);

    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, m_water_flat_normal_texture);
    draw_shader->setInt("u_normal_map", 2);

    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, m_water_neutral_flow_texture);
    draw_shader->setInt("u_flow_map", 3);

    glActiveTexture(GL_TEXTURE4);
    glBindTexture(GL_TEXTURE_2D, black_texture()); // generated caustics, black fallback otherwise
    draw_shader->setInt("u_caustics_texture", 4);

    glActiveTexture(GL_TEXTURE5);
    glBindTexture(GL_TEXTURE_2D, m_water_underwater_texture);
    draw_shader->setInt("u_underwater_texture", 5);
    // Per-chunk u_model location: cached on the pass for the shipping shader, call-local
    // for a diagnostic variant. A reload bumps the program generation and re-resolves it.
    PassUniformLocations<1> diagnostic_model_location;
    const auto& model_loc = ResolvePassUniformLocations(
        draw_shader == m_water_shader.get() ? m_model_location : diagnostic_model_location,
        *draw_shader,
        kWaterDrawUniformNames,
        QueryUniformLocation);
    // shoreline foam is generated procedurally in the shader; the
    // old u_foam_texture slot (black fallback) is gone.

    // --- 3. Draw Water Meshes ---
    // iterate the pre-built draw list (same chunk order -> byte-stable);
    // stats returned for the call site to fold in.
    for (const auto& item : input.draw_items) {
        const GLsizei count = WaterElementCount(item.element_count);
        if (count == 0) {
            continue;
        }
        glUniformMatrix4fv(model_loc[0], 1, GL_FALSE, &item.model[0][0]);
        if (auto* capture = GBufferDiagnosticCapture::Current()) {
            // The input contract is a chunk translation, never a guessed asset or GL name.
            // Recover only exact integral coordinates; check bounds before conversion.
            std::array<std::int32_t, 3> chunk{};
            constexpr std::array<int, 3> sizes{CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z};
            glm::mat4 translated(1.0f);
            translated[3] = item.model[3];
            // A refused submission records unsupported coverage and still draws. It writes no
            // identity (the draw must not inherit the previous one) and never throws, so the
            // original draw and the state restore below are unaffected.
            std::string_view refusal;
            if (item.model != translated || item.model[3].w != 1.0f) {
                refusal = "water_submission_transform_unavailable";
            }
            for (int axis = 0; axis < 3 && refusal.empty(); ++axis) {
                const auto index = static_cast<std::size_t>(axis);
                const double coordinate = static_cast<double>(item.model[3][axis]) / sizes[index];
                if (!std::isfinite(coordinate) || std::trunc(coordinate) != coordinate ||
                    // Beyond this range adjacent integer chunks alias in float model origins.
                    coordinate <= -16777216.0 || coordinate >= 16777216.0 ||
                    coordinate < std::numeric_limits<std::int32_t>::min() ||
                    coordinate > std::numeric_limits<std::int32_t>::max()) {
                    refusal = "water_submission_chunk_unavailable";
                    break;
                }
                chunk[index] = static_cast<std::int32_t>(coordinate);
            }
            if (!refusal.empty()) {
                capture->unsupported(
                    refusal, 0, DiagnosticOwnership::Live, DiagnosticPass::Forward);
                capture->clear_current_identity();
            } else {
                // At most three int32 coordinates and one uint32 count: under 96 bytes.
                const std::string mesh_key = "water/chunk/" + std::to_string(chunk[0]) + "/" +
                                             std::to_string(chunk[1]) + "/" +
                                             std::to_string(chunk[2]) + "/indices/" +
                                             std::to_string(item.element_count);
                capture->write_current({.mesh_path = {},
                                        .shader_variant = "water",
                                        .chunk = chunk,
                                        .lod = 0,
                                        .ownership = DiagnosticOwnership::Live,
                                        .pass = DiagnosticPass::Forward,
                                        .provenance = DiagnosticProvenance::Mesh,
                                        .generated_mesh = mesh_key});
            }
        }
        glBindVertexArray(item.vao_id);
        Luminumbra::Rendering::AttributedGl::Submit(glDrawElements,
                                                    static_cast<GLenum>(GL_TRIANGLES),
                                                    count,
                                                    static_cast<GLenum>(GL_UNSIGNED_INT),
                                                    nullptr);
        stats.water_draws++;
        stats.water_indices += item.element_count;
    }

    if (capture_visibility_requested) {
        capture_visibility(ctx, input);
    }

    // --- 4. Restore OpenGL State ---
    glBindVertexArray(0);
    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);
    glEnable(GL_CULL_FACE);
    return stats;
}

void WaterPass::capture_visibility(const RenderContext& ctx, const WaterPassInput& input) {
    if (ctx.frozen_replay || ctx.internal_w() > 4096u || ctx.internal_h() > 4096u) {
        return;
    }
    const int width = static_cast<int>(ctx.internal_w());
    const int height = static_cast<int>(ctx.internal_h());
    if (!WaterVisibilityMask::valid_size(width, height) || ctx.lit_scene_depth.id == 0) {
        return;
    }

    GLint draw_fbo = 0, read_fbo = 0, texture = 0, pack_buffer = 0;
    GLint pack_alignment = 0, pack_row_length = 0, pack_skip_rows = 0, pack_skip_pixels = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_fbo);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_fbo);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack_buffer);
    glGetIntegerv(GL_PACK_ALIGNMENT, &pack_alignment);
    glGetIntegerv(GL_PACK_ROW_LENGTH, &pack_row_length);
    glGetIntegerv(GL_PACK_SKIP_ROWS, &pack_skip_rows);
    glGetIntegerv(GL_PACK_SKIP_PIXELS, &pack_skip_pixels);

    // Bound checked before allocation: at most kMaxPixels * 4 bytes read back.
    const std::size_t count = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    std::vector<unsigned char> rgba(count * 4u);
    GLuint fbo = 0, color = 0;
    glGenFramebuffers(1, &fbo);
    glGenTextures(1, &color);
    glBindTexture(GL_TEXTURE_2D, color);
    Luminumbra::Rendering::PassGl::label_gl_object(GL_TEXTURE, color, "water_pass.color");
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, width, height);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    Luminumbra::Rendering::PassGl::label_gl_object(GL_FRAMEBUFFER, fbo, "water_pass.fbo");
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(texture));
    // Share the exact opaque depth used by the real draw. Depth writes stay OFF.
    glFramebufferRenderbuffer(
        GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, ctx.lit_scene_depth.id);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
        const GLfloat zero[4] = {0, 0, 0, 0};
        // Initialize every texel even when the real draw inherits a scissor or
        // color write mask. Unwritten pixels must never become water evidence.
        glClearTexImage(color, 0, GL_RGBA, GL_FLOAT, zero);
        glDisable(GL_BLEND);
        // Diagnostics can bind a distinct program variant. Uniform locations
        // belong to the program actually drawing, including during this replay.
        GLint visibility_program = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &visibility_program);
        const GLint model_location =
            glGetUniformLocation(static_cast<GLuint>(visibility_program), "u_model");
        // Same program, uniforms, animated vertices and fragment discards. Alpha
        // is nonzero for every surviving water fragment, independent of its hue.
        for (const auto& item : input.draw_items) {
            const GLsizei elements = WaterElementCount(item.element_count);
            if (elements == 0) {
                continue;
            }
            glUniformMatrix4fv(model_location, 1, GL_FALSE, &item.model[0][0]);
            glBindVertexArray(item.vao_id);
            AttributedGl::Submit(glDrawElements,
                                 static_cast<GLenum>(GL_TRIANGLES),
                                 elements,
                                 static_cast<GLenum>(GL_UNSIGNED_INT),
                                 nullptr);
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glPixelStorei(GL_PACK_ROW_LENGTH, 0);
        glPixelStorei(GL_PACK_SKIP_ROWS, 0);
        glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
        glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        if (glGetError() == GL_NO_ERROR) {
            m_visibility_mask = WaterVisibilityMask::FromRgba(width, height, rgba);
        }
        glEnable(GL_BLEND);
    }
    glPixelStorei(GL_PACK_ALIGNMENT, pack_alignment);
    glPixelStorei(GL_PACK_ROW_LENGTH, pack_row_length);
    glPixelStorei(GL_PACK_SKIP_ROWS, pack_skip_rows);
    glPixelStorei(GL_PACK_SKIP_PIXELS, pack_skip_pixels);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(pack_buffer));
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(draw_fbo));
    glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(read_fbo));
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(texture));
    glDeleteTextures(1, &color);
    glDeleteFramebuffers(1, &fbo);
}

} // namespace Luminumbra::Rendering
