#include "../DecalBoxDraw.h"
#include "../../AttributedGl.h"
#include "../PassResources.h"
#include "../Program.h"
#include "LegacyLabels.h"
#include "LegacyResources.h"
#include "Resources.h"

#include <algorithm>
#include <array>
#include <glad/glad.h>
#include <utility>

namespace Luminumbra::Rendering::Rhi {
namespace {
constexpr GLsizei kBoxVertices = 36;
constexpr std::array<GLenum, 3> kDrawBuffers = {
    GL_NONE, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2}; // the shader writes locations 1 and 2
constexpr std::array<GLenum, 4> kRestoreBuffers = {
    GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2, GL_COLOR_ATTACHMENT3};

void texture_unit(GLuint unit, GLuint texture) {
    glActiveTexture(GL_TEXTURE0 + unit);
    glBindTexture(GL_TEXTURE_2D, texture);
}

GLuint
make_texture(GLenum internal, GLsizei width, GLsizei height, GLenum filter, const char* label) {
    GLuint name = 0;
    glGenTextures(1, &name);
    glBindTexture(GL_TEXTURE_2D, name);
    glTexStorage2D(GL_TEXTURE_2D, 1, internal, width, height);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, static_cast<GLint>(filter));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, static_cast<GLint>(filter));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    Gl::label_gl_object(GL_TEXTURE, name, label);
    return name;
}
} // namespace

struct DecalBoxDraw::Storage {
    GLuint vao = 0;
    GLuint instance_block = 0;
    GLuint atlas = 0;
    GLuint atlas_width = 0;
    GLuint atlas_height = 0;
    GLuint receiver_table = 0;
    GLuint blank = 0; // 1x1 zero, bound where the G-buffer has no authored attachment
    GLuint normal_copy = 0;
    GLuint copy_width = 0;
    GLuint copy_height = 0;
    GLint previous_vao = 0;
    bool in_frame = false;
};

DecalBoxDraw::DecalBoxDraw() = default;
DecalBoxDraw::~DecalBoxDraw() = default;

void DecalBoxDraw::init_buffers() {
    if (storage_)
        return;
    storage_ = std::make_unique<Storage>();
    if (without_opengl())
        return; // The device makes its own from the images below.
    auto& s = *storage_;
    glGenVertexArrays(1, &s.vao); // no attributes: the box is generated from gl_VertexID
    glBindVertexArray(s.vao);
    Gl::label_gl_object(GL_VERTEX_ARRAY, s.vao, "decal_box.vao");
    glBindVertexArray(0);
    glGenBuffers(1, &s.instance_block);
    glBindBuffer(GL_UNIFORM_BUFFER, s.instance_block);
    glBufferData(GL_UNIFORM_BUFFER,
                 static_cast<GLsizeiptr>(sizeof(DecalBoxInstance) * kDecalBatchSize),
                 nullptr,
                 GL_STREAM_DRAW);
    Gl::label_gl_object(GL_BUFFER, s.instance_block, "decal_box.instances");
    glBindBuffer(GL_UNIFORM_BUFFER, 0);
    s.receiver_table =
        make_texture(GL_R16UI, kDecalReceiverTableSize, 1, GL_NEAREST, "decal_box.receivers");
    const std::array<std::uint16_t, kDecalReceiverTableSize> none{};
    glTexSubImage2D(GL_TEXTURE_2D,
                    0,
                    0,
                    0,
                    kDecalReceiverTableSize,
                    1,
                    GL_RED_INTEGER,
                    GL_UNSIGNED_SHORT,
                    none.data());
    s.blank = make_texture(GL_RGBA8, 1, 1, GL_NEAREST, "decal_box.blank");
    const std::array<std::uint8_t, 4> zero{};
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, zero.data());
    glBindTexture(GL_TEXTURE_2D, 0);
}

void DecalBoxDraw::destroy_buffers() {
    if (!storage_)
        return;
    if (auto& s = *storage_; s.vao) {
        glDeleteVertexArrays(1, &s.vao);
        glDeleteBuffers(1, &s.instance_block);
        const std::array<GLuint, 4> textures = {s.atlas, s.receiver_table, s.blank, s.normal_copy};
        glDeleteTextures(static_cast<GLsizei>(textures.size()), textures.data());
    }
    storage_.reset();
    images_.reset();
}

bool DecalBoxDraw::ready() const {
    return storage_ && (storage_->vao ? storage_->atlas != 0 : images_ && images_->width != 0);
}

void DecalBoxDraw::upload_atlas(std::uint32_t width,
                                std::uint32_t height,
                                std::span<const std::uint8_t> rgba) {
    if (!storage_ || width == 0 || height == 0 ||
        rgba.size() != static_cast<std::size_t>(width) * height * 4u)
        return;
    auto images = std::make_shared<DecalBoxImages>();
    if (images_)
        images->receivers = images_->receivers;
    images->width = width;
    images->height = height;
    images->rgba.assign(rgba.begin(), rgba.end());
    images_ = std::move(images);
    auto& s = *storage_;
    if (!s.vao)
        return;
    if (s.atlas != 0 && (s.atlas_width != width || s.atlas_height != height)) {
        glDeleteTextures(1, &s.atlas);
        s.atlas = 0;
    }
    if (s.atlas == 0) {
        s.atlas = make_texture(GL_RGBA8,
                               static_cast<GLsizei>(width),
                               static_cast<GLsizei>(height),
                               GL_LINEAR,
                               "decal_box.atlas");
        s.atlas_width = width;
        s.atlas_height = height;
    }
    glBindTexture(GL_TEXTURE_2D, s.atlas);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(GL_TEXTURE_2D,
                    0,
                    0,
                    0,
                    static_cast<GLsizei>(width),
                    static_cast<GLsizei>(height),
                    GL_RGBA,
                    GL_UNSIGNED_BYTE,
                    rgba.data());
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glBindTexture(GL_TEXTURE_2D, 0);
}

void DecalBoxDraw::upload_receiver_table(std::span<const std::uint16_t> masks) {
    if (!storage_ || masks.size() != kDecalReceiverTableSize)
        return;
    auto images =
        images_ ? std::make_shared<DecalBoxImages>(*images_) : std::make_shared<DecalBoxImages>();
    std::ranges::copy(masks, images->receivers.begin());
    images_ = std::move(images);
    if (!storage_->vao)
        return;
    glBindTexture(GL_TEXTURE_2D, storage_->receiver_table);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
    glTexSubImage2D(GL_TEXTURE_2D,
                    0,
                    0,
                    0,
                    kDecalReceiverTableSize,
                    1,
                    GL_RED_INTEGER,
                    GL_UNSIGNED_SHORT,
                    masks.data());
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glBindTexture(GL_TEXTURE_2D, 0);
}

bool DecalBoxDraw::begin(const GBuffer& gbuffer, std::uint32_t width, std::uint32_t height) {
    const auto framebuffer = Gl::Resources::name(gbuffer.owner, gbuffer.target);
    const auto position = Gl::Resources::name(gbuffer.owner, gbuffer.position());
    const auto normal = Gl::Resources::name(gbuffer.owner, gbuffer.normal());
    const auto albedo = Gl::Resources::name(gbuffer.owner, gbuffer.albedo());
    const auto depth = Gl::Resources::name(gbuffer.owner, gbuffer.depth());
    const auto authored = Gl::Resources::name(gbuffer.owner, gbuffer.authored());
    if (!ready() || storage_->in_frame || (gbuffer.authored() && !authored) || framebuffer == 0 ||
        position == 0 || normal == 0 || albedo == 0 || depth == 0 || width == 0 || height == 0)
        return false;
    auto& s = *storage_;
    if (s.normal_copy == 0 || s.copy_width != width || s.copy_height != height) {
        if (s.normal_copy != 0)
            glDeleteTextures(1, &s.normal_copy);
        s.normal_copy = make_texture(GL_RGBA8,
                                     static_cast<GLsizei>(width),
                                     static_cast<GLsizei>(height),
                                     GL_NEAREST,
                                     "decal_box.normal_copy");
        s.copy_width = width;
        s.copy_height = height;
    }
    // Decals blend into the normal attachment, so the receiver normal is read from a copy taken
    // once per frame; a texture cannot be sampled while it is also being drawn to.
    glCopyImageSubData(normal,
                       GL_TEXTURE_2D,
                       0,
                       0,
                       0,
                       0,
                       s.normal_copy,
                       GL_TEXTURE_2D,
                       0,
                       0,
                       0,
                       0,
                       static_cast<GLsizei>(width),
                       static_cast<GLsizei>(height),
                       1);

    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glDrawBuffers(static_cast<GLsizei>(kDrawBuffers.size()), kDrawBuffers.data());
    glViewport(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND);

    texture_unit(0, position);
    texture_unit(1, depth);
    texture_unit(2, s.normal_copy);
    texture_unit(3, authored != 0 ? authored : s.blank);
    texture_unit(4, s.atlas);
    texture_unit(5, s.receiver_table);
    glActiveTexture(GL_TEXTURE0);

    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &s.previous_vao);
    glBindVertexArray(s.vao);
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, s.instance_block);
    s.in_frame = true;
    return true;
}

void DecalBoxDraw::draw(std::span<const DecalBoxInstance> batch, DecalBoxPass pass) {
    if (!storage_ || !storage_->in_frame || batch.empty())
        return;
    const auto count = static_cast<GLsizei>(std::min<std::size_t>(batch.size(), kDecalBatchSize));
    glBindBuffer(GL_UNIFORM_BUFFER, storage_->instance_block);
    glBufferSubData(GL_UNIFORM_BUFFER,
                    0,
                    static_cast<GLsizeiptr>(sizeof(DecalBoxInstance)) * count,
                    batch.data());

    switch (pass) {
        case DecalBoxPass::Colour:
            // Attachment 1: oct normal xy blended by coverage; attachment 2: albedo rgb blended.
            // Alpha of both stays untouched (material id, roughness).
            glColorMaski(1, GL_TRUE, GL_TRUE, GL_FALSE, GL_FALSE);
            glColorMaski(2, GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);
            for (const GLuint target : {1u, 2u}) {
                glBlendFuncSeparatei(target, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ZERO);
                glBlendEquationSeparatei(target, GL_FUNC_ADD, GL_FUNC_ADD);
            }
            break;
        case DecalBoxPass::RoughnessPlus:
        case DecalBoxPass::RoughnessMinus:
            // Only attachment 2 alpha (roughness) changes, by +/- coverage times the delta.
            glColorMaski(1, GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
            glColorMaski(2, GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
            glBlendFuncSeparatei(2, GL_ONE, GL_ONE, GL_ONE, GL_ONE);
            glBlendEquationSeparatei(
                2,
                GL_FUNC_ADD,
                pass == DecalBoxPass::RoughnessPlus ? GL_FUNC_ADD : GL_FUNC_REVERSE_SUBTRACT);
            break;
    }
    AttributedGl::Submit(glDrawArraysInstanced, GLenum{GL_TRIANGLES}, 0, kBoxVertices, count);
}

void DecalBoxDraw::end() {
    if (!storage_ || !storage_->in_frame)
        return;
    for (const GLuint target : {1u, 2u}) {
        glColorMaski(target, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glBlendEquationSeparatei(target, GL_FUNC_ADD, GL_FUNC_ADD);
    }
    glDisable(GL_BLEND);
    glDepthMask(GL_TRUE);
    glEnable(GL_DEPTH_TEST);
    glBindBuffer(GL_UNIFORM_BUFFER, 0);
    glBindVertexArray(static_cast<GLuint>(storage_->previous_vao));
    glDrawBuffers(static_cast<GLsizei>(kRestoreBuffers.size()), kRestoreBuffers.data());
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    storage_->in_frame = false;
}

std::uint32_t DecalBoxDraw::submit(const DecalBoxes& command) {
    const auto program = Gl::program_name(command.program);
    if (!program || command.instances.empty() ||
        !begin(command.gbuffer, command.extent.width, command.extent.height))
        return 0;
    AttributedGl::UseProgram(glUseProgram, program);
    constexpr std::array samplers{"u_gPosition",
                                  "u_gDepth",
                                  "u_normalCopy",
                                  "u_authoredSurface",
                                  "u_decalAtlas",
                                  "u_receiverLut"};
    for (std::size_t unit = 0; unit < samplers.size(); ++unit)
        set_uniform(command.program, samplers[unit], static_cast<int>(unit));
    command.write(command.program);
    const auto draws = for_each_decal_draw(command.instances, [&](auto batch, DecalBoxPass pass) {
        set_uniform(command.program, "u_decalPass", static_cast<int>(pass));
        draw(batch, pass);
        return true;
    });
    end();
    return draws;
}

} // namespace Luminumbra::Rendering::Rhi
