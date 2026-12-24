#include "../LoadingDraw.h"
#include "../../AttributedGl.h"
#include "../../Camera.h"
#include "../../Shader.h"
#include "../GraphicsDevice.h"
#include "../PassResources.h"
#include "LegacyLabels.h"
#include "LegacyResources.h"
#include "core/Log.h"

#include <array>
#include <cstddef>
#include <glad/glad.h>
#include <limits>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering::Rhi {
namespace {

constexpr float s = CHUNK_SIZE_X * 0.5f;
static_assert(sizeof(Mat4) == 4 * sizeof(Vec4));
const auto vertices = std::to_array<Vec3>({{-s, -s, -s},
                                           {s, -s, -s},
                                           {s, s, -s},
                                           {-s, s, -s},
                                           {-s, -s, s},
                                           {s, -s, s},
                                           {s, s, s},
                                           {-s, s, s}});
constexpr auto indices =
    std::to_array<GLuint>({0, 1, 1, 2, 2, 3, 3, 0, 4, 5, 5, 6, 6, 7, 7, 4, 0, 4, 1, 5, 2, 6, 3, 7});

bool store(GLuint buffer, std::span<const std::byte> data, GLenum usage) {
    const auto bytes = static_cast<GLsizeiptr>(data.size());
    glNamedBufferData(buffer, bytes, data.data(), usage);
    GLint64 allocated = 0;
    glGetNamedBufferParameteri64v(buffer, GL_BUFFER_SIZE, &allocated);
    return allocated == bytes;
}

// Only the first color output participates. Other draw buffers can have
// independent blend enables and factors, even when the host binds a window.
struct LoadingState {
    GLint vao = 0, program = 0;
    GLint src = 0, dst = 0, src_alpha = 0, dst_alpha = 0;
    GLfloat width = 0;
    bool depth = glIsEnabled(GL_DEPTH_TEST) == GL_TRUE;
    bool blend = glIsEnabledi(GL_BLEND, 0) == GL_TRUE;

    LoadingState() {
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        glGetFloatv(GL_LINE_WIDTH, &width);
        glGetIntegeri_v(GL_BLEND_SRC_RGB, 0, &src);
        glGetIntegeri_v(GL_BLEND_DST_RGB, 0, &dst);
        glGetIntegeri_v(GL_BLEND_SRC_ALPHA, 0, &src_alpha);
        glGetIntegeri_v(GL_BLEND_DST_ALPHA, 0, &dst_alpha);
        glEnable(GL_DEPTH_TEST);
        glEnablei(GL_BLEND, 0);
        glBlendFunci(0, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glLineWidth(1.5f);
    }
    ~LoadingState() {
        glBindVertexArray(static_cast<GLuint>(vao));
        AttributedGl::UseProgram(glUseProgram, static_cast<GLuint>(program));
        glLineWidth(width);
        glBlendFuncSeparatei(0,
                             static_cast<GLenum>(src),
                             static_cast<GLenum>(dst),
                             static_cast<GLenum>(src_alpha),
                             static_cast<GLenum>(dst_alpha));
        if (!blend)
            glDisablei(GL_BLEND, 0);
        if (!depth)
            glDisable(GL_DEPTH_TEST);
    }
    LoadingState(const LoadingState&) = delete;
    LoadingState& operator=(const LoadingState&) = delete;
};

} // namespace

struct LoadingDraw::Storage {
    std::unique_ptr<Shader> shader;
    GLuint vao = 0, vertex = 0, element = 0, instance = 0;
    GLsizei count = 0;
    // Without OpenGL each draw brings its own buffers, and only the instances are kept.
    bool other_device = false;
    std::vector<LoadingInstance> kept;
    bool refused = false;

    ~Storage() {
        if (vao)
            glDeleteVertexArrays(1, &vao);
        if (vertex || element || instance) {
            const std::array buffers{vertex, element, instance};
            glDeleteBuffers(static_cast<GLsizei>(buffers.size()), buffers.data());
        }
    }
};

LoadingDraw::LoadingDraw() = default;
LoadingDraw::~LoadingDraw() = default;

bool LoadingDraw::startup(const std::filesystem::path& root_path) {
    auto next = std::make_unique<Storage>();
    next->shader = std::make_unique<Shader>(
        (root_path / "res/shaders/loading_hologram.vert").string().c_str(),
        (root_path / "res/shaders/loading_hologram.frag").string().c_str());
    if (without_opengl()) {
        if (!next->shader->IsValid())
            return false;
        next->other_device = true;
        storage_ = std::move(next);
        return true;
    }
    if (!Gl::program_name(next->shader->handle()))
        return false;

    glCreateVertexArrays(1, &next->vao);
    glCreateBuffers(1, &next->vertex);
    glCreateBuffers(1, &next->element);
    glCreateBuffers(1, &next->instance);
    if (!next->vao || !next->vertex || !next->element || !next->instance ||
        !store(next->vertex, std::as_bytes(std::span(vertices)), GL_STATIC_DRAW) ||
        !store(next->element, std::as_bytes(std::span(indices)), GL_STATIC_DRAW))
        return false;
    Gl::label_gl_object(GL_VERTEX_ARRAY, next->vao, "world_loading_visualizer.cube_vao");
    Gl::label_gl_object(GL_BUFFER, next->vertex, "world_loading_visualizer.cube_vbo");
    Gl::label_gl_object(GL_BUFFER, next->element, "world_loading_visualizer.cube_ebo");
    Gl::label_gl_object(GL_BUFFER, next->instance, "world_loading_visualizer.instance_vbo");

    glVertexArrayElementBuffer(next->vao, next->element);
    glVertexArrayVertexBuffer(next->vao, 0, next->vertex, 0, sizeof(Vec3));
    glVertexArrayVertexBuffer(next->vao, 1, next->instance, 0, sizeof(LoadingInstance));
    const auto attribute = [&](GLuint location, GLuint binding, GLint lanes, GLuint offset) {
        glEnableVertexArrayAttrib(next->vao, location);
        glVertexArrayAttribFormat(next->vao, location, lanes, GL_FLOAT, GL_FALSE, offset);
        glVertexArrayAttribBinding(next->vao, location, binding);
    };
    attribute(0, 0, 3, 0);
    for (GLuint i = 0; i < 4; ++i)
        attribute(1 + i,
                  1,
                  4,
                  static_cast<GLuint>(offsetof(LoadingInstance, transform) + i * sizeof(Vec4)));
    attribute(5, 1, 4, offsetof(LoadingInstance, color));
    glVertexArrayBindingDivisor(next->vao, 1, 1);
    storage_ = std::move(next);
    return true;
}

void LoadingDraw::shutdown() {
    storage_.reset();
}

bool LoadingDraw::upload(std::span<const LoadingInstance> instances) {
    if (!storage_)
        return false;
    if (storage_->other_device) {
        storage_->kept.assign(instances.begin(), instances.end());
        return true;
    }
    storage_->count = 0;
    if (instances.empty())
        return true;
    if (instances.size() > std::numeric_limits<GLsizei>::max() ||
        instances.size() > std::numeric_limits<GLsizeiptr>::max() / sizeof(LoadingInstance) ||
        !store(storage_->instance, std::as_bytes(instances), GL_DYNAMIC_DRAW))
        return false;
    storage_->count = static_cast<GLsizei>(instances.size());
    return true;
}

void LoadingDraw::draw(const Camera& camera, float time) const {
    if (!storage_)
        return;
    const auto& shader = *storage_->shader;
    const auto set_parameters = [&] {
        shader.setMat4("projection", camera.GetProjectionMatrix(1280, 720));
        shader.setMat4("view", camera.GetViewMatrix());
        shader.setFloat("u_time", time);
        shader.setVec3("u_viewPos", camera.Position);
    };
    if (storage_->other_device) {
        if (storage_->kept.empty())
            return;
        set_parameters();
        const LineDraw lines{shader.handle(), vertices, indices, storage_->kept};
        if (!current_device().graphics().draw_lines(lines) &&
            !std::exchange(storage_->refused, true))
            LUMINUMBRA_CORE_ERROR("The loading screen could not be drawn");
        return;
    }
    if (!storage_->count || !Gl::program_name(shader.handle()))
        return;
    LoadingState state;
    shader.use();
    set_parameters();
    glBindVertexArray(storage_->vao);
    AttributedGl::Submit(glDrawElementsInstanced,
                         GLenum{GL_LINES},
                         static_cast<GLsizei>(indices.size()),
                         GLenum{GL_UNSIGNED_INT},
                         nullptr,
                         storage_->count);
}

} // namespace Luminumbra::Rendering::Rhi
