#pragma once

#include "../performance/shieldrt_gl_harness.h"
#include "../support/UniqueTempPath.h"
#include "rendering/Shader.h"
#include "rhi_migration_capture.h"

#include <fstream>
#include <memory>

namespace Luminumbra::TestSupport {

// Asymmetric rows and two materials make vertical flips, channel swaps and
// incorrect row strides visible in both raw readback and serialized artifacts.
struct DiagnosticScene {
    MigrationCapture capture{luminumbra_shieldrt::GlString(GL_RENDERER),
                             luminumbra_shieldrt::GlString(GL_VERSION)};
    ScopedTempFile vertex{"readback-", ".vert"}, fragment{"readback-", ".frag"};
    std::unique_ptr<Rendering::Shader> shader;
    GLuint vao = 0;
    unsigned draws = 0;

    DiagnosticScene() {
        std::ofstream(vertex.Path()) << R"(#version 450 core
void main() {
    vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.5, 1.0);
})";
        std::ofstream(fragment.Path()) << R"(#version 450 core
layout(location=0) out vec4 color;
layout(location=1) out vec4 normal;
layout(location=2) out vec4 albedo;
#ifdef LUMIN_DIAG_IDS
uniform uvec4 u_diagnosticIds;
layout(location=6) out uvec4 identity;
#endif
void main() {
    vec2 p = floor(gl_FragCoord.xy);
    color = vec4(1.0, p.y / 16.0, p.x / 32.0, 1.0);
    normal = vec4(p.x * 10.0, p.y * 17.0, 119.0, p.x < 3.0 ? 200.0 : 6.0) / 255.0;
    albedo = color.bgra;
    gl_FragDepth = 0.25 + p.y / 32.0;
#ifdef LUMIN_DIAG_IDS
    identity = u_diagnosticIds;
#endif
})";
        shader = std::make_unique<Rendering::Shader>(vertex.Path().string().c_str(),
                                                     fragment.Path().string().c_str());
        glCreateVertexArrays(1, &vao);
        glDisable(GL_DITHER);
        glDisable(GL_BLEND);
        glDisable(GL_CULL_FACE);
        glDisable(GL_SCISSOR_TEST);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_ALWAYS);
        glDepthMask(GL_TRUE);
    }
    ~DiagnosticScene() {
        glUseProgram(0);
        glDeleteVertexArrays(1, &vao);
    }
    void draw(GLuint target, unsigned width, unsigned height, const Rendering::Shader& program) {
        glBindFramebuffer(GL_FRAMEBUFFER, target);
        glViewport(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
        glBindVertexArray(vao);
        program.use();
        glDrawArrays(GL_TRIANGLES, 0, 3);
        ++draws;
    }
    static GLint state(GLenum key) {
        GLint result = 0;
        glGetIntegerv(key, &result);
        return result;
    }
    void artifact(const std::string& name, const std::filesystem::path& path) {
        std::ifstream input(path, std::ios::binary);
        ASSERT_TRUE(input);
        const std::string data{std::istreambuf_iterator<char>(input), {}};
        capture.plane(name,
                      static_cast<unsigned>(data.size()),
                      1,
                      "bytes",
                      data.size(),
                      std::as_bytes(std::span(data)));
    }
};
} // namespace Luminumbra::TestSupport
