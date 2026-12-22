#include "compute_readback.h"
#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/HizPyramidReference.h"
#include "luminumbra_client/rendering/passes/HizPyramidPass.h"
#include "luminumbra_common/world/Chunk.h"
#include "rendering/Shader.h"
#include "rendering/passes/InstanceCullPass.h"
#include "rendering/rhi/TerrainPool.h"
#include "rendering/rhi/gl/Compute.h"
#include "rendering/rhi/gl/FarVolumeGlBackend.h"
#include "rendering/rhi/gl/Resources.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glad/glad.h>
#include <glm/ext/matrix_float4x4.hpp>
#include <glm/ext/vector_float4.hpp>
#include <glm/trigonometric.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#ifndef LUMINUMBRA_SOURCE_ROOT
#define LUMINUMBRA_SOURCE_ROOT "."
#endif

namespace {

namespace Hiz = Luminumbra::Rendering::Hiz;
using Luminumbra::Rendering::HizPyramidPass;
using Luminumbra::Rendering::RenderResourceRegistry;
namespace Rhi = Luminumbra::Rendering::Rhi;

HizPyramidPass::Input
Input(RenderResourceRegistry& registry, GLuint texture, std::uint32_t width, std::uint32_t height) {
    return {
        Rhi::Gl::Resources::import_texture(registry, "depth", texture), width, height, &registry};
}

// Deterministic depth image in reversed-Z: exact sky (0.0) and exact near (1.0)
// texels mixed with arbitrary values, so every reduction ordering is exercised.
std::vector<float> MakeDepth(std::uint32_t width, std::uint32_t height, std::uint32_t seed) {
    std::vector<float> depth(static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
    std::uint32_t state = seed * 2654435761u + 12345u;
    for (float& value : depth) {
        state = state * 1664525u + 1013904223u;
        const std::uint32_t pick = (state >> 24) % 16u;
        if (pick == 0) {
            value = 0.0f;
        } else if (pick == 1) {
            value = 1.0f;
        } else {
            value = static_cast<float>((state >> 8) & 0xFFFFu) / 65535.0f;
        }
    }
    return depth;
}

// --- CPU reference ----------------------------------------------------------

TEST(HizPyramidReference, EngineDepthConventionIsReversedZSoFarthestIsMinimum) {
    const float near_plane = 0.1f;
    const float far_plane = 1000.0f;
    const glm::mat4 projection = Luminumbra::Rendering::ReversedZPerspective(
        glm::radians(60.0f), 1.5f, near_plane, far_plane);
    auto stored_depth = [&](float distance) {
        const glm::vec4 clip = projection * glm::vec4(0.0f, 0.0f, -distance, 1.0f);
        return clip.z / clip.w;
    };
    EXPECT_NEAR(stored_depth(near_plane), 1.0f, 1e-5f);
    EXPECT_NEAR(stored_depth(far_plane), 0.0f, 1e-5f);
    // Strictly monotonic: a farther surface stores a smaller value.
    EXPECT_GT(stored_depth(1.0f), stored_depth(10.0f));
    EXPECT_GT(stored_depth(10.0f), stored_depth(100.0f));
    // The reduction therefore keeps the smaller (farther) value.
    EXPECT_EQ(Hiz::ReduceFarthest(0.75f, 0.25f), 0.25f);
    EXPECT_EQ(Hiz::ReduceFarthest(0.25f, 0.75f), 0.25f);
    EXPECT_EQ(Hiz::ReduceFarthest(1.0f, 0.0f), 0.0f);
}

TEST(HizPyramidReference, LevelCountAndExtentsFollowTheMipZeroSizingRule) {
    EXPECT_EQ(Hiz::LevelCount(0, 0), 0u);
    EXPECT_EQ(Hiz::LevelCount(0, 8), 0u);
    EXPECT_EQ(Hiz::LevelCount(1, 1), 1u);
    EXPECT_EQ(Hiz::LevelCount(2, 2), 2u);
    EXPECT_EQ(Hiz::LevelCount(3, 3), 2u);
    EXPECT_EQ(Hiz::LevelCount(4, 4), 3u);
    EXPECT_EQ(Hiz::LevelCount(5, 3), 3u);
    EXPECT_EQ(Hiz::LevelCount(1, 9), 4u);
    EXPECT_EQ(Hiz::LevelCount(1920, 1080), 11u);

    // Level 0 is the depth buffer size itself: no power-of-two rounding.
    EXPECT_TRUE(Hiz::LevelExtent(1920, 1080, 0) == (Hiz::Extent{1920, 1080}));
    EXPECT_TRUE(Hiz::LevelExtent(1920, 1080, 1) == (Hiz::Extent{960, 540}));
    EXPECT_TRUE(Hiz::LevelExtent(1920, 1080, 2) == (Hiz::Extent{480, 270}));
    EXPECT_TRUE(Hiz::LevelExtent(1920, 1080, 3) == (Hiz::Extent{240, 135}));
    EXPECT_TRUE(Hiz::LevelExtent(1920, 1080, 4) == (Hiz::Extent{120, 67}));
    EXPECT_TRUE(Hiz::LevelExtent(1920, 1080, 10) == (Hiz::Extent{1, 1}));
    EXPECT_TRUE(Hiz::LevelExtent(5, 3, 1) == (Hiz::Extent{2, 1}));
    EXPECT_TRUE(Hiz::LevelExtent(5, 3, 2) == (Hiz::Extent{1, 1}));
    EXPECT_TRUE(Hiz::LevelExtent(1, 9, 3) == (Hiz::Extent{1, 1}));
    // The final level of every chain is a single texel.
    for (const auto& size : std::vector<std::pair<std::uint32_t, std::uint32_t>>{
             {1, 1}, {2, 7}, {17, 3}, {640, 360}, {1366, 768}, {2561, 1441}}) {
        EXPECT_TRUE(Hiz::LevelExtent(
                        size.first, size.second, Hiz::LevelCount(size.first, size.second) - 1) ==
                    (Hiz::Extent{1, 1}))
            << size.first << "x" << size.second;
    }
}

TEST(HizPyramidReference, EvenSizeTakesTheFarthestOfEachTwoByTwoBlock) {
    // Reversed-Z: 1.0 is the near plane, 0.0 is sky. Row-major, 4x2.
    const std::vector<float> depth = {0.9f,
                                      0.8f,
                                      0.5f,
                                      0.6f, //
                                      0.7f,
                                      0.6f,
                                      1.0f,
                                      0.0f};
    const Hiz::Pyramid pyramid = Hiz::BuildReference(depth, 4, 2);
    ASSERT_EQ(pyramid.levels.size(), 3u);
    EXPECT_EQ(pyramid.levels[0], depth);
    ASSERT_EQ(pyramid.levels[1].size(), 2u);
    EXPECT_EQ(pyramid.levels[1][0], 0.6f);
    EXPECT_EQ(pyramid.levels[1][1], 0.0f); // Sky in the block makes the whole block far.
    ASSERT_EQ(pyramid.levels[2].size(), 1u);
    EXPECT_EQ(pyramid.levels[2][0], 0.0f);
}

TEST(HizPyramidReference, OddEdgesFoldTheExtraColumnAndRowIntoTheLastTexel) {
    {
        // 3x1: the third column must not be dropped.
        const Hiz::Pyramid pyramid = Hiz::BuildReference({0.5f, 0.6f, 0.1f}, 3, 1);
        ASSERT_EQ(pyramid.levels.size(), 2u);
        ASSERT_EQ(pyramid.levels[1].size(), 1u);
        EXPECT_EQ(pyramid.levels[1][0], 0.1f);
    }
    {
        // 1x3: same along the other axis.
        const Hiz::Pyramid pyramid = Hiz::BuildReference({0.5f, 0.6f, 0.1f}, 1, 3);
        ASSERT_EQ(pyramid.levels.size(), 2u);
        EXPECT_EQ(pyramid.levels[1][0], 0.1f);
    }
    {
        // 5x5 with the single farthest texel in the odd corner.
        std::vector<float> depth(25, 0.9f);
        depth[24] = 0.2f;
        const Hiz::Pyramid pyramid = Hiz::BuildReference(depth, 5, 5);
        ASSERT_EQ(pyramid.levels[1].size(), 4u);
        EXPECT_EQ(pyramid.levels[1][0], 0.9f);
        EXPECT_EQ(pyramid.levels[1][1], 0.9f);
        EXPECT_EQ(pyramid.levels[1][2], 0.9f);
        EXPECT_EQ(pyramid.levels[1][3], 0.2f);
        EXPECT_EQ(pyramid.levels.back()[0], 0.2f);
    }
    {
        // 5x3: the odd last column and the odd last row each contribute.
        std::vector<float> depth(15, 0.8f);
        depth[4] = 0.3f;  // Last column, first row.
        depth[10] = 0.1f; // Last row, first column.
        const Hiz::Pyramid pyramid = Hiz::BuildReference(depth, 5, 3);
        ASSERT_EQ(pyramid.levels[1].size(), 2u);
        EXPECT_EQ(pyramid.levels[1][0], 0.1f);
        EXPECT_EQ(pyramid.levels[1][1], 0.3f);
    }
}

TEST(HizPyramidReference, EveryTexelIsTheFarthestOfItsFootprintAndNoSourceTexelIsDropped) {
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> sizes = {
        {1, 1}, {2, 2}, {3, 3}, {5, 3}, {1, 9}, {7, 2}, {16, 16}, {33, 17}, {100, 75}};
    std::uint32_t seed = 1;
    for (const auto& size : sizes) {
        const auto depth = MakeDepth(size.first, size.second, seed++);
        const Hiz::Pyramid pyramid = Hiz::BuildReference(depth, size.first, size.second);
        ASSERT_EQ(pyramid.levels.size(), Hiz::LevelCount(size.first, size.second));
        float global_farthest = depth[0];
        for (const float value : depth) {
            global_farthest = Hiz::ReduceFarthest(global_farthest, value);
        }
        EXPECT_EQ(pyramid.levels.back().size(), 1u);
        EXPECT_EQ(pyramid.levels.back()[0], global_farthest) << size.first << "x" << size.second;
        // Every level-0 texel maps to a texel at every level whose value is no nearer
        // than it: the pyramid is conservative for any pixel it covers.
        for (std::uint32_t level = 1; level < pyramid.levels.size(); ++level) {
            const Hiz::Extent extent = pyramid.extents[level];
            ASSERT_TRUE(extent == Hiz::LevelExtent(size.first, size.second, level));
            for (std::uint32_t y = 0; y < size.second; ++y) {
                for (std::uint32_t x = 0; x < size.first; ++x) {
                    const std::uint32_t tx = std::min(x >> level, extent.width - 1);
                    const std::uint32_t ty = std::min(y >> level, extent.height - 1);
                    EXPECT_LE(pyramid.levels[level][Hiz::TexelIndex(tx, ty, extent.width)],
                              depth[Hiz::TexelIndex(x, y, size.first)])
                        << size.first << "x" << size.second << " level " << level << " pixel " << x
                        << "," << y;
                }
            }
        }
    }
}

TEST(HizPyramidReference, RejectsEmptyAndMismatchedInput) {
    EXPECT_TRUE(Hiz::BuildReference({}, 0, 0).levels.empty());
    EXPECT_TRUE(Hiz::BuildReference({1.0f}, 2, 2).levels.empty());
    EXPECT_TRUE(Hiz::BuildReference({1.0f, 1.0f}, 0, 2).levels.empty());
}

// --- GL pass ----------------------------------------------------------------

class HizGlContext {
public:
    HizGlContext() {
        if (!glfwInit()) {
            m_error = "glfwInit failed";
            return;
        }
        m_glfw_initialized = true;
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        m_window = glfwCreateWindow(64, 64, "hiz_pyramid_test", nullptr, nullptr);
        if (m_window == nullptr) {
            m_error = "glfwCreateWindow failed (no GL 4.5 context)";
            return;
        }
        glfwMakeContextCurrent(m_window);
        if (!gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress))) {
            m_error = "gladLoadGLLoader failed";
            return;
        }
        glEnable(GL_DEBUG_OUTPUT);
        glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS);
        glDebugMessageCallback(
            [](GLenum, GLenum type, GLuint, GLenum, GLsizei, const GLchar* message, const void*) {
                if (type == GL_DEBUG_TYPE_ERROR) {
                    ADD_FAILURE() << "GL debug error: " << message;
                }
            },
            nullptr);
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        glDepthFunc(GL_GREATER);
        glClearDepth(0.0);
        m_ready = true;
    }
    ~HizGlContext() {
        if (m_window != nullptr) {
            glfwDestroyWindow(m_window);
        }
        if (m_glfw_initialized) {
            glfwTerminate();
        }
    }
    HizGlContext(const HizGlContext&) = delete;
    HizGlContext& operator=(const HizGlContext&) = delete;
    bool ready() const {
        return m_ready;
    }
    const std::string& error() const {
        return m_error;
    }

private:
    GLFWwindow* m_window = nullptr;
    bool m_glfw_initialized = false;
    bool m_ready = false;
    std::string m_error;
};

// Counts the GL entry points through which the pass could create objects, bind
// state or issue work. Restores the real entry points on destruction.
class GlCallCounter {
public:
    GlCallCounter() {
        current() = this;
        m_create_program = glad_glCreateProgram;
        m_create_textures = glad_glCreateTextures;
        m_texture_storage = glad_glTextureStorage2D;
        m_gen_textures = glad_glGenTextures;
        m_use_program = glad_glUseProgram;
        m_bind_texture_unit = glad_glBindTextureUnit;
        m_bind_image_texture = glad_glBindImageTexture;
        m_dispatch_compute = glad_glDispatchCompute;
        glad_glCreateProgram = CreateProgram;
        glad_glCreateTextures = CreateTextures;
        glad_glGenTextures = GenTextures;
        glad_glUseProgram = UseProgram;
        glad_glBindTextureUnit = BindTextureUnit;
        glad_glBindImageTexture = BindImageTexture;
        glad_glDispatchCompute = DispatchCompute;
    }
    ~GlCallCounter() {
        glad_glCreateProgram = m_create_program;
        glad_glCreateTextures = m_create_textures;
        glad_glTextureStorage2D = m_texture_storage;
        glad_glGenTextures = m_gen_textures;
        glad_glUseProgram = m_use_program;
        glad_glBindTextureUnit = m_bind_texture_unit;
        glad_glBindImageTexture = m_bind_image_texture;
        glad_glDispatchCompute = m_dispatch_compute;
        current() = nullptr;
    }
    GlCallCounter(const GlCallCounter&) = delete;
    GlCallCounter& operator=(const GlCallCounter&) = delete;

    int total() const {
        return count_create_program + count_create_textures + count_gen_textures +
               count_use_program + count_bind_texture_unit + count_bind_image_texture +
               count_dispatch_compute;
    }
    int create_program() const {
        return count_create_program;
    }
    int create_textures() const {
        return count_create_textures;
    }
    int gen_textures() const {
        return count_gen_textures;
    }
    int use_program() const {
        return count_use_program;
    }
    int bind_texture_unit() const {
        return count_bind_texture_unit;
    }
    int bind_image_texture() const {
        return count_bind_image_texture;
    }
    int dispatch_compute() const {
        return count_dispatch_compute;
    }
    void refuse_storage() {
        glad_glTextureStorage2D = RefuseStorage;
    }
    GLuint refused_texture() const {
        return m_refused_texture;
    }

private:
    GLuint m_refused_texture = 0;
    PFNGLTEXTURESTORAGE2DPROC m_texture_storage = nullptr;
    int count_create_program = 0;
    int count_create_textures = 0;
    int count_gen_textures = 0;
    int count_use_program = 0;
    int count_bind_texture_unit = 0;
    int count_bind_image_texture = 0;
    int count_dispatch_compute = 0;
    static GlCallCounter*& current() {
        static GlCallCounter* instance = nullptr;
        return instance;
    }
    static GLuint GLAPIENTRY CreateProgram() {
        ++current()->count_create_program;
        return current()->m_create_program();
    }
    static void GLAPIENTRY CreateTextures(GLenum target, GLsizei n, GLuint* textures) {
        ++current()->count_create_textures;
        current()->m_create_textures(target, n, textures);
    }
    static void GLAPIENTRY RefuseStorage(GLuint texture, GLsizei, GLenum, GLsizei, GLsizei) {
        // Leave a real texture name with no storage, without exhausting GPU memory.
        current()->m_refused_texture = texture;
    }
    static void GLAPIENTRY GenTextures(GLsizei n, GLuint* textures) {
        ++current()->count_gen_textures;
        current()->m_gen_textures(n, textures);
    }
    static void GLAPIENTRY UseProgram(GLuint program) {
        ++current()->count_use_program;
        current()->m_use_program(program);
    }
    static void GLAPIENTRY BindTextureUnit(GLuint unit, GLuint texture) {
        ++current()->count_bind_texture_unit;
        current()->m_bind_texture_unit(unit, texture);
    }
    static void GLAPIENTRY BindImageTexture(GLuint unit,
                                            GLuint texture,
                                            GLint level,
                                            GLboolean layered,
                                            GLint layer,
                                            GLenum access,
                                            GLenum format) {
        ++current()->count_bind_image_texture;
        current()->m_bind_image_texture(unit, texture, level, layered, layer, access, format);
    }
    static void GLAPIENTRY DispatchCompute(GLuint x, GLuint y, GLuint z) {
        ++current()->count_dispatch_compute;
        if (!current()->m_refused_texture)
            current()->m_dispatch_compute(x, y, z);
    }

    PFNGLCREATEPROGRAMPROC m_create_program = nullptr;
    PFNGLCREATETEXTURESPROC m_create_textures = nullptr;
    PFNGLGENTEXTURESPROC m_gen_textures = nullptr;
    PFNGLUSEPROGRAMPROC m_use_program = nullptr;
    PFNGLBINDTEXTUREUNITPROC m_bind_texture_unit = nullptr;
    PFNGLBINDIMAGETEXTUREPROC m_bind_image_texture = nullptr;
    PFNGLDISPATCHCOMPUTEPROC m_dispatch_compute = nullptr;
};

GLuint UploadDepth(const std::vector<float>& depth, std::uint32_t width, std::uint32_t height) {
    GLuint texture = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &texture);
    glTextureStorage2D(texture,
                       1,
                       GL_DEPTH_COMPONENT32F,
                       static_cast<GLsizei>(width),
                       static_cast<GLsizei>(height));
    glTextureSubImage2D(texture,
                        0,
                        0,
                        0,
                        static_cast<GLsizei>(width),
                        static_cast<GLsizei>(height),
                        GL_DEPTH_COMPONENT,
                        GL_FLOAT,
                        depth.data());
    glTextureParameteri(texture, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTextureParameteri(texture, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTextureParameteri(texture, GL_TEXTURE_COMPARE_MODE, GL_NONE);
    return texture;
}

std::vector<float> ReadLevel(GLuint texture, std::uint32_t level, Hiz::Extent extent) {
    std::vector<float> texels(static_cast<std::size_t>(extent.width) *
                              static_cast<std::size_t>(extent.height));
    ComputeTest::ReadTexture(texture,
                             static_cast<GLint>(level),
                             GL_RED,
                             GL_FLOAT,
                             texels.data(),
                             texels.size() * sizeof(float));
    return texels;
}

// Compares every level bit for bit; returns the number of mismatching texels.
std::size_t CompareAgainstReference(const HizPyramidPass& pass,
                                    const Hiz::Pyramid& reference,
                                    const std::string& label) {
    EXPECT_EQ(pass.level_count(), reference.levels.size()) << label;
    std::size_t mismatches = 0;
    if (pass.level_count() != reference.levels.size()) {
        return reference.levels.size() + 1;
    }
    for (std::uint32_t level = 0; level < pass.level_count(); ++level) {
        EXPECT_TRUE(pass.level_extent(level) == reference.extents[level])
            << label << " level " << level;
        const std::vector<float> gpu =
            ReadLevel(Rhi::Gl::image_name(pass.pyramid_texture()), level, reference.extents[level]);
        ComputeTest::Capture("hiz-" + label + "-mip" + std::to_string(level) + ".r32f",
                             gpu.data(),
                             gpu.size() * sizeof(float));
        const std::vector<float>& cpu = reference.levels[level];
        for (std::size_t texel = 0; texel < cpu.size(); ++texel) {
            if (std::bit_cast<std::uint32_t>(gpu[texel]) !=
                std::bit_cast<std::uint32_t>(cpu[texel])) {
                ++mismatches;
                ADD_FAILURE() << label << " level " << level << " texel " << texel << ": gpu "
                              << gpu[texel] << " cpu " << cpu[texel];
                if (mismatches > 8) {
                    return mismatches;
                }
            }
        }
    }
    return mismatches;
}

TEST(HizPyramidPassGl, IsDisabledByDefaultAndTouchesNothingWhileOff) {
    const HizGlContext gl;
    RenderResourceRegistry registry;
    ASSERT_TRUE(gl.ready()) << gl.error();
    const auto depth = MakeDepth(16, 16, 7);
    const GLuint depth_texture = UploadDepth(depth, 16, 16);

    GLint program_before = -1;
    glGetIntegerv(GL_CURRENT_PROGRAM, &program_before);
    GLint image_before = -1;
    glGetIntegeri_v(GL_IMAGE_BINDING_NAME, 0, &image_before);
    ASSERT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));

    {
        const GlCallCounter counter;
        HizPyramidPass pass;
        EXPECT_FALSE(pass.enabled());
        EXPECT_FALSE(pass.prewarm(LUMINUMBRA_SOURCE_ROOT));
        const auto input = Input(registry, depth_texture, 16, 16);
        EXPECT_EQ(pass.execute(input, LUMINUMBRA_SOURCE_ROOT), HizPyramidPass::Status::Disabled);
        EXPECT_EQ(pass.execute(input, LUMINUMBRA_SOURCE_ROOT, nullptr),
                  HizPyramidPass::Status::Disabled);
        // Even a missing shader root and invalid input are not looked at while off.
        EXPECT_EQ(pass.execute({}, "missing-root"), HizPyramidPass::Status::Disabled);
        EXPECT_FALSE(pass.program_ready());
        EXPECT_EQ(Rhi::Gl::image_name(pass.pyramid_texture()), 0u);
        EXPECT_EQ(pass.level_count(), 0u);
        pass.destroy();
        EXPECT_EQ(counter.total(), 0) << "program " << counter.create_program() << " textures "
                                      << counter.create_textures() + counter.gen_textures()
                                      << " use " << counter.use_program() << " bind "
                                      << counter.bind_texture_unit() + counter.bind_image_texture()
                                      << " dispatch " << counter.dispatch_compute();
    }

    GLint program_after = -1;
    glGetIntegerv(GL_CURRENT_PROGRAM, &program_after);
    GLint image_after = -1;
    glGetIntegeri_v(GL_IMAGE_BINDING_NAME, 0, &image_after);
    EXPECT_EQ(program_after, program_before);
    EXPECT_EQ(image_after, image_before);
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    glDeleteTextures(1, &depth_texture);
}

TEST(HizPyramidPassGl, EnablingThenDisablingStopsAllWorkAgain) {
    const HizGlContext gl;
    RenderResourceRegistry registry;
    ASSERT_TRUE(gl.ready()) << gl.error();
    const GLuint depth_texture = UploadDepth(MakeDepth(8, 8, 3), 8, 8);
    HizPyramidPass pass;
    pass.set_enabled(true);
    ASSERT_EQ(pass.execute(Input(registry, depth_texture, 8, 8), LUMINUMBRA_SOURCE_ROOT),
              HizPyramidPass::Status::Built);
    pass.set_enabled(false);
    const GlCallCounter counter;
    EXPECT_EQ(pass.execute(Input(registry, depth_texture, 8, 8), LUMINUMBRA_SOURCE_ROOT),
              HizPyramidPass::Status::Disabled);
    EXPECT_EQ(counter.total(), 0);
    pass.destroy();
    glDeleteTextures(1, &depth_texture);
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}

TEST(HizPyramidPassGl, EnabledPassRejectsBadInputWithoutDispatching) {
    const HizGlContext gl;
    RenderResourceRegistry registry;
    ASSERT_TRUE(gl.ready()) << gl.error();
    HizPyramidPass pass;
    pass.set_enabled(true);
    const GlCallCounter counter;
    EXPECT_EQ(pass.execute(Input(registry, 0, 16, 16), LUMINUMBRA_SOURCE_ROOT),
              HizPyramidPass::Status::Failed);
    EXPECT_EQ(pass.execute(Input(registry, 1, 0, 16), LUMINUMBRA_SOURCE_ROOT),
              HizPyramidPass::Status::Failed);
    EXPECT_EQ(pass.execute(Input(registry, 1, 16, 0), LUMINUMBRA_SOURCE_ROOT),
              HizPyramidPass::Status::Failed);
    EXPECT_EQ(counter.total(), 0);
    const GLuint depth_texture = UploadDepth(MakeDepth(4, 4, 1), 4, 4);
    EXPECT_EQ(pass.execute(Input(registry, depth_texture, 4, 4), "missing-root"),
              HizPyramidPass::Status::Failed);
    EXPECT_EQ(counter.dispatch_compute(), 0);
    EXPECT_FALSE(pass.program_ready());
    glDeleteTextures(1, &depth_texture);
}

TEST(HizPyramidPassGl, FailedStorageIsDeletedWithoutDispatchAndSameSizeRetries) {
    const HizGlContext gl;
    RenderResourceRegistry registry;
    ASSERT_TRUE(gl.ready()) << gl.error();
    const auto depth = MakeDepth(8, 8, 3);
    const GLuint depth_texture = UploadDepth(depth, 8, 8);
    const auto input = Input(registry, depth_texture, 8, 8);
    HizPyramidPass pass;
    pass.set_enabled(true);
    {
        GlCallCounter counter;
        counter.refuse_storage();
        EXPECT_EQ(pass.execute(input, LUMINUMBRA_SOURCE_ROOT), HizPyramidPass::Status::Failed);
        EXPECT_NE(counter.refused_texture(), 0u);
        EXPECT_FALSE(glIsTexture(counter.refused_texture()));
        EXPECT_EQ(counter.dispatch_compute(), 0);
        EXPECT_EQ(Rhi::Gl::image_name(pass.pyramid_texture()), 0u);
        ASSERT_EQ(pass.level_count(), 0u);
    }
    {
        const GlCallCounter counter;
        EXPECT_EQ(pass.execute(input, LUMINUMBRA_SOURCE_ROOT), HizPyramidPass::Status::Built);
        EXPECT_EQ(counter.create_textures(), 1);
        EXPECT_EQ(counter.dispatch_compute(), static_cast<int>(Hiz::LevelCount(8, 8)));
        EXPECT_EQ(CompareAgainstReference(pass, Hiz::BuildReference(depth, 8, 8), "retry"), 0u);
    }
    pass.destroy();
    glDeleteTextures(1, &depth_texture);
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}

TEST(HizPyramidPassGl, EveryLevelMatchesTheCpuReferenceBitForBit) {
    const HizGlContext gl;
    RenderResourceRegistry registry;
    ASSERT_TRUE(gl.ready()) << gl.error();
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> sizes = {
        {1, 1}, {2, 2}, {3, 3}, {5, 3}, {1, 9}, {7, 2}, {16, 16}, {33, 17}, {64, 48}, {100, 75}};
    HizPyramidPass pass;
    pass.set_enabled(true);
    std::uint32_t seed = 40;
    for (const auto& size : sizes) {
        const std::string label = std::to_string(size.first) + "x" + std::to_string(size.second);
        const auto depth = MakeDepth(size.first, size.second, seed++);
        const GLuint depth_texture = UploadDepth(depth, size.first, size.second);
        const ComputeTest::DispatchTrace trace;
        ASSERT_EQ(pass.execute(Input(registry, depth_texture, size.first, size.second),
                               LUMINUMBRA_SOURCE_ROOT),
                  HizPyramidPass::Status::Built)
            << label;
        const Hiz::Pyramid reference = Hiz::BuildReference(depth, size.first, size.second);
        EXPECT_EQ(trace.visibility,
                  std::vector<GLbitfield>(reference.levels.size(),
                                          GL_TEXTURE_FETCH_BARRIER_BIT |
                                              GL_SHADER_IMAGE_ACCESS_BARRIER_BIT))
            << label;
        EXPECT_EQ(CompareAgainstReference(pass, reference, label), 0u) << label;
        EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR)) << label;
        glDeleteTextures(1, &depth_texture);
    }
    pass.destroy();
    EXPECT_EQ(Rhi::Gl::image_name(pass.pyramid_texture()), 0u);
    EXPECT_FALSE(pass.program_ready());
}

TEST(HizPyramidPassGl, RebuildReusesTheProgramAndPyramidAtTheSameSizeAndLeavesTheDepthUntouched) {
    const HizGlContext gl;
    RenderResourceRegistry registry;
    ASSERT_TRUE(gl.ready()) << gl.error();
    HizPyramidPass pass;
    pass.set_enabled(true);
    ASSERT_TRUE(pass.prewarm(LUMINUMBRA_SOURCE_ROOT));
    EXPECT_TRUE(pass.program_ready());

    const auto first = MakeDepth(21, 13, 5);
    const GLuint first_texture = UploadDepth(first, 21, 13);
    ASSERT_EQ(pass.execute(Input(registry, first_texture, 21, 13), LUMINUMBRA_SOURCE_ROOT),
              HizPyramidPass::Status::Built);
    const auto first_handle = pass.pyramid_texture();
    const GLuint pyramid = Rhi::Gl::image_name(first_handle);
    EXPECT_NE(pyramid, 0u);

    const GlCallCounter counter;
    const auto second = MakeDepth(21, 13, 6);
    const GLuint second_texture = UploadDepth(second, 21, 13);
    const int textures_before = counter.create_textures() + counter.gen_textures();
    ASSERT_EQ(pass.execute(Input(registry, second_texture, 21, 13), LUMINUMBRA_SOURCE_ROOT),
              HizPyramidPass::Status::Built);
    EXPECT_EQ(counter.create_program(), 0);
    EXPECT_EQ(counter.create_textures() + counter.gen_textures(), textures_before);
    EXPECT_EQ(Rhi::Gl::image_name(pass.pyramid_texture()), pyramid);
    EXPECT_EQ(CompareAgainstReference(pass, Hiz::BuildReference(second, 21, 13), "rebuild"), 0u);

    // The source depth is read only.
    std::vector<float> readback(second.size());
    ComputeTest::ReadTexture(second_texture,
                             0,
                             GL_DEPTH_COMPONENT,
                             GL_FLOAT,
                             readback.data(),
                             readback.size() * sizeof(float));
    EXPECT_EQ(readback.size(), second.size());
    std::size_t differing = 0;
    for (std::size_t i = 0; i < second.size() && i < readback.size(); ++i) {
        if (std::bit_cast<std::uint32_t>(readback[i]) != std::bit_cast<std::uint32_t>(second[i])) {
            ++differing;
        }
    }
    EXPECT_EQ(differing, 0u);

    // A new size reallocates the chain and still matches.
    const auto resized = MakeDepth(40, 9, 8);
    const GLuint resized_texture = UploadDepth(resized, 40, 9);
    ASSERT_EQ(pass.execute(Input(registry, resized_texture, 40, 9), LUMINUMBRA_SOURCE_ROOT),
              HizPyramidPass::Status::Built);
    EXPECT_NE(first_handle, pass.pyramid_texture());
    EXPECT_EQ(Rhi::Gl::image_name(first_handle), 0u);
    EXPECT_EQ(CompareAgainstReference(pass, Hiz::BuildReference(resized, 40, 9), "resized"), 0u);

    pass.destroy();
    EXPECT_EQ(Rhi::Gl::image_name(first_handle), 0u);
    EXPECT_FALSE(glIsTexture(pyramid));
    glDeleteTextures(1, &first_texture);
    glDeleteTextures(1, &second_texture);
    glDeleteTextures(1, &resized_texture);
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}

TEST(HizPyramidPassGl, ReversedZSkyAndNearTexelsReduceToTheFarthestInTheGpuChain) {
    const HizGlContext gl;
    RenderResourceRegistry registry;
    ASSERT_TRUE(gl.ready()) << gl.error();
    // A near wall (1.0) with one sky texel (0.0): the sky texel must win every level.
    // Taking the maximum instead would report the wall and hide whatever sits behind the gap.
    std::vector<float> depth(Hiz::TexelIndex(0, 7, 9), 1.0f);
    depth[Hiz::TexelIndex(8, 6, 9)] = 0.0f;
    const GLuint depth_texture = UploadDepth(depth, 9, 7);
    HizPyramidPass pass;
    pass.set_enabled(true);
    ASSERT_EQ(pass.execute(Input(registry, depth_texture, 9, 7), LUMINUMBRA_SOURCE_ROOT),
              HizPyramidPass::Status::Built);
    const std::uint32_t last = pass.level_count() - 1;
    const std::vector<float> top =
        ReadLevel(Rhi::Gl::image_name(pass.pyramid_texture()), last, pass.level_extent(last));
    ASSERT_EQ(top.size(), 1u);
    EXPECT_EQ(top[0], 0.0f);
    const std::vector<float> first_level =
        ReadLevel(Rhi::Gl::image_name(pass.pyramid_texture()), 1, pass.level_extent(1));
    EXPECT_EQ(first_level[0], 1.0f); // Texels away from the sky stay near.
    EXPECT_EQ(first_level.back(), 0.0f);
    pass.destroy();
    glDeleteTextures(1, &depth_texture);
}

TEST(InstanceCulling, RejectsOverlappingHistoryAndInsufficientBinCapacity) {
    using namespace Luminumbra::Rendering;
    CullLayout layout;
    std::array<CullInstance, 2> items{};
    std::array<CullGroup, 1> groups{};
    for (auto& level : groups.front().levels)
        level.indices = 3;
    std::array bins{CullBin{0, 2}};
    EXPECT_EQ(layout.command_count(items, groups, bins, 2), 0u);
    items.back().slot = 1;
    EXPECT_EQ(layout.command_count(items, groups, bins, 2), 2u);
    bins.front().capacity = 1;
    EXPECT_EQ(layout.command_count(items, groups, bins, 2), 0u);
}

TEST(InstanceCullingGl, CompactedBinsMatchCpuAcrossHistoryZoomAndDisocclusion) {
    using namespace Luminumbra::Rendering;
    const HizGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    RenderResourceRegistry registry;
    InstanceCullPass pass;
    CullView view;
    view.planes[0] = {-1, 0, 0, 60};
    view.current[0][0] = .01f;
    view.current[1][1] = .01f;
    view.current[2][2] = .001f;
    view.current[3][2] = .5f;
    view.focal = 100;
    const std::vector<float> wall(17 * 9, .6f);
    const std::vector<float> clear(wall.size(), 0.f);
    const auto wallCpu = Hiz::BuildReference(wall, 17, 9);
    const auto skyCpu = Hiz::BuildReference(clear, 17, 9);
    // These two inputs live until teardown of this private context.
    const auto wallInput = Input(registry, UploadDepth(wall, 17, 9), 17, 9);
    pass.terrain(view, wallInput, LUMINUMBRA_SOURCE_ROOT, 1);
    ASSERT_EQ(view.use_hiz, 0u);
    pass.terrain(view, wallInput, LUMINUMBRA_SOURCE_ROOT, 2);
    ASSERT_EQ(view.use_hiz, 1u);

    constexpr auto distances = std::to_array<float>({9, 10, 11, 12, 20, 40, 80, 160, 320});
    constexpr auto n = distances.size();
    std::array<CullInstance, n> items{};
    std::array<int, n> history{-1, -1, 0, 0, 2, 1, 3, 4, -1};
    for (std::size_t i = 0; i < n; ++i) {
        items[i].slot = static_cast<Luminumbra::u32>(i);
        items[i].model[3].z = distances[i];
    }
    items[6].model[3].x = 80;
    items[7].scale = 2;
    CullGroup group;
    group.radius = 1;
    std::array<CullBin, kStaticPropLodCount> bins{};
    for (Luminumbra::u32 i = 0; i < bins.size(); ++i) {
        group.levels[i] = {{0, 0, 0, 1}, .2f * static_cast<float>(i), 0, 30 - 3 * i, i};
        bins[i] = {static_cast<Luminumbra::u32>(i * n), n};
    }
    const auto compare = [&](bool seed, const Hiz::Pyramid& current) {
        ASSERT_TRUE(pass.dispatch(LUMINUMBRA_SOURCE_ROOT,
                                  view,
                                  items,
                                  std::span(&group, 1),
                                  bins,
                                  seed ? std::span<const int>(history) : std::span<const int>{},
                                  pass.prior_depth(),
                                  pass.current_depth()));
        std::array<Luminumbra::u32, 4 + kStaticPropLodCount> counts{};
        std::array<Rhi::IndexedRange, n * kStaticPropLodCount> commands{};
        ASSERT_TRUE(pass.readback(counts, commands));
        std::array<int, n> actual{};
        actual.fill(-1);
        for (std::size_t i = 0; i < bins.size(); ++i) {
            ASSERT_LE(counts[4 + i], n);
            for (std::size_t j = 0; j < n; ++j) {
                const auto& cmd = commands[i * n + j];
                if (j >= counts[4 + i]) {
                    EXPECT_EQ(cmd.count, 0u);
                    continue;
                }
                ASSERT_LT(cmd.base_instance, n);
                EXPECT_EQ(actual[cmd.base_instance], -1);
                actual[cmd.base_instance] = static_cast<int>(i);
                EXPECT_EQ(cmd.count, group.levels[i].indices);
                EXPECT_EQ(cmd.instances, 1u);
                EXPECT_EQ(cmd.first_index, 0u);
                EXPECT_EQ(cmd.base_vertex, 0);
            }
        }
        CullCounters cpu;
        for (std::size_t i = 0; i < n; ++i) {
            auto& previous = history[items[i].slot];
            auto choice = CullInstanceCpu(view, group, items[i], previous, cpu, &wallCpu, &current);
            EXPECT_EQ(actual[i], choice.level) << i;
            previous = choice.history;
        }
        std::array<int, n> gpu{};
        ASSERT_TRUE(pass.history(gpu));
        EXPECT_EQ(gpu, history);
        EXPECT_EQ(counts[0], cpu.visible);
        EXPECT_EQ(counts[1], cpu.frustum);
        EXPECT_EQ(counts[2], cpu.tested);
        EXPECT_EQ(counts[3], cpu.occluded);
        EXPECT_EQ(cpu.frustum, 1u);
        EXPECT_EQ(cpu.tested, n - 1);
        EXPECT_EQ(cpu.occluded, &current == &wallCpu ? 6u : 0u);
    };
    ASSERT_NO_FATAL_FAILURE(compare(true, wallCpu));
    const auto sky = Input(registry, UploadDepth(clear, 17, 9), 17, 9);
    pass.terrain(view, sky, LUMINUMBRA_SOURCE_ROOT, 3);
    ASSERT_NO_FATAL_FAILURE(compare(false, skyCpu));
    EXPECT_EQ(history[1], 1);
    EXPECT_EQ(history[2], 0); // outward equality stays in the old band
    EXPECT_EQ(history[3], 1);
    std::reverse(items.begin(), items.end());
    view.focal = 200;
    view.bias = 1.3f;
    group.hero = 1;
    view.coarse_heroes = 1;
    group.levels[3].deviation = 0;
    ASSERT_NO_FATAL_FAILURE(compare(false, skyCpu));

    pass.terrain(view, sky, LUMINUMBRA_SOURCE_ROOT, 5);
    EXPECT_EQ(view.use_hiz, 0u); // missed frame invalidates history
}

// Count triangles before rasterization so the test can use the same depth-only
// program with the pooled VAO. The near wall covers the whole camera pyramid.
void ExerciseFarOcclusion(Rhi::TerrainStream& stream, GLuint query) {
    using namespace Luminumbra::Rendering;
    FarVolumeGlDriver driver({65536, 32768, 4});
    FarVolumeRenderMesh mesh;
    mesh.content = Luminumbra::World::FarVolumeContent::Mixed;
    mesh.vertices = {{{0, 0, 0}}, {{4096, 0, 0}}, {{0, 1024, 0}}};
    mesh.indices = {0, 1, 2};
    const auto owner = UploadFarVolumeGpu(mesh, driver);
    const auto* tile = dynamic_cast<const FarVolumeGlAllocation*>(owner.get());
    ASSERT_TRUE(tile && tile->pooled());
    const Rhi::TerrainStream::FarScope scope(stream);
    ASSERT_TRUE(driver.BeginFarDrawRecords());
    FarDrawRecordValues values;
    values.tier_values[0] = 1.f;
    values.bounds = FarVolumeRenderBounds{{0, 0, 0}, {.125f, .125f, 0}};
    std::uint32_t index = 0;
    values.relative_origin[2] = .25f;
    ASSERT_TRUE(driver.AppendFarDrawRecord(tile->pool_slot(), values, 3, index));
    values.relative_origin[2] = .875f;
    ASSERT_TRUE(driver.AppendFarDrawRecord(tile->pool_slot(), values, 3, index));
    values.relative_origin[2] = .25f;
    values.bounds.reset();
    ASSERT_TRUE(driver.AppendFarDrawRecord(tile->pool_slot(), values, 3, index));
    ASSERT_TRUE(driver.UploadFarDrawRecords());
    ASSERT_TRUE(driver.BindLiveOwnership({}));
    EXPECT_TRUE(driver.BindFarDrawRecordPass());
    glEnable(GL_RASTERIZER_DISCARD);
    glBeginQuery(GL_PRIMITIVES_GENERATED, query);
    EXPECT_TRUE(driver.DrawOwnedFarDrawRecords());
    glEndQuery(GL_PRIMITIVES_GENERATED);
    glDisable(GL_RASTERIZER_DISCARD);
    driver.UnbindLiveOwnership();
    GLuint triangles = 0;
    glGetQueryObjectuiv(query, GL_QUERY_RESULT, &triangles);
    EXPECT_EQ(triangles, 2u);
    EXPECT_EQ(driver.TakeDrainedErrorCount(), 0u);
    EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
}

// Exercise the real pool, stream, paired compute dispatches and parameter
// buffer. A depth-only shader works for both clip conventions with identity VP.
void ExerciseTerrainOcclusion(bool shadow) {
    using namespace Luminumbra;
    using namespace Luminumbra::Rendering;
    const HizGlContext context;
    ASSERT_TRUE(context.ready()) << context.error();
    RenderResourceRegistry registry;
    Rhi::TerrainStream stream;
    GLint major = 0, minor = 0;
    glGetIntegerv(GL_MAJOR_VERSION, &major);
    glGetIntegerv(GL_MINOR_VERSION, &minor);
    if ((major < 4 || (major == 4 && minor < 6)) &&
        glfwExtensionSupported("GL_ARB_indirect_parameters") != GLFW_TRUE) {
        EXPECT_FALSE(stream.prewarm_occlusion(LUMINUMBRA_SOURCE_ROOT));
        GTEST_SKIP() << "Indirect count unavailable";
    }
    ASSERT_TRUE(stream.prewarm_occlusion(LUMINUMBRA_SOURCE_ROOT));
    Shader shader(LUMINUMBRA_SOURCE_ROOT "/res/shaders/shadow_map.vert",
                  LUMINUMBRA_SOURCE_ROOT "/res/shaders/shadow_map.frag");
    ASSERT_TRUE(shader.IsValid());
    shader.use();
    shader.setMat4("u_lightSpaceMatrix", glm::mat4(1.f));
    shader.setInt("u_useInstanceOrigin", 1);
    Rhi::TerrainPool pool;
    // Cross a visibility word boundary, including during disocclusion.
    constexpr u32 count = 35;
    constexpr GLuint all = 2 * count;
    std::array<Rhi::TerrainPool::AllocationHandle, count> residents{};
    std::array<Rhi::TerrainStream::Command, count> commands{};
    std::array<Vec4, count> origins{};
    constexpr std::array<u32, 6> indices{0, 1, 2, 0, 2, 3};
    for (u32 i = 0; i < 2; ++i) {
        const float r = i == 0 ? 1.f : .125f;
        const std::array<VoxelVertex, 4> vertices{{{{-r, -r, 0}, {0, 0, 1}, 0},
                                                   {{r, -r, 0}, {0, 0, 1}, 0},
                                                   {{r, r, 0}, {0, 0, 1}, 0},
                                                   {{-r, r, 0}, {0, 0, 1}, 0}}};
        const auto id = pool.allocate(vertices.data(), 4, indices.data(), 6, "hiz.test");
        ASSERT_NE(id, Rhi::TerrainPool::kInvalid);
        residents[i] = pool.allocation_handle(id);
        const auto& slice = pool.allocation(id);
        commands[i] = {6, 1, slice.index_offset, slice.vertex_offset, i};
    }
    origins[0] = Vec4(0, 0, shadow ? -.5f : .75f, 0);
    origins[1] = Vec4(0, 0, shadow ? .5f : .25f, 0);
    for (u32 i = 2; i < count; ++i) {
        residents[i] = residents[1];
        commands[i] = commands[1];
        commands[i].baseInstance = i;
        origins[i] = origins[1];
    }
    constexpr std::array<std::size_t, 1> buckets{count};
    Rhi::TerrainStream::Submission submission{commands, origins, residents, buckets};
    constexpr int w = 33, h = 17;
    GLuint texture = 0, target = 0, query = 0;
    glCreateFramebuffers(1, &target);
    glCreateQueries(GL_PRIMITIVES_GENERATED, 1, &query);
    glNamedFramebufferDrawBuffer(target, GL_NONE);
    glNamedFramebufferReadBuffer(target, GL_NONE);
    glBindFramebuffer(GL_FRAMEBUFFER, target);
    const std::array lights{Mat4(1.f), Mat4(1.f), Mat4(1.f), Mat4(1.f)};
    Rhi::TerrainStream::OcclusionView view{
        .resources = &registry, .width = w, .height = h, .forward = {0, 0, -1}};
    if (shadow) {
        glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &texture);
        glTextureStorage3D(texture, 1, GL_DEPTH_COMPONENT32F, w, h, 4);
        const float clear = 1.f;
        glClearTexImage(texture, 0, GL_DEPTH_COMPONENT, GL_FLOAT, &clear);
        glNamedFramebufferTextureLayer(target, GL_DEPTH_ATTACHMENT, texture, 0, 2);
        view.cascades = lights;
        view.depth = Rhi::Gl::Resources::import_texture(
            registry, "test.layers", texture, Rhi::ViewDimension::Array2D);
        glClipControl(GL_LOWER_LEFT, GL_NEGATIVE_ONE_TO_ONE);
        glClearDepth(1);
        glDepthFunc(GL_LESS);
    } else {
        texture = UploadDepth(std::vector<float>(w * h), w, h);
        glNamedFramebufferTexture(target, GL_DEPTH_ATTACHMENT, texture, 0);
        view.depth = Input(registry, texture, w, h).depth_texture;
    }
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GLenum{GL_FRAMEBUFFER_COMPLETE});
    glViewport(0, 0, w, h);
    glEnable(GL_DEPTH_TEST);
    const auto frame = [&](GLuint expected, float depth) {
        ++view.frame;
        stream.begin_frame();
        stream.begin_occlusion(view);
        glClear(GL_DEPTH_BUFFER_BIT);
        glBeginQuery(GL_PRIMITIVES_GENERATED, query);
        stream.submit(pool, submission);
        glEndQuery(GL_PRIMITIVES_GENERATED);
        GLuint primitives = 0;
        glGetQueryObjectuiv(query, GL_QUERY_RESULT, &primitives);
        EXPECT_EQ(primitives, expected) << view.frame;
        float center = 0.f;
        glReadPixels(w / 2, h / 2, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &center);
        EXPECT_FLOAT_EQ(center, depth) << view.frame;
        GLint program = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        EXPECT_EQ(static_cast<GLuint>(program), shader.Id());
        EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
    };
    const float near_depth = shadow ? .25f : .75f;
    frame(all, near_depth);
    frame(2, near_depth);
    // Previous depth still hides the small quad. Moving the occluder must
    // expose the second baseInstance immediately, including in a shadow layer.
    origins[0].z = shadow ? .875f : .125f;
    frame(all, shadow ? .75f : .25f);
    origins[0].z = shadow ? -.5f : .75f;
    frame(all, near_depth);
    frame(2, near_depth);
    view.eye.x += 64.f;
    frame(all, near_depth);
    frame(2, near_depth);
    // Replay the same frame without growing or consulting the visibility history.
    --view.frame;
    submission.replay = true;
    frame(all, near_depth);
    submission.replay = false;
    frame(all, near_depth);
    frame(2, near_depth);
    stream.reset_occlusion();
    frame(all, near_depth);
    frame(2, near_depth);
    ++view.frame;
    frame(all, near_depth);
    if (!shadow)
        ExerciseFarOcclusion(stream, query);
    glDeleteQueries(1, &query);
    glDeleteFramebuffers(1, &target);
    glDeleteTextures(1, &texture);
}

TEST(HizPyramidPassGl, CountedTerrainRecoversDisocclusionAndResetsOnCuts) {
    ExerciseTerrainOcclusion(false);
}

TEST(HizPyramidPassGl, ConventionalCascadeUsesOnlyItsAttachedLayer) {
    ExerciseTerrainOcclusion(true);
}

} // namespace
