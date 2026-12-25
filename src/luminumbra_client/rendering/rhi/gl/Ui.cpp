/*
 * This source file is part of RmlUi, the HTML/CSS Interface Middleware
 *
 * For the latest information, see http://github.com/mikke89/RmlUi
 *
 * Copyright (c) 2008-2010 CodePoint Ltd, Shift Technology Ltd
 * Copyright (c) 2019-2023 The RmlUi Team, and contributors
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 *
 */

#include "../Ui.h"
#include "../GraphicsDevice.h"
#include "../PassResources.h"
#include "../UiBackend.h"
#include "FrameBuffers.h"
#include "LegacyLabels.h"
#include "Resources.h"
#include "UiCommands.h"
#include <RmlUi/Core/Log.h>
#include <array>
#include <cstdlib>
#include <limits>
#include <unordered_map>

namespace Luminumbra::Rendering::Rhi {

// The canvas has already bound the output and set the state.
bool Gl::clear_ui(const UiClear& command) {
    if (command.part == UiClear::Part::Stencil) {
        glClear(GL_STENCIL_BUFFER_BIT);
        return true;
    }
    if (command.part == UiClear::Part::OpaqueBlack)
        glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    return true;
}

bool Gl::copy_ui(const UiCopy& command) {
    const auto input = Resources::name(command.resources, command.source);
    if (command.texture) {
        const auto image = Resources::name(command.resources, command.texture);
        if (!input || !image || command.destination)
            return false;
        glBindTexture(GL_TEXTURE_2D, image);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, input);
        glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, command.to.right, command.to.top);
        return true;
    }
    const auto output = Resources::name(command.resources, command.destination);
    if (!input || !output || input == output)
        return false;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, input);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, output);
    const auto &from = command.from, &to = command.to;
    glBlitFramebuffer(from.left,
                      from.bottom,
                      from.right,
                      from.top,
                      to.left,
                      to.bottom,
                      to.right,
                      to.top,
                      GL_COLOR_BUFFER_BIT,
                      command.linear ? GL_LINEAR : GL_NEAREST);
    return true;
}

namespace Ui {
namespace {
using Gl::Resources;

// Context-thread tokens do not alias after renderer destruction or slot reuse.
Canvas::Token next_token() {
    static Canvas::Token next = 0;
    if (++next >= std::numeric_limits<Canvas::Token>::max() - 1)
        std::abort();
    return next;
}

// The canvas tells its objects apart by their OpenGL names. Without OpenGL it counts them.
GLuint counted_name() {
    static GLuint last = 0;
    if (++last == 0)
        std::abort();
    return last;
}

struct FramebufferData {
    int width, height;
    GLuint framebuffer;
    GLuint color_tex_buffer;
    GLuint color_render_buffer;
    GLuint depth_stencil_buffer;
    bool owns_depth_stencil_buffer;
};

static void CheckGLError(const char* operation_name) {
#ifdef RMLUI_DEBUG
    GLenum error_code = glGetError();
    if (error_code != GL_NO_ERROR) {
        static const std::pair<GLenum, const char*> error_names[] = {
            {GL_INVALID_ENUM, "GL_INVALID_ENUM"},
            {GL_INVALID_VALUE, "GL_INVALID_VALUE"},
            {GL_INVALID_OPERATION, "GL_INVALID_OPERATION"},
            {GL_OUT_OF_MEMORY, "GL_OUT_OF_MEMORY"}};
        const char* error_str = "''";
        for (auto& err : error_names) {
            if (err.first == error_code) {
                error_str = err.second;
                break;
            }
        }
        Rml::Log::Message(Rml::Log::LT_ERROR,
                          "OpenGL error during %s. Error code 0x%x (%s).",
                          operation_name,
                          error_code,
                          error_str);
    }
#endif
    (void)operation_name;
}

static void DestroyFramebuffer(FramebufferData& fb);

static bool CreateFramebuffer(FramebufferData& out_fb,
                              int width,
                              int height,
                              int samples,
                              bool stencil,
                              GLuint shared_depth_stencil_buffer) {
    if (without_opengl()) {
        out_fb = {.width = width,
                  .height = height,
                  .framebuffer = counted_name(),
                  .color_tex_buffer = samples > 0 ? 0 : counted_name(),
                  .color_render_buffer = samples > 0 ? counted_name() : 0,
                  .depth_stencil_buffer = !stencil ? 0
                                          : shared_depth_stencil_buffer
                                              ? shared_depth_stencil_buffer
                                              : counted_name(),
                  .owns_depth_stencil_buffer = !shared_depth_stencil_buffer};
        return true;
    }
    constexpr GLint wrap_mode = GL_CLAMP_TO_BORDER;
    const auto color_format = Gl::native_format(StorageFormat::RGBA8Unorm);
    constexpr GLint min_mag_filter = GL_LINEAR; // GL_NEAREST
    constexpr std::array<float, 4> border_color{};

    GLuint framebuffer = 0;
    GLuint color_tex_buffer = 0;
    GLuint color_render_buffer = 0;
    GLuint depth_stencil_buffer = 0;
    const auto cleanup = [&]() {
        FramebufferData partial_fb{.width = width,
                                   .height = height,
                                   .framebuffer = framebuffer,
                                   .color_tex_buffer = color_tex_buffer,
                                   .color_render_buffer = color_render_buffer,
                                   .depth_stencil_buffer = depth_stencil_buffer,
                                   .owns_depth_stencil_buffer = !shared_depth_stencil_buffer};
        DestroyFramebuffer(partial_fb);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glBindTexture(GL_TEXTURE_2D, 0);
        glBindRenderbuffer(GL_RENDERBUFFER, 0);
        out_fb = {};
    };

    glGenFramebuffers(1, &framebuffer);
    if (!framebuffer) {
        cleanup();
        return false;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    Gl::label_gl_object(GL_FRAMEBUFFER, framebuffer, "ui.framebuffer");

    if (samples > 0) {
        glGenRenderbuffers(1, &color_render_buffer);
        if (!color_render_buffer) {
            cleanup();
            return false;
        }
        glBindRenderbuffer(GL_RENDERBUFFER, color_render_buffer);
        Gl::label_gl_object(GL_RENDERBUFFER, color_render_buffer, "ui.color_render_buffer");
        glRenderbufferStorageMultisample(
            GL_RENDERBUFFER, samples, color_format.storage, width, height);
        glFramebufferRenderbuffer(
            GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color_render_buffer);
    } else {
        glGenTextures(1, &color_tex_buffer);
        if (!color_tex_buffer) {
            cleanup();
            return false;
        }
        glBindTexture(GL_TEXTURE_2D, color_tex_buffer);
        Gl::label_gl_object(GL_TEXTURE, color_tex_buffer, "ui.color_tex_buffer");
        glTexImage2D(GL_TEXTURE_2D,
                     0,
                     static_cast<GLint>(color_format.storage),
                     width,
                     height,
                     0,
                     color_format.pixels,
                     color_format.type,
                     nullptr);

        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, min_mag_filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, min_mag_filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap_mode);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap_mode);
        glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, border_color.data());

        glFramebufferTexture2D(
            GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color_tex_buffer, 0);
    }

    // Create depth/stencil buffer storage attachment.
    if (stencil) {
        if (shared_depth_stencil_buffer) {
            // Share depth/stencil buffer
            depth_stencil_buffer = shared_depth_stencil_buffer;
        } else {
            // Create new depth/stencil buffer
            glGenRenderbuffers(1, &depth_stencil_buffer);
            if (!depth_stencil_buffer) {
                cleanup();
                return false;
            }
            glBindRenderbuffer(GL_RENDERBUFFER, depth_stencil_buffer);
            Gl::label_gl_object(GL_RENDERBUFFER, depth_stencil_buffer, "ui.depth_stencil_buffer");

            glRenderbufferStorageMultisample(
                GL_RENDERBUFFER,
                samples,
                Gl::native_format(StorageFormat::Depth24Stencil8).storage,
                width,
                height);
        }

        glFramebufferRenderbuffer(
            GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depth_stencil_buffer);
    }

    const GLuint framebuffer_status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (framebuffer_status != GL_FRAMEBUFFER_COMPLETE) {
        Rml::Log::Message(Rml::Log::LT_ERROR,
                          "OpenGL framebuffer could not be generated. Error code %x.",
                          framebuffer_status);
        cleanup();
        return false;
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindRenderbuffer(GL_RENDERBUFFER, 0);

    CheckGLError("CreateFramebuffer");

    out_fb = {};
    out_fb.width = width;
    out_fb.height = height;
    out_fb.framebuffer = framebuffer;
    out_fb.color_tex_buffer = color_tex_buffer;
    out_fb.color_render_buffer = color_render_buffer;
    out_fb.depth_stencil_buffer = depth_stencil_buffer;
    out_fb.owns_depth_stencil_buffer = !shared_depth_stencil_buffer;

    return true;
}

static void DestroyFramebuffer(FramebufferData& fb) {
    if (without_opengl()) {
        fb = {};
        return;
    }
    if (fb.framebuffer)
        glDeleteFramebuffers(1, &fb.framebuffer);
    if (fb.color_tex_buffer)
        glDeleteTextures(1, &fb.color_tex_buffer);
    if (fb.color_render_buffer)
        glDeleteRenderbuffers(1, &fb.color_render_buffer);
    if (fb.owns_depth_stencil_buffer && fb.depth_stencil_buffer)
        glDeleteRenderbuffers(1, &fb.depth_stencil_buffer);
    fb = {};
}

static GLuint CreateTexture(std::span<const unsigned char> source_data, int width, int height) {
    if (without_opengl())
        return counted_name();
    GLuint texture_id = 0;
    glGenTextures(1, &texture_id);
    if (texture_id == 0)
        return 0;

    glBindTexture(GL_TEXTURE_2D, texture_id);
    Gl::label_gl_object(GL_TEXTURE, texture_id, "ui.texture_id");

    const auto format = Gl::native_format(StorageFormat::RGBA8Unorm);
    // Bound stale-error drain so a lost context cannot spin indefinitely.
    for (int attempt = 0; attempt < 16 && glGetError() != GL_NO_ERROR; ++attempt) {}
    glTexImage2D(GL_TEXTURE_2D,
                 0,
                 static_cast<GLint>(format.storage),
                 width,
                 height,
                 0,
                 format.pixels,
                 format.type,
                 source_data.data());
    if (glGetError() != GL_NO_ERROR) {
        glDeleteTextures(1, &texture_id);
        glBindTexture(GL_TEXTURE_2D, 0);
        return 0;
    }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);

    glBindTexture(GL_TEXTURE_2D, 0);

    return texture_id;
}

static bool CreateGeometry(GLuint& vao,
                           GLuint& vbo,
                           GLuint& ibo,
                           std::span<const std::byte> vertices,
                           std::span<const int> indices) {
    if (without_opengl()) {
        vao = counted_name();
        vbo = counted_name();
        ibo = counted_name();
        return true;
    }
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glGenBuffers(1, &ibo);
    if (!vao || !vbo || !ibo) {
        glDeleteVertexArrays(1, &vao);
        glDeleteBuffers(1, &vbo);
        glDeleteBuffers(1, &ibo);
        return false;
    }
    glBindVertexArray(vao);
    Gl::label_gl_object(GL_VERTEX_ARRAY, vao, "ui.vao");
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    Gl::label_gl_object(GL_BUFFER, vbo, "ui.vbo");
    glBufferData(GL_ARRAY_BUFFER,
                 static_cast<GLsizeiptr>(vertices.size_bytes()),
                 vertices.data(),
                 GL_STATIC_DRAW);
    // Packed xy, premultiplied RGBA8, uv. The callback verifies this ABI.
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 20, nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, 20, reinterpret_cast<void*>(8));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 20, reinterpret_cast<void*>(12));
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
    Gl::label_gl_object(GL_BUFFER, ibo, "ui.ibo");
    glBufferData(GL_ELEMENT_ARRAY_BUFFER,
                 static_cast<GLsizeiptr>(indices.size_bytes()),
                 indices.data(),
                 GL_STATIC_DRAW);
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    CheckGLError("CompileGeometry");
    return true;
}

} // namespace

struct Canvas::Storage {
    RenderResourceRegistry resources;
    std::unordered_map<Token, Geometry> geometries;
    std::unordered_map<Token, TextureHandle> textures;
    std::unordered_map<GLuint, FramebufferData> targets;
    TargetHandle output;
    bool window = true; // Until a layer is bound.
    int clip_reference = 0;
    // What OpenGL is set to, for the other backends.
    UiState state;
    bool blending = false, stencil_enabled = false;
    UiState::Blend blend = UiState::Blend::Premultiplied;
    UiState::Stencil stencil = UiState::Stencil::Any;
    UiState current() const {
        auto result = state;
        result.blend = blending ? blend : UiState::Blend::Off;
        result.stencil = stencil_enabled ? stencil : UiState::Stencil::Off;
        result.reference = clip_reference;
        return result;
    }
    void clear(UiClear::Part part) const {
        (void)current_device().graphics().clear_ui({resources, output, window, part, current()});
    }
    struct GLStateBackup {
        bool enable_cull_face;
        bool enable_blend;
        bool enable_stencil_test;
        bool enable_scissor_test;
        bool enable_depth_test;

        int viewport[4];
        int scissor[4];

        int active_texture;

        int stencil_clear_value;
        float color_clear_value[4];
        unsigned char color_writemask[4];

        int blend_equation_rgb;
        int blend_equation_alpha;
        int blend_src_rgb;
        int blend_dst_rgb;
        int blend_src_alpha;
        int blend_dst_alpha;

        struct Stencil {
            int func;
            int ref;
            int value_mask;
            int writemask;
            int fail;
            int pass_depth_fail;
            int pass_depth_pass;
        };
        Stencil stencil_front;
        Stencil stencil_back;
    };
    GLStateBackup glstate_backup = {};
};

Canvas::Canvas()
    : storage(std::make_unique<Storage>()) {}
Canvas::~Canvas() {
    while (!storage->geometries.empty())
        release_geometry(storage->geometries.begin()->first);
    while (!storage->textures.empty())
        release_texture(storage->textures.begin()->first);
    for (auto& entry : storage->targets)
        DestroyFramebuffer(entry.second);
}

Canvas::Token Canvas::compile(std::span<const std::byte> vertices, std::span<const int> indices) {
    if (vertices.empty() || vertices.size() % 20 != 0 || indices.empty() ||
        vertices.size() > static_cast<std::size_t>(std::numeric_limits<GLsizeiptr>::max()) ||
        indices.size_bytes() > static_cast<std::size_t>(std::numeric_limits<GLsizeiptr>::max()) ||
        indices.size() > static_cast<std::size_t>(std::numeric_limits<GLsizei>::max()))
        return {};
    GLuint vao = 0, vbo = 0, ibo = 0;
    if (!CreateGeometry(vao, vbo, ibo, vertices, indices))
        return {};

    const auto token = next_token();
    const auto handle = Resources::track<ResourceKind::Geometry>(storage->resources, vao);
    if (auto* backend = current_device().ui())
        (void)backend->create_ui_mesh(handle, vertices, indices);
    storage->geometries.emplace(
        token,
        Geometry{handle,
                 Gl::frame_buffers().insert_buffer(vbo, vertices.size_bytes()),
                 Gl::frame_buffers().insert_buffer(ibo, indices.size_bytes()),
                 static_cast<int>(indices.size())});
    return token;
}

const Geometry* Canvas::geometry(Token token) const {
    const auto it = storage->geometries.find(token);
    return it == storage->geometries.end() ? nullptr : &it->second;
}

void Canvas::release_geometry(Token token) {
    if (const auto* mesh = geometry(token)) {
        auto& registry = storage->resources;
        const auto vao = Resources::name(registry, mesh->handle);
        if (auto* backend = current_device().ui())
            backend->release_ui(mesh->handle);
        const bool released = registry.release(mesh->handle);
        if (without_opengl()) {
            Gl::frame_buffers().retire(mesh->vertices);
            Gl::frame_buffers().retire(mesh->indices);
        } else {
            if (released)
                glDeleteVertexArrays(1, &vao);
            Gl::release_buffer(mesh->vertices);
            Gl::release_buffer(mesh->indices);
        }
        storage->geometries.erase(token);
    }
}

Canvas::Token Canvas::create_texture(std::span<const unsigned char> pixels, int width, int height) {
    if (width < 1 || height < 1 ||
        (!pixels.empty() &&
         pixels.size() != static_cast<u64>(width) * static_cast<u64>(height) * 4))
        return {};
    const auto image = CreateTexture(pixels, width, height);
    if (!image)
        return {};
    const auto token = next_token();
    const auto handle = Resources::track<ResourceKind::Texture>(storage->resources, image);
    if (auto* backend = current_device().ui())
        (void)backend->create_ui_texture(handle, pixels, width, height);
    storage->textures.emplace(token, handle);
    return token;
}

bool Canvas::update_texture(Token token,
                            std::span<const unsigned char> pixels,
                            int width,
                            int height) {
    const auto handle = texture(token);
    if (!handle || width < 1 || height < 1 ||
        pixels.size() != static_cast<u64>(width) * static_cast<u64>(height) * 4 ||
        without_opengl())
        return false;
    const auto name = Resources::name(storage->resources, handle);
    GLint bound = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
    glBindTexture(GL_TEXTURE_2D, name);
    GLint have_width = 0;
    GLint have_height = 0;
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &have_width);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &have_height);
    const bool same = have_width == width && have_height == height;
    if (same) {
        const auto format = Gl::native_format(StorageFormat::RGBA8Unorm);
        glTexSubImage2D(
            GL_TEXTURE_2D, 0, 0, 0, width, height, format.pixels, format.type, pixels.data());
    }
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(bound));
    return same;
}

TextureHandle Canvas::texture(Token token) const {
    const auto it = storage->textures.find(token);
    return it == storage->textures.end() ? TextureHandle{} : it->second;
}

void Canvas::release_texture(Token token) {
    const auto handle = texture(token);
    auto& registry = storage->resources;
    const auto name = Resources::name(registry, handle);
    if (auto* backend = current_device().ui(); backend && handle)
        backend->release_ui(handle);
    if (registry.release(handle) && !without_opengl())
        glDeleteTextures(1, &name);
    storage->textures.erase(token);
}

void Canvas::draw(ProgramHandle program,
                  const Geometry& mesh,
                  TextureHandle image,
                  TextureHandle mask,
                  bool keep_image) const {
    if (!Gl::buffer_name(mesh.vertices) || !Gl::buffer_name(mesh.indices))
        return;
    // Never sample the attachment currently being written, including when
    // the postprocess targets have just exchanged roles.
    if (storage->output && (image || mask)) {
        const auto& registry = storage->resources;
        const auto it = storage->targets.find(Resources::name(registry, storage->output));
        if (it == storage->targets.end())
            return;
        const auto color = it->second.color_tex_buffer;
        if (color &&
            (color == Resources::name(registry, image) || color == Resources::name(registry, mask)))
            return;
    }
    const UiDraw command{storage->resources,
                         program,
                         mesh.handle,
                         mesh.count,
                         storage->output,
                         storage->window,
                         image,
                         mask,
                         keep_image,
                         storage->current()};
    if (current_device().graphics().draw_ui(command))
        CheckGLError("RenderCompiledGeometry");
}

void Canvas::begin(int viewport_width, int viewport_height) {
    storage->state = {};
    storage->blending = storage->stencil_enabled = true;
    storage->blend = UiState::Blend::Premultiplied;
    storage->stencil = UiState::Stencil::Any;
    storage->clip_reference = 1;
    if (without_opengl())
        return viewport(0, 0, viewport_width, viewport_height);

    auto& glstate_backup = storage->glstate_backup;
    // Backup GL state.
    glstate_backup.enable_cull_face = glIsEnabled(GL_CULL_FACE);
    glstate_backup.enable_blend = glIsEnabled(GL_BLEND);
    glstate_backup.enable_stencil_test = glIsEnabled(GL_STENCIL_TEST);
    glstate_backup.enable_scissor_test = glIsEnabled(GL_SCISSOR_TEST);
    glstate_backup.enable_depth_test = glIsEnabled(GL_DEPTH_TEST);

    glGetIntegerv(GL_VIEWPORT, glstate_backup.viewport);
    glGetIntegerv(GL_SCISSOR_BOX, glstate_backup.scissor);

    glGetIntegerv(GL_ACTIVE_TEXTURE, &glstate_backup.active_texture);

    glGetIntegerv(GL_STENCIL_CLEAR_VALUE, &glstate_backup.stencil_clear_value);
    glGetFloatv(GL_COLOR_CLEAR_VALUE, glstate_backup.color_clear_value);
    glGetBooleanv(GL_COLOR_WRITEMASK, glstate_backup.color_writemask);

    glGetIntegerv(GL_BLEND_EQUATION_RGB, &glstate_backup.blend_equation_rgb);
    glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &glstate_backup.blend_equation_alpha);
    glGetIntegerv(GL_BLEND_SRC_RGB, &glstate_backup.blend_src_rgb);
    glGetIntegerv(GL_BLEND_DST_RGB, &glstate_backup.blend_dst_rgb);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &glstate_backup.blend_src_alpha);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &glstate_backup.blend_dst_alpha);

    glGetIntegerv(GL_STENCIL_FUNC, &glstate_backup.stencil_front.func);
    glGetIntegerv(GL_STENCIL_REF, &glstate_backup.stencil_front.ref);
    glGetIntegerv(GL_STENCIL_VALUE_MASK, &glstate_backup.stencil_front.value_mask);
    glGetIntegerv(GL_STENCIL_WRITEMASK, &glstate_backup.stencil_front.writemask);
    glGetIntegerv(GL_STENCIL_FAIL, &glstate_backup.stencil_front.fail);
    glGetIntegerv(GL_STENCIL_PASS_DEPTH_FAIL, &glstate_backup.stencil_front.pass_depth_fail);
    glGetIntegerv(GL_STENCIL_PASS_DEPTH_PASS, &glstate_backup.stencil_front.pass_depth_pass);

    glGetIntegerv(GL_STENCIL_BACK_FUNC, &glstate_backup.stencil_back.func);
    glGetIntegerv(GL_STENCIL_BACK_REF, &glstate_backup.stencil_back.ref);
    glGetIntegerv(GL_STENCIL_BACK_VALUE_MASK, &glstate_backup.stencil_back.value_mask);
    glGetIntegerv(GL_STENCIL_BACK_WRITEMASK, &glstate_backup.stencil_back.writemask);
    glGetIntegerv(GL_STENCIL_BACK_FAIL, &glstate_backup.stencil_back.fail);
    glGetIntegerv(GL_STENCIL_BACK_PASS_DEPTH_FAIL, &glstate_backup.stencil_back.pass_depth_fail);
    glGetIntegerv(GL_STENCIL_BACK_PASS_DEPTH_PASS, &glstate_backup.stencil_back.pass_depth_pass);

    // Setup expected GL state.
    viewport(0, 0, viewport_width, viewport_height);

    glClearStencil(0);
    glClearColor(0, 0, 0, 0);

    glActiveTexture(GL_TEXTURE0);

    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);

    // Set blending function for premultiplied alpha.
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

    // We do blending in nonlinear sRGB space because that is the common practice and gives results
    // that we are used to.
    glDisable(GL_FRAMEBUFFER_SRGB);

    glEnable(GL_STENCIL_TEST);
    glStencilFunc(GL_ALWAYS, 1, GLuint(-1));
    glStencilMask(GLuint(-1));
    glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);

    glDisable(GL_DEPTH_TEST);
}

void Canvas::end() {
    if (without_opengl())
        return;
    const auto& glstate_backup = storage->glstate_backup;
    // Restore GL state.
    if (glstate_backup.enable_cull_face)
        glEnable(GL_CULL_FACE);
    else
        glDisable(GL_CULL_FACE);

    if (glstate_backup.enable_blend)
        glEnable(GL_BLEND);
    else
        glDisable(GL_BLEND);

    if (glstate_backup.enable_stencil_test)
        glEnable(GL_STENCIL_TEST);
    else
        glDisable(GL_STENCIL_TEST);

    if (glstate_backup.enable_scissor_test)
        glEnable(GL_SCISSOR_TEST);
    else
        glDisable(GL_SCISSOR_TEST);

    if (glstate_backup.enable_depth_test)
        glEnable(GL_DEPTH_TEST);
    else
        glDisable(GL_DEPTH_TEST);

    glViewport(glstate_backup.viewport[0],
               glstate_backup.viewport[1],
               glstate_backup.viewport[2],
               glstate_backup.viewport[3]);
    glScissor(glstate_backup.scissor[0],
              glstate_backup.scissor[1],
              glstate_backup.scissor[2],
              glstate_backup.scissor[3]);

    glActiveTexture(static_cast<GLenum>(glstate_backup.active_texture));

    glClearStencil(glstate_backup.stencil_clear_value);
    glClearColor(glstate_backup.color_clear_value[0],
                 glstate_backup.color_clear_value[1],
                 glstate_backup.color_clear_value[2],
                 glstate_backup.color_clear_value[3]);
    glColorMask(glstate_backup.color_writemask[0],
                glstate_backup.color_writemask[1],
                glstate_backup.color_writemask[2],
                glstate_backup.color_writemask[3]);

    glBlendEquationSeparate(static_cast<GLenum>(glstate_backup.blend_equation_rgb),
                            static_cast<GLenum>(glstate_backup.blend_equation_alpha));
    glBlendFuncSeparate(static_cast<GLenum>(glstate_backup.blend_src_rgb),
                        static_cast<GLenum>(glstate_backup.blend_dst_rgb),
                        static_cast<GLenum>(glstate_backup.blend_src_alpha),
                        static_cast<GLenum>(glstate_backup.blend_dst_alpha));

    glStencilFuncSeparate(GL_FRONT,
                          static_cast<GLenum>(glstate_backup.stencil_front.func),
                          glstate_backup.stencil_front.ref,
                          static_cast<GLuint>(glstate_backup.stencil_front.value_mask));
    glStencilMaskSeparate(GL_FRONT, static_cast<GLuint>(glstate_backup.stencil_front.writemask));
    glStencilOpSeparate(GL_FRONT,
                        static_cast<GLenum>(glstate_backup.stencil_front.fail),
                        static_cast<GLenum>(glstate_backup.stencil_front.pass_depth_fail),
                        static_cast<GLenum>(glstate_backup.stencil_front.pass_depth_pass));

    glStencilFuncSeparate(GL_BACK,
                          static_cast<GLenum>(glstate_backup.stencil_back.func),
                          glstate_backup.stencil_back.ref,
                          static_cast<GLuint>(glstate_backup.stencil_back.value_mask));
    glStencilMaskSeparate(GL_BACK, static_cast<GLuint>(glstate_backup.stencil_back.writemask));
    glStencilOpSeparate(GL_BACK,
                        static_cast<GLenum>(glstate_backup.stencil_back.fail),
                        static_cast<GLenum>(glstate_backup.stencil_back.pass_depth_fail),
                        static_cast<GLenum>(glstate_backup.stencil_back.pass_depth_pass));

    CheckGLError("EndFrame");
}

void Canvas::viewport(int x, int y, int width, int height) {
    storage->state.viewport = {x, y, width, height};
    if (without_opengl())
        return;
    glViewport(x, y, width, height);
}
void Canvas::clear(bool opaque) {
    storage->clear(opaque ? UiClear::Part::OpaqueBlack : UiClear::Part::Transparent);
}
void Canvas::scissor(bool enabled) {
    storage->state.scissored = enabled;
    if (without_opengl())
        return;
    if (enabled)
        glEnable(GL_SCISSOR_TEST);
    else
        glDisable(GL_SCISSOR_TEST);
}
void Canvas::scissor(int x, int y, int width, int height) {
    storage->state.scissor = {x, y, width, height};
    if (without_opengl())
        return;
    glScissor(x, y, width, height);
}
void Canvas::clip(bool enabled) {
    storage->stencil_enabled = enabled;
    if (without_opengl())
        return;
    if (enabled)
        glEnable(GL_STENCIL_TEST);
    else
        glDisable(GL_STENCIL_TEST);
}
void Canvas::begin_clip(Clip operation) {
    auto& reference = storage->clip_reference;
    if (operation == Clip::Intersect) {
        ++reference;
    } else {
        storage->clear(UiClear::Part::Stencil);
        reference = operation == Clip::Set ? 1 : 0;
    }
    storage->stencil =
        operation == Clip::Intersect ? UiState::Stencil::Increase : UiState::Stencil::Replace;
    if (without_opengl())
        return;
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glStencilFunc(GL_ALWAYS, 1, ~0u);
    glStencilOp(GL_KEEP, GL_KEEP, operation == Clip::Intersect ? GL_INCR : GL_REPLACE);
}
void Canvas::end_clip() {
    storage->stencil = UiState::Stencil::Equal;
    if (without_opengl())
        return;
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    glStencilFunc(GL_EQUAL, storage->clip_reference, ~0u);
}
void Canvas::blend(bool enabled) {
    storage->blending = enabled;
    if (without_opengl())
        return;
    if (enabled)
        glEnable(GL_BLEND);
    else
        glDisable(GL_BLEND);
}
void Canvas::opacity(float factor) {
    storage->blend = UiState::Blend::Factor;
    storage->state.factor = factor;
    if (without_opengl())
        return;
    glBlendFunc(GL_CONSTANT_COLOR, GL_ZERO);
    glBlendColor(factor, factor, factor, factor);
}
void Canvas::premultiplied() {
    storage->blend = UiState::Blend::Premultiplied;
    if (without_opengl())
        return;
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
}

bool Canvas::create_target(
    Target& target, int width, int height, int samples, bool stencil, DepthHandle shared) {
    auto& registry = storage->resources;
    const auto depth = Resources::name(registry, shared);
    FramebufferData fb{};
    if (width < 1 || height < 1 || samples < 0 || target.IsValid() ||
        (shared && (!stencil || !depth)) ||
        !CreateFramebuffer(fb, width, height, samples, stencil, depth))
        return false;
    storage->targets.emplace(fb.framebuffer, fb);
    target = {width,
              height,
              Resources::track<ResourceKind::Target>(registry, fb.framebuffer),
              Resources::track<ResourceKind::Texture>(registry, fb.color_tex_buffer),
              shared ? shared
                     : Resources::track<ResourceKind::DepthAttachment>(registry,
                                                                       fb.depth_stencil_buffer)};
    if (auto* backend = current_device().ui())
        (void)backend->create_ui_layer({target.framebuffer,
                                        target.image,
                                        stencil ? target.depth_stencil_buffer : DepthHandle{},
                                        width,
                                        height,
                                        samples});
    return true;
}

void Canvas::destroy_target(Target& target) {
    auto& registry = storage->resources;
    const auto name = Resources::name(registry, target.framebuffer);
    auto it = storage->targets.find(name);
    if (it == storage->targets.end())
        return;
    if (auto* backend = current_device().ui()) {
        backend->release_ui(target.framebuffer);
        if (target.image)
            backend->release_ui(target.image);
        if (it->second.owns_depth_stencil_buffer && target.depth_stencil_buffer)
            backend->release_ui(target.depth_stencil_buffer);
    }
    (void)registry.release(target.framebuffer);
    (void)registry.release(target.image);
    if (it->second.owns_depth_stencil_buffer)
        (void)registry.release(target.depth_stencil_buffer);
    DestroyFramebuffer(it->second);
    storage->targets.erase(it);
    target = {};
}

void Canvas::bind(TargetHandle target) {
    storage->output = target;
    storage->window = false;
    if (without_opengl())
        return;
    const auto name = Resources::name(storage->resources, target);
    // A failed base layer restores the window binding but cannot draw there.
    if (!target || name)
        glBindFramebuffer(GL_FRAMEBUFFER, name);
}
void Canvas::window() {
    storage->window = true;
    storage->output = {};
    if (without_opengl())
        return;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glActiveTexture(GL_TEXTURE0);
}
bool Canvas::resolve(const Target& source, const Target& destination) {
    return blit(source,
                destination,
                {0, 0, source.width, source.height},
                {0, 0, destination.width, destination.height},
                Sampling::Nearest);
}
bool Canvas::blit(
    const Target& source, const Target& destination, Rect from, Rect to, Sampling sampling) {
    const UiCopy command{storage->resources,
                         source.framebuffer,
                         destination.framebuffer,
                         {},
                         {from.left, from.bottom, from.right, from.top},
                         {to.left, to.bottom, to.right, to.top},
                         sampling == Sampling::Linear,
                         storage->current()};
    if (!current_device().graphics().copy_ui(command))
        return false;
    storage->output = destination.framebuffer;
    storage->window = false;
    return true;
}
void Canvas::copy_to_texture(const Target& source, TextureHandle texture, int width, int height) {
    if (!texture || texture == source.image)
        return;
    const UiCopy::Edges region{0, 0, width, height};
    (void)current_device().graphics().copy_ui({storage->resources,
                                               source.framebuffer,
                                               {},
                                               texture,
                                               region,
                                               region,
                                               false,
                                               storage->current()});
}

} // namespace Ui
} // namespace Luminumbra::Rendering::Rhi
