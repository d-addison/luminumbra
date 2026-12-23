#include "../performance/shieldrt_gl_harness.h"
#include "core/PresentationClock.h"
#include "rendering/WorldLoadingVisualizer.h"
#include "rhi_migration_capture.h"

#include <array>
#include <imgui.h>
#include <imgui_internal.h>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Client;
using TestSupport::MigrationCapture;

constexpr unsigned width = 256, height = 144;
using Color = std::array<u8, 4>;

GLint state(GLenum key) {
    GLint value = 0;
    glGetIntegerv(key, &value);
    return value;
}

float line_width() {
    GLfloat value = 0;
    glGetFloatv(GL_LINE_WIDTH, &value);
    return value;
}

bool overlay_active() {
    const auto* window = ImGui::FindWindowByName("Loading");
    return window && window->LastFrameActive == ImGui::GetFrameCount();
}

struct LoadingFrame {
    PresentationClock saved_clock = presentation_clock();
    ImGuiContext* previous = ImGui::GetCurrentContext();
    ImGuiContext* context = ImGui::CreateContext();

    LoadingFrame() {
        presentation_clock().set_capture_tick(0, 60);
        ImGui::SetCurrentContext(context);
        auto& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.DisplaySize = ImVec2(width, height);
        unsigned char* pixels = nullptr;
        int w = 0, h = 0;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
    }
    ~LoadingFrame() {
        ImGui::DestroyContext(context);
        ImGui::SetCurrentContext(previous);
        presentation_clock() = saved_clock;
    }
};

// Observe the actual stream at submission, before the adapter restores the host bindings.
struct LoadingProbe {
    static inline PFNGLDRAWELEMENTSINSTANCEDPROC submit;
    static inline PFNGLNAMEDBUFFERDATAPROC store;
    static inline PFNGLDELETEBUFFERSPROC release;
    static inline PFNGLDELETEVERTEXARRAYSPROC release_arrays;
    static inline unsigned draws, uploads, deleted, arrays_deleted;
    static inline bool refuse_upload;
    static inline GLuint vao, program, vertices, elements, instances;
    static inline std::array<ChunkInstanceData, 2> records{};

    static void APIENTRY upload(GLuint buffer, GLsizeiptr size, const void* data, GLenum usage) {
        if (usage == GL_DYNAMIC_DRAW) {
            if (std::exchange(refuse_upload, false))
                return;
            ++uploads;
        }
        store(buffer, size, data, usage);
    }
    static void APIENTRY retire(GLsizei count, const GLuint* buffers) {
        deleted += static_cast<unsigned>(count);
        release(count, buffers);
    }
    static void APIENTRY retire_arrays(GLsizei count, const GLuint* arrays) {
        arrays_deleted += static_cast<unsigned>(count);
        release_arrays(count, arrays);
    }
    static void APIENTRY
    draw(GLenum mode, GLsizei count, GLenum type, const void* offset, GLsizei instance_count) {
        ++draws;
        EXPECT_FALSE(overlay_active());
        EXPECT_EQ(mode, GL_LINES);
        EXPECT_EQ(count, 24);
        EXPECT_EQ(type, GL_UNSIGNED_INT);
        EXPECT_EQ(offset, nullptr);
        ASSERT_EQ(instance_count, 2);
        EXPECT_TRUE(glIsEnabled(GL_DEPTH_TEST));
        EXPECT_EQ(state(GL_DEPTH_FUNC), GL_GREATER);
        EXPECT_TRUE(glIsEnabledi(GL_BLEND, 0));
        EXPECT_EQ(state(GL_BLEND_SRC_RGB), GL_SRC_ALPHA);
        EXPECT_EQ(state(GL_BLEND_DST_RGB), GL_ONE_MINUS_SRC_ALPHA);
        EXPECT_EQ(line_width(), 1.5f);
        vao = static_cast<GLuint>(state(GL_VERTEX_ARRAY_BINDING));
        program = static_cast<GLuint>(state(GL_CURRENT_PROGRAM));
        elements = static_cast<GLuint>(state(GL_ELEMENT_ARRAY_BUFFER_BINDING));
        ASSERT_NE(elements, 0u);
        constexpr auto edges = std::to_array<GLuint>(
            {0, 1, 1, 2, 2, 3, 3, 0, 4, 5, 5, 6, 6, 7, 7, 4, 0, 4, 1, 5, 2, 6, 3, 7});
        std::array<GLuint, 24> indices{};
        glGetNamedBufferSubData(elements, 0, sizeof(indices), indices.data());
        EXPECT_EQ(indices, edges);
        EXPECT_EQ(glGetAttribLocation(program, "aInstanceColor"), 5);
        const auto buffer = [](GLuint index) {
            GLint name = 0;
            glGetVertexAttribiv(index, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &name);
            return static_cast<GLuint>(name);
        };
        vertices = buffer(0);
        instances = buffer(1);
        ASSERT_NE(instances, 0u);
        for (GLuint i = 1; i <= 5; ++i) {
            GLint divisor = 0, enabled = 0;
            glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &enabled);
            EXPECT_EQ(enabled, GL_TRUE) << i;
            glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_DIVISOR, &divisor);
            EXPECT_EQ(divisor, 1) << i;
            EXPECT_EQ(buffer(i), instances);
        }
        glGetNamedBufferSubData(instances, 0, sizeof(records), records.data());
        submit(mode, count, type, offset, instance_count);
    }
    LoadingProbe() {
        draws = uploads = deleted = arrays_deleted = 0;
        submit = std::exchange(glDrawElementsInstanced, draw);
        store = std::exchange(glNamedBufferData, upload);
        release = std::exchange(glDeleteBuffers, retire);
        release_arrays = std::exchange(glDeleteVertexArrays, retire_arrays);
    }
    ~LoadingProbe() {
        glDrawElementsInstanced = submit;
        glNamedBufferData = store;
        glDeleteBuffers = release;
        glDeleteVertexArrays = release_arrays;
    }
};

struct Pixels {
    std::vector<Color> color = std::vector<Color>(width * height);
    std::vector<float> depth = std::vector<float>(width * height);
    bool operator==(const Pixels&) const = default;
};

void CheckLoadingGlStateRestored(bool enabled, GLuint program, GLuint vao, GLuint buffer) {
    EXPECT_EQ(line_width(), 2.0f);
    EXPECT_EQ(glIsEnabled(GL_DEPTH_TEST) == GL_TRUE, enabled);
    EXPECT_EQ(state(GL_DEPTH_FUNC), GL_GREATER);
    EXPECT_EQ(glIsEnabledi(GL_BLEND, 0) == GL_TRUE, enabled);
    EXPECT_TRUE(glIsEnabledi(GL_BLEND, 1));
    EXPECT_EQ(state(GL_BLEND_SRC_RGB), GL_ONE);
    EXPECT_EQ(state(GL_BLEND_DST_RGB), GL_ZERO);
    EXPECT_EQ(state(GL_BLEND_SRC_ALPHA), GL_ZERO);
    EXPECT_EQ(state(GL_BLEND_DST_ALPHA), GL_ONE);
    EXPECT_EQ(static_cast<GLuint>(state(GL_CURRENT_PROGRAM)), program);
    EXPECT_EQ(static_cast<GLuint>(state(GL_VERTEX_ARRAY_BINDING)), vao);
    EXPECT_EQ(static_cast<GLuint>(state(GL_ARRAY_BUFFER_BINDING)), buffer);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RhiMigration, LoadingDirtyInstances) {
    luminumbra_shieldrt::HiddenGlContext context("loading");
    ASSERT_TRUE(context.ready()) << context.error();
    MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                             luminumbra_shieldrt::GlString(GL_VERSION));
    LoadingFrame frame;
    GLuint fbo = 0, color = 0, depth = 0, vao = 0, buffer = 0;
    glCreateFramebuffers(1, &fbo);
    glCreateTextures(GL_TEXTURE_2D, 1, &color);
    glTextureStorage2D(color, 1, GL_RGBA8, width, height);
    glNamedFramebufferTexture(fbo, GL_COLOR_ATTACHMENT0, color, 0);
    glCreateTextures(GL_TEXTURE_2D, 1, &depth);
    glTextureStorage2D(depth, 1, GL_DEPTH_COMPONENT32F, width, height);
    glNamedFramebufferTexture(fbo, GL_DEPTH_ATTACHMENT, depth, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    glViewport(0, 0, width, height);
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glClearDepth(0);
    glDepthFunc(GL_GREATER);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_DITHER);
    glLineWidth(2.0f);
    glBlendFuncSeparatei(0, GL_ONE, GL_ZERO, GL_ZERO, GL_ONE);
    glEnablei(GL_BLEND, 1);
    glCreateVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glCreateBuffers(1, &buffer);
    glBindBuffer(GL_ARRAY_BUFFER, buffer);
    std::string error;
    const auto program = luminumbra_shieldrt::CompileComputeProgram(
        "#version 450 core\nlayout(local_size_x=1) in; void main(){}", error);
    ASSERT_NE(program, 0u) << error;
    glUseProgram(program);

    bool enabled = false;
    const auto check_exit = [&] {
        CheckLoadingGlStateRestored(enabled, program, vao, buffer);
    };
    WorldLoadingVisualizer visualizer;
    visualizer.Startup(LUMINUMBRA_SOURCE_ROOT, width, height);
    check_exit();
    LoadingProbe probe;
    const auto render = [&](const std::string& label, int dispatched, unsigned total) {
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        ImGui::NewFrame();
        visualizer.UpdateAndRender(0, "Loading", dispatched ? .5f : 0.f, dispatched, total);
        EXPECT_TRUE(overlay_active());
        ImGui::EndFrame();
        check_exit();
        Pixels pixels;
        glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.color.data());
        glReadPixels(0, 0, width, height, GL_DEPTH_COMPONENT, GL_FLOAT, pixels.depth.data());
        capture.plane(label + "_color",
                      width,
                      height,
                      "RGBA8",
                      width * sizeof(Color),
                      std::as_bytes(std::span(pixels.color)));
        capture.plane(label + "_depth",
                      width,
                      height,
                      "D32F",
                      width * sizeof(float),
                      std::as_bytes(std::span(pixels.depth)));
        return pixels;
    };

    visualizer.BeginVisualization({{-3, 0, 0}, {2, 0, 0}});
    LoadingProbe::refuse_upload = true;
    EXPECT_EQ(render("refused", 0, 2), Pixels{});
    EXPECT_EQ(LoadingProbe::draws, 0u);
    EXPECT_FALSE(LoadingProbe::refuse_upload);

    const auto dim = render("dim", 0, 2);
    ASSERT_EQ(LoadingProbe::draws, 1u);
    EXPECT_EQ(LoadingProbe::uploads, 1u);
    EXPECT_EQ(LoadingProbe::records.front().transform[3], Vec4(-40, 8, 8, 1));
    EXPECT_EQ(LoadingProbe::records.back().transform[3], Vec4(40, 8, 8, 1));
    EXPECT_EQ(LoadingProbe::records.back().color, Vec4(.1f, .1f, .1f, 0));
    capture.plane("dim_instances",
                  2,
                  1,
                  "mat4_vec4",
                  sizeof(LoadingProbe::records),
                  std::as_bytes(std::span(LoadingProbe::records)));
    EXPECT_EQ(render("unchanged", 0, 2), dim);
    EXPECT_EQ(LoadingProbe::uploads, 1u);

    visualizer.UpdateChunkState({2, 0, 0}, ChunkLoadVisualState::DISPATCHED);
    const auto lit = render("dispatched", 1, 2);
    EXPECT_EQ(LoadingProbe::uploads, 2u);
    EXPECT_EQ(LoadingProbe::records.front().color, Vec4(.1f, .1f, .1f, 0));
    EXPECT_EQ(LoadingProbe::records.back().color, Vec4(.2f, .8f, 1, 1));
    capture.plane("lit_instances",
                  2,
                  1,
                  "mat4_vec4",
                  sizeof(LoadingProbe::records),
                  std::as_bytes(std::span(LoadingProbe::records)));
    EXPECT_EQ(lit.depth, dim.depth);
    unsigned left = 0, right = 0;
    for (std::size_t i = 0; i < lit.depth.size(); ++i) {
        if (lit.depth[i] == 0)
            continue;
        // At tick zero both cubes span z = 0..16 in front of the camera at z = 250.
        EXPECT_GT(lit.depth[i], .0003f);
        EXPECT_LT(lit.depth[i], .0004f);
        const auto& rgba = lit.color[i];
        if (i % width < width / 2) {
            EXPECT_EQ(rgba, dim.color[i]);
            EXPECT_EQ(rgba[0], rgba[1]);
            EXPECT_EQ(rgba[1], rgba[2]);
            // A single dim edge over transparent black has alpha 0.3 * 0.3.
            if (rgba[3] == 23 && rgba[0] > 0)
                ++left;
        } else {
            EXPECT_EQ(rgba[3], 255);
            if (rgba[2] > rgba[0] && rgba[1] > rgba[0])
                ++right;
        }
    }
    EXPECT_GT(left, 0u);
    EXPECT_GT(right, 0u);
    glEnable(GL_DEPTH_TEST);
    glEnablei(GL_BLEND, 0);
    enabled = true;
    visualizer.UpdateChunkState({2, 0, 0}, ChunkLoadVisualState::DISPATCHED);
    EXPECT_EQ(render("repeated", 1, 2), lit);
    visualizer.BeginVisualization({});
    const auto empty = render("empty", 0, 0);
    EXPECT_EQ(empty, Pixels{});
    EXPECT_EQ(LoadingProbe::draws, 4u);
    EXPECT_EQ(LoadingProbe::uploads, 2u);
    visualizer.Shutdown();
    EXPECT_FALSE(glIsVertexArray(LoadingProbe::vao));
    EXPECT_FALSE(glIsProgram(LoadingProbe::program));
    for (auto name : {LoadingProbe::vertices, LoadingProbe::elements, LoadingProbe::instances})
        EXPECT_FALSE(glIsBuffer(name));
    visualizer.Shutdown();
    EXPECT_EQ(LoadingProbe::deleted, 3u);
    EXPECT_EQ(LoadingProbe::arrays_deleted, 1u);
    check_exit();
    glUseProgram(0);
    glDeleteProgram(program);
    glDeleteVertexArrays(1, &vao);
    glDeleteBuffers(1, &buffer);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &color);
    glDeleteTextures(1, &depth);
    capture.finish(LoadingProbe::draws, 0, "restored host state", glGetError());
}
} // namespace
