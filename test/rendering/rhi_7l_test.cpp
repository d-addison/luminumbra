#include "pass_resource_probe.h"
#include "rendering/passes/GroundDecalPass.h"
#include "rhi_7nl_gbuffer.h"

#include <algorithm>
#include <cmath>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using TestSupport::MigrationCapture;
using TestSupport::MigrationGBuffer;

ScentFieldRenderMirror trails(int cells, bool swap) {
    ScentFieldRenderMirror mirror;
    mirror.resize(cells);
    mirror.cell_size = 8.f / static_cast<float>(cells);
    mirror.origin_x = 3;
    mirror.origin_z = -7;
    mirror.valid = mirror.any_scent = true;
    for (int y = 0; y < cells; ++y)
        for (int x = 0; x < cells; ++x) {
            const auto offset = 2u * static_cast<unsigned>(y * cells + x);
            const bool food = (x < cells / 2) != swap;
            mirror.rg[offset + (food ? 0u : 1u)] = y < cells / 2 ? 1.f : .5f;
        }
    return mirror;
}

void check_tint(const MigrationGBuffer::Color& color, bool food) {
    const float strength = food ? .9f : .9f * .55f;
    const float alpha = food ? strength : strength * .7f;
    const auto tint = food ? glm::vec3(.95f, .62f, .18f) : glm::vec3(.25f, .55f, .85f);
    for (int channel = 0; channel < 4; ++channel) {
        const auto i = static_cast<std::size_t>(channel);
        const float source = channel == 3 ? alpha : tint[channel] * strength;
        const float expected = MigrationGBuffer::base[i] + 255 * source * alpha;
        EXPECT_NEAR(static_cast<float>(color[i]), expected, 1.f);
    }
}

void check_samples(const MigrationGBuffer& scene, const std::string& label, unsigned cells) {
    const auto bound = [](GLenum unit) {
        glActiveTexture(unit);
        return static_cast<GLuint>(MigrationGBuffer::state(GL_TEXTURE_BINDING_2D));
    };
    EXPECT_EQ(bound(GL_TEXTURE0), RenderProbe::Name(scene.target, scene.target.position()));
    const auto texture = bound(GL_TEXTURE1);
    EXPECT_EQ(bound(GL_TEXTURE2), RenderProbe::DepthImage(scene.target));
    ASSERT_NE(texture, 0u);
    GLint width = 0, height = 0, format = 0;
    glGetTextureLevelParameteriv(texture, 0, GL_TEXTURE_WIDTH, &width);
    glGetTextureLevelParameteriv(texture, 0, GL_TEXTURE_HEIGHT, &height);
    glGetTextureLevelParameteriv(texture, 0, GL_TEXTURE_INTERNAL_FORMAT, &format);
    ASSERT_EQ(width, static_cast<GLint>(cells));
    ASSERT_EQ(height, width);
    ASSERT_EQ(format, GL_RG16F);
    std::vector<MigrationGBuffer::Pair> texels(cells * cells);
    const auto bytes = std::as_bytes(std::span(texels));
    glGetTextureImage(
        texture, 0, GL_RG, GL_HALF_FLOAT, static_cast<GLsizei>(bytes.size()), texels.data());
    scene.capture.plane(scene.prefix + label + "_mirror",
                        cells,
                        cells,
                        "RG16F",
                        cells * sizeof(MigrationGBuffer::Pair),
                        bytes);
}

void mirrors(MigrationCapture& output, bool ladder, unsigned& draws) {
    MigrationGBuffer scene(output, ladder);
    ASSERT_NE(RenderProbe::Framebuffer(scene.target), 0u);
    scene.camera.Position = {5, 0, -5};
    GroundDecalPass pass;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_buffers();
    // Two outside columns, both exact borders, an interpolated transition,
    // sky over an in-grid cell, and a depth-only hole for ladder reconstruction.
    std::vector<glm::vec3> position;
    std::vector<float> depth;
    for (unsigned y = 0; y < scene.h; ++y) {
        for (unsigned x = 0; x < scene.w; ++x) {
            const auto u = static_cast<float>(x) - 1;
            const float world_x = 3.f + u * 8.f / static_cast<float>(scene.w - 3);
            const float world_z = y < scene.h / 2 ? -6.f : -1.f;
            position.push_back(y == 0 ? glm::vec3(0) : glm::vec3(world_x - 5, 1, world_z + 5));
            depth.push_back(y == 1 ? 0.f : .025f);
        }
    }
    const auto render =
        [&](const std::string& label, unsigned cells, bool swap, bool diagnostics = true) {
            SCOPED_TRACE(scene.prefix + label);
            const bool active = cells != 0;
            EXPECT_EQ(pass.active(), active);
            scene.reset(true, diagnostics);
            glTextureSubImage2D(RenderProbe::Name(scene.target, scene.target.position()),
                                0,
                                0,
                                0,
                                static_cast<GLsizei>(scene.w),
                                static_cast<GLsizei>(scene.h),
                                GL_RGB,
                                GL_FLOAT,
                                position.data());
            glTextureSubImage2D(RenderProbe::DepthImage(scene.target),
                                0,
                                0,
                                0,
                                static_cast<GLsizei>(scene.w),
                                static_cast<GLsizei>(scene.h),
                                GL_DEPTH_COMPONENT,
                                GL_FLOAT,
                                depth.data());
            const auto before = scene.read_pixels();
            scene.submit(true, active ? 1u : 0u, draws, [&] { pass.execute(scene.ctx); });
            const auto p = scene.read_pixels();
            scene.record(label, p);
            EXPECT_EQ(p.position, before.position);
            EXPECT_EQ(p.normal, before.normal);
            EXPECT_EQ(p.material, before.material);
            EXPECT_EQ(p.motion, before.motion);
            EXPECT_EQ(p.depth, before.depth);
            EXPECT_EQ(p.surface, before.surface);
            if (active) {
                check_samples(scene, label, cells);
                const auto row = scene.w * 2;
                check_tint(p.albedo[row + 1], !swap);
                check_tint(p.albedo[row + scene.w - 2], swap);
                EXPECT_NE(p.albedo[row + 1], p.albedo.back());
                EXPECT_NE(p.albedo[row + 1], p.albedo[scene.w * (scene.h - 1) + 1]);
                EXPECT_NE(p.albedo[row + 1], p.albedo[row + scene.w / 2]);
                if (diagnostics) {
                    EXPECT_NE(scene.table.json().find("scent-decal/fullscreen-triangle"),
                              std::string::npos);
                    EXPECT_NE(scene.table.resolve(2), nullptr);
                }
            } else {
                EXPECT_EQ(p, before);
                EXPECT_EQ(scene.table.resolve(2), nullptr);
            }
            EXPECT_EQ(scene.table.resolve(3), nullptr);
            for (unsigned i = 0; i < p.albedo.size(); ++i) {
                const auto x = i % scene.w;
                const bool inside =
                    active && x && x + 1 < scene.w && i / scene.w >= (ladder ? 2u : 1u);
                EXPECT_EQ(p.albedo[i] != before.albedo[i], inside) << "pixel " << i;
                if (diagnostics) {
                    const auto* id = scene.table.resolve(2);
                    EXPECT_EQ(p.forward[i], inside && id ? *id : MigrationGBuffer::Id{}) << i;
                }
            }
            return p;
        };
    render("absent", 0, false);
    pass.update_scent(trails(2, false));
    const auto original = render("food", 2, false);
    pass.update_scent(trails(2, true));
    const auto swapped = render("home", 2, true);
    EXPECT_NE(original.albedo, swapped.albedo);
    const auto resized = trails(5, true);
    pass.update_scent(resized);
    const auto larger = render("resized", 5, true);
    EXPECT_NE(larger.albedo, swapped.albedo);
    auto disabled = resized;
    disabled.any_scent = false;
    std::ranges::fill(disabled.rg, 0.f);
    pass.update_scent(disabled);
    render("disabled", 0, false);
    pass.update_scent(resized);
    auto invalid = resized;
    invalid.valid = false;
    pass.update_scent(invalid);
    render("invalid", 0, false);
    pass.update_scent(resized);
    invalid = resized;
    invalid.rg.pop_back();
    pass.update_scent(invalid);
    render("short", 0, false);
    pass.update_scent(trails(2, false));
    EXPECT_EQ(render("reenabled", 2, false), original);
    scene.ctx.frozen_replay = true;
    scene.ctx.gbuffer_fbo = {};
    auto shipping = render("replay", 2, false, false);
    shipping.surface = original.surface;
    shipping.forward = original.forward;
    EXPECT_EQ(shipping, original);
    pass.destroy_buffers();
    EXPECT_FALSE(pass.active());
    pass.reset_shader();
}

TEST(RhiMigration, DecalAlbedoOnly) {
    luminumbra_shieldrt::HiddenGlContext context("decal-albedo");
    ASSERT_TRUE(context.ready()) << context.error();
    MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                             luminumbra_shieldrt::GlString(GL_VERSION));
    unsigned draws = 0;
    for (bool ladder : {false, true})
        mirrors(capture, ladder, draws);
    EXPECT_EQ(draws, 10u);
    capture.finish(
        draws, 0, "decal/albedo/src-alpha-add/no-depth/no-cull/unit2/vao0", glGetError());
}
} // namespace
