// The seed and LMSH are generated from the same GLB used for admission tests.
#include "rendering/static_scene/MaterialLibrary.h"
#include <glad/glad.h>
#include <glm/ext/matrix_clip_space.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <gtest/gtest.h>
#include <luminumbra/rendering/StaticRenderer.h>

#include <algorithm>
#include <filesystem>
#include <fstream>

namespace {
using namespace Luminumbra::Rendering;
const std::filesystem::path fixture(MATLIB_FIXTURE);
MaterialLibrary Load() {
    std::string pin;
    std::ifstream(fixture / "pin") >> pin;
    return MaterialLibrary::Load(fixture / "seed", pin, MATLIB_REGISTRY);
}

RenderView View() {
    RenderViewDescription desc;
    desc.width = desc.height = 64;
    desc.revision = 1;
    desc.near_plane = .1;
    desc.far_plane = 100;
    const auto projection = glm::orthoRH_ZO(0., 1., 0., 1., desc.far_plane, desc.near_plane);
    std::copy_n(glm::value_ptr(projection), 16, desc.projection.begin());
    return RenderView::Validate(desc);
}

// Count actual driver calls. A cache hit must not hide a per-draw rebind.
struct Counts {
    static inline PFNGLBINDTEXTUREPROC bind;
    static inline PFNGLTEXTURESUBIMAGE3DPROC upload;
    static inline unsigned binds{}, uploads{};
    static void APIENTRY Bind(GLenum target, GLuint name) {
        if (target == GL_TEXTURE_2D_ARRAY && name)
            ++binds;
        bind(target, name);
    }
    static void APIENTRY Upload(GLuint name,
                                GLint level,
                                GLint x,
                                GLint y,
                                GLint z,
                                GLsizei w,
                                GLsizei h,
                                GLsizei d,
                                GLenum format,
                                GLenum type,
                                const void* data) {
        ++uploads;
        upload(name, level, x, y, z, w, h, d, format, type, data);
    }
    Counts() {
        binds = uploads = 0;
        bind = glad_glBindTexture;
        upload = glad_glTextureSubImage3D;
        glad_glBindTexture = Bind;
        glad_glTextureSubImage3D = Upload;
    }
    ~Counts() {
        glad_glBindTexture = bind;
        glad_glTextureSubImage3D = upload;
    }
};

TEST(MaterialLibraryGL, SharedPartsAndLinearTile) {
    const auto library = Load();
    const auto scene = std::make_shared<StaticDrawSnapshot>();
    for (int i = 0; i < 16; ++i) {
        auto draws = library.LoadPart(fixture / "part.lmesh", std::to_string(i));
        ASSERT_EQ(draws.size(), 1u);
        auto& draw = draws.front();
        draw.model[14] = -3;
        scene->draws.push_back(draw);
        EXPECT_EQ(scene->draws.front().material, draw.material);
    }
    StaticRenderer renderer(MATLIB_ROOT, true);
    Counts counts;
    const auto frame = renderer.Render(View(), scene);
    EXPECT_EQ(frame.draw_count, 16u);
    EXPECT_EQ(frame.uploaded_textures, 1u);
    EXPECT_EQ(counts.uploads, 1u);
    EXPECT_EQ(counts.binds, 1u);
    // StaticRenderer leaves the actual G-buffer selected for depth readback.
    std::vector<float> pixels(64 * 64 * 4);
    glReadBuffer(GL_COLOR_ATTACHMENT2);
    glReadPixels(0, 0, 64, 64, GL_RGBA, GL_FLOAT, pixels.data());
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    std::array<double, 4> sums{};
    unsigned covered = 0;
    for (size_t i = 0; i < frame.coverage8.size(); ++i) {
        if (!frame.coverage8[i])
            continue;
        ++covered;
        for (size_t c = 0; c < sums.size(); ++c)
            sums[c] += pixels[4 * i + c];
    }
    ASSERT_GT(covered, 1900u);
    // Alternating sRGB (120,96,72) and (136,112,88), ORM G = 192/208.
    EXPECT_NEAR(sums[0] / covered, .217, .006);
    EXPECT_NEAR(sums[1] / covered, .140, .006);
    EXPECT_NEAR(sums[2] / covered, .081, .006);
    EXPECT_NEAR(sums[3] / covered, 200. / 255., .006);
    EXPECT_EQ(renderer.Render(View(), scene).uploaded_textures, 0u);
    EXPECT_EQ(counts.uploads, 1u);
    EXPECT_EQ(counts.binds, 2u);

    // A strip changes the layer and V transform, without replacing the array.
    for (const auto* strip : {"rail", "bead"}) {
        auto trimmed = std::make_shared<StaticDrawSnapshot>();
        auto& draw = trimmed->draws.emplace_back(scene->draws.front());
        draw.material = library.Resolve("wood_trim", strip).material;
        EXPECT_EQ(renderer.Render(View(), trimmed).uploaded_textures, 0u);
        glReadBuffer(GL_COLOR_ATTACHMENT2);
        std::array<float, 4> sample{};
        glReadPixels(8, 8, 1, 1, GL_RGBA, GL_FLOAT, sample.data());
        ASSERT_EQ(glGetError(), GL_NO_ERROR);
        const double roughness = std::string_view(strip) == "rail" ? 192. : 208.;
        EXPECT_NEAR(sample[3], roughness / 255., .005);
    }
    EXPECT_EQ(counts.uploads, 1u);
    EXPECT_EQ(counts.binds, 4u);
}
} // namespace
