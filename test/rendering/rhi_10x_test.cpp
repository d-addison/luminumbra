#include "../performance/shieldrt_gl_harness.h"
#include "../support/UniqueTempPath.h"
#include "luminumbra/rendering/StaticScene.h"
#include "pass_resource_probe.h"
#include "rendering/Camera.h"
#include "rendering/Shader.h"
#include "rendering/TerrainLayers.h"
#include "rendering/passes/LightingPass.h"
#include "rendering/rhi/SceneStorage.h"
#include "rendering/rhi/SceneTextures.h"
#include "rhi_migration_capture.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <vector>

namespace {
using namespace Luminumbra::Rendering;
using Luminumbra::TestSupport::MigrationCapture;
using Pixel = std::array<unsigned char, 4>;

// Every supplied mip has different bytes from a generated tail.
void write_plate(const std::filesystem::path& path,
                 std::uint32_t side,
                 std::uint16_t levels,
                 Pixel base,
                 Pixel tail) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary);
    const auto write = [&](auto value) {
        file.write(reinterpret_cast<const char*>(&value), sizeof(value));
    };
    write(std::uint32_t{0x5845544c});
    write(std::uint16_t{1});
    write(levels);
    write(side);
    write(side);
    write(std::uint8_t{4});
    for (unsigned level = 0; level < levels; ++level) {
        const std::vector<Pixel> plane(side * side, level == 0 ? base : tail);
        file.write(reinterpret_cast<const char*>(plane.data()),
                   static_cast<std::streamsize>(plane.size() * sizeof(Pixel)));
        side /= 2;
    }
    file.close();
    ASSERT_TRUE(file);
}

GLint level_value(GLuint texture, GLint mip, GLenum key) {
    GLint value = 0;
    glGetTextureLevelParameteriv(texture, mip, key, &value);
    return value;
}

void check_layer(MigrationCapture& capture,
                 const std::string& label,
                 GLuint texture,
                 GLint format,
                 int layer,
                 int mip,
                 int side,
                 Pixel expected,
                 bool checker = false) {
    SCOPED_TRACE(label);
    ASSERT_TRUE(glIsTexture(texture));
    ASSERT_EQ(level_value(texture, mip, GL_TEXTURE_INTERNAL_FORMAT), format);
    ASSERT_EQ(level_value(texture, mip, GL_TEXTURE_WIDTH), side);
    ASSERT_EQ(level_value(texture, mip, GL_TEXTURE_HEIGHT), side);
    ASSERT_GT(level_value(texture, mip, GL_TEXTURE_DEPTH), layer);
    const auto width = static_cast<unsigned>(side);
    std::vector<Pixel> plane(width * width);
    const auto bytes = std::as_bytes(std::span(plane));
    glGetTextureSubImage(texture,
                         mip,
                         0,
                         0,
                         layer,
                         side,
                         side,
                         1,
                         GL_RGBA,
                         GL_UNSIGNED_BYTE,
                         static_cast<GLsizei>(bytes.size()),
                         plane.data());
    capture.plane(label,
                  width,
                  width,
                  format == GL_RGBA8 ? "RGBA8" : "SRGB8_ALPHA8",
                  width * sizeof(Pixel),
                  bytes,
                  static_cast<unsigned>(layer),
                  static_cast<unsigned>(mip));
    for (unsigned y = 0; y < width; ++y) {
        for (unsigned x = 0; x < width; ++x) {
            const bool dark =
                checker && ((x / 32 + y / 32 + static_cast<unsigned>(layer)) % 2 != 0);
            const Pixel color = dark ? Pixel{35, 35, 35, 255} : expected;
            ASSERT_EQ(plane[y * width + x], color) << x << ", " << y;
        }
    }
}

void check_arrays(Rhi::SceneTextures& textures,
                  const std::filesystem::path& root,
                  MigrationCapture& capture) {
    constexpr Pixel red{255, 0, 0, 255};
    constexpr Pixel blue{0, 0, 255, 255};
    constexpr Pixel up{128, 128, 255, 255};
    constexpr Pixel surface{255, 217, 0, 255};
    const auto& rock = kTerrainLayers.front();
    write_plate(root / rock.albedo, 1024, 2, red, blue);
    constexpr auto short_normal = std::to_array<unsigned char>({200, 128, 128, 255});
    write_plate(root / rock.normal, 1024, 2, up, short_normal);
    write_plate(root / rock.roughness, 1024, 2, surface, {71, 72, 73, 74});
    textures.init_terrain_textures(root, 0);
    RenderContext ctx;
    textures.populate_gbuffer(ctx);
    EXPECT_EQ(textures.terrain_fallback_layers(), kTerrainLayers.size() - 1);
    EXPECT_EQ(ctx.terrain_roughness_valid, 0);
    const auto albedo = RenderProbe::Name(ctx, ctx.terrain_textures);
    const auto normal = RenderProbe::Name(ctx, ctx.terrain_normals);
    const auto roughness = RenderProbe::Name(ctx, ctx.terrain_roughness);
    check_layer(capture, "terrain", albedo, GL_SRGB8_ALPHA8, 0, 10, 1, red);
    check_layer(capture, "normal", normal, GL_RGBA8, 0, 10, 1, up);
    check_layer(capture, "roughness", roughness, GL_RGBA8, 0, 10, 1, surface);
    textures.init_terrain_textures(root, 1);
    textures.populate_gbuffer(ctx);
    EXPECT_EQ(RenderProbe::Name(ctx, ctx.terrain_textures), albedo);
    EXPECT_EQ(RenderProbe::Name(ctx, ctx.terrain_normals), normal);
    EXPECT_EQ(RenderProbe::Name(ctx, ctx.terrain_roughness), roughness);
    for (auto texture : {albedo, normal, roughness})
        EXPECT_EQ(level_value(texture, 10, GL_TEXTURE_WIDTH), 0);
    check_layer(capture, "reduced", albedo, GL_SRGB8_ALPHA8, 0, 9, 1, blue);
    check_layer(capture, "reduced_normal_base", normal, GL_RGBA8, 0, 0, 512, short_normal);
    check_layer(capture, "reduced_normal", normal, GL_RGBA8, 0, 9, 1, {255, 128, 128, 255});
    check_layer(capture, "reduced_roughness", roughness, GL_RGBA8, 0, 9, 1, {71, 72, 73, 74});
    check_layer(capture, "checker", albedo, GL_SRGB8_ALPHA8, 1, 0, 512, {255, 0, 220, 255}, true);
    check_layer(capture, "flat", normal, GL_RGBA8, 1, 0, 512, up);
    check_layer(capture, "scalar", roughness, GL_RGBA8, 1, 0, 512, {217, 217, 217, 217});

    textures.init_skinned_texture_array();
    textures.populate_gbuffer(ctx);
    const auto skin = RenderProbe::Name(ctx, ctx.skinned_textures);
    const auto skin_normal = RenderProbe::Name(ctx, ctx.skinned_normals);
    EXPECT_NE(skin, skin_normal);
    EXPECT_EQ(skin_normal, textures.skinned_normal_array());
    EXPECT_EQ(ctx.skinned_albedo_layer, 0);
    EXPECT_EQ(ctx.skinned_normal_layer, 0);
    check_layer(capture, "skin", skin, GL_SRGB8_ALPHA8, 0, 0, 256, {120, 150, 90, 255});
    check_layer(capture, "skin_normal", skin_normal, GL_RGBA8, 0, 0, 256, up);
    const auto color_path = root / "color.ltex";
    const auto normal_path = root / "normal.ltex";
    const auto surface_path = root / "surface.ltex";
    write_plate(color_path, 256, 2, red, blue);
    constexpr auto tilted = std::to_array<unsigned char>({204, 128, 230, 255});
    write_plate(normal_path, 256, 2, tilted, red);
    int a = -1, n = -1;
    ASSERT_TRUE(textures.load_skinned_texture_set(color_path, normal_path, a, n));
    ASSERT_EQ(a, 0);
    ASSERT_EQ(n, 0);
    check_layer(capture, "skin_tail", skin, GL_SRGB8_ALPHA8, a, 8, 1, red);
    check_layer(capture, "skin_normal_base", skin_normal, GL_RGBA8, n, 0, 256, tilted);
    check_layer(capture, "skin_normal_tail", skin_normal, GL_RGBA8, n, 8, 1, tilted);
    write_plate(normal_path, 256, 2, blue, red);
    ASSERT_TRUE(textures.load_skinned_texture_set(normal_path, {}, a, n));
    check_layer(capture, "skin_kept", skin_normal, GL_RGBA8, n, 8, 1, tilted);
    check_layer(capture, "skin_replaced", skin, GL_SRGB8_ALPHA8, a, 8, 1, blue);
    // Both names survive growth. Each set uses the same layer in both arrays.
    const auto second = root / "second.ltex";
    write_plate(second, 256, 1, up, red);
    ASSERT_TRUE(
        textures.load_skinned_texture_sets({{color_path, normal_path}, {normal_path, second}}));
    textures.populate_gbuffer(ctx);
    EXPECT_EQ(RenderProbe::Name(ctx, ctx.skinned_textures), skin);
    EXPECT_EQ(RenderProbe::Name(ctx, ctx.skinned_normals), skin_normal);
    EXPECT_EQ(textures.skinned_set_layer(1), 1);
    check_layer(capture, "skin_set0", skin, GL_SRGB8_ALPHA8, 0, 8, 1, red);
    check_layer(capture, "skin_set1", skin, GL_SRGB8_ALPHA8, 1, 8, 1, blue);
    check_layer(capture, "skin_set1_normal", skin_normal, GL_RGBA8, 1, 8, 1, up);

    write_plate(color_path, 512, 10, red, blue);
    write_plate(normal_path, 512, 10, up, red);
    write_plate(surface_path, 512, 1, surface, blue);
    EXPECT_FALSE(
        textures.load_static_model_texture_set(color_path, normal_path, surface_path, a, n));
    const auto model = textures.static_model_texture_array();
    const auto model_normal = textures.static_model_normal_array();
    const auto model_surface = textures.static_model_surface_array();
    check_layer(capture, "model", model, GL_SRGB8_ALPHA8, 0, 0, 512, {120, 120, 120, 255});
    check_layer(capture, "model_normal", model_normal, GL_RGBA8, 0, 0, 512, up);
    check_layer(capture, "model_surface", model_surface, GL_RGBA8, 0, 0, 512, surface);
    write_plate(surface_path, 512, 10, surface, up);
    ASSERT_TRUE(
        textures.load_static_model_texture_set(color_path, normal_path, surface_path, a, n));
    ASSERT_EQ(a, 0);
    ASSERT_EQ(n, 0);
    check_layer(capture, "model_base", model, GL_SRGB8_ALPHA8, a, 0, 512, red);
    check_layer(capture, "model_tail", model, GL_SRGB8_ALPHA8, a, 9, 1, blue);
    check_layer(capture, "model_normal_tail", model_normal, GL_RGBA8, n, 9, 1, red);
    check_layer(capture, "model_surface_tail", model_surface, GL_RGBA8, a, 9, 1, up);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

void check_lut(Rhi::SceneTextures& textures, MigrationCapture& capture) {
    Rhi::SceneTextures::MaterialTextureLut materials;
    materials.texture_layer[6] = 3;
    materials.normal_layer[6] = 2;
    materials.tiling[6] = 16.f;
    materials.metallic_set[6] = materials.roughness_set[6] = true;
    materials.metallic[6] = .25f;
    materials.roughness[6] = .75f;
    materials.emissive_intensity[6] = 2.f;
    materials.albedo_scale[6] = .75f;
    materials.albedo_tint[6] = {.25f, 1.f, .75f};
    textures.init_material_lut(materials);
    RenderContext ctx;
    textures.populate_gbuffer(ctx);
    const auto lut = RenderProbe::Name(ctx, ctx.material_lut);
    textures.populate_lighting(ctx);
    EXPECT_EQ(RenderProbe::Name(ctx, ctx.material_lut), lut);
    EXPECT_EQ(ctx.emissive_lut_scale, 8.f);
    ASSERT_EQ(level_value(lut, 0, GL_TEXTURE_INTERNAL_FORMAT), GL_RGBA8);
    std::array<Pixel, 256 * 4> rows{};
    glGetTextureImage(lut, 0, GL_RGBA, GL_UNSIGNED_BYTE, sizeof(rows), rows.data());
    capture.plane(
        "materials", 256, 4, "RGBA8", 256 * sizeof(Pixel), std::as_bytes(std::span(rows)));
    EXPECT_EQ(rows[6], (Pixel{64, 191, 255, 255}));
    EXPECT_EQ(rows[256 + 6], (Pixel{3, 2, 64, 255}));
    EXPECT_EQ(rows[512 + 6], (Pixel{64, 191, 0, 0}));
    EXPECT_EQ(rows[768 + 6], (Pixel{64, 255, 191, 0}));
    for (std::size_t id = 0; id < 256; ++id) {
        if (id == 6)
            continue;
        Pixel base{0, 217, 255, 0};
        if (id == 0)
            base[1] = 204;
        if (id == 1)
            base[0] = 13;
        if (id == 5)
            base[0] = 5;
        if (id == 200)
            base[1] = 255;
        EXPECT_EQ(rows[id], base) << id;
        EXPECT_EQ(rows[256 + id], (Pixel{0, 0, 16, 0})) << id;
        EXPECT_EQ(rows[512 + id], (Pixel{0, 255, 0, 0})) << id;
        EXPECT_EQ(rows[768 + id], (Pixel{255, 255, 255, 0})) << id;
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

// Use the shipping deferred shader and a single emissive material. The view-space
// sample is centered on the first field cell, so polarity changes are observable.
void check_fields(RenderResourceRegistry& registry,
                  Rhi::SceneTextures& textures,
                  MigrationCapture& capture,
                  std::size_t& draws) {
    Rhi::SceneStorage scene(registry);
    ASSERT_TRUE(scene.init_screen_quad());
    LightingPass lighting;
    lighting.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(lighting.shader() && lighting.shader()->IsValid());
    lighting.init_lighting_fbo(registry, 1, 1);
    lighting.init_environment_brdf(registry);
    Camera camera;
    RenderContext ctx;
    scene.populate_fullscreen(ctx);
    ctx.screen_width = ctx.screen_height = 1;
    ctx.camera = &camera;
    ctx.lighting_draws = &draws;
    // The pass refuses a world view without its cascades.
    const std::vector<glm::mat4> cascades(ShadowMap::CASCADE_COUNT, glm::mat4(1));
    ctx.light_space_matrices = &cascades;
    ctx.sun.direction = {0, -1, 0};
    ctx.moon_light_dir = {0, 1, 0};
    ctx.aether_material_modulation = 0;
    std::array<GLuint, 4> images{};
    glCreateTextures(GL_TEXTURE_2D, static_cast<GLsizei>(images.size()), images.data());
    const auto fill = [&](GLuint image, std::array<float, 4> pixel) {
        glTextureStorage2D(image, 1, GL_RGBA32F, 1, 1);
        glClearTexImage(image, 0, GL_RGBA, GL_FLOAT, pixel.data());
        return RenderProbe::Resources::track<Rhi::ResourceKind::Texture>(registry, image);
    };
    ctx.gbuffer_position = fill(images[0], {0, 0, -1, 1});
    ctx.gbuffer_normal = fill(images[1], {.5f, .5f, 0, 6.f / 255.f});
    ctx.gbuffer_albedo = fill(images[2], {.25f, .25f, .25f, .75f});
    // Far-surface AO encodes full visibility without a shadow atlas.
    ctx.gbuffer_material = fill(images[3], {0, -2, 0, 0});
    ctx.ssao_blur = ctx.gbuffer_albedo;
    const auto render = [&](const std::string& label) {
        textures.populate_lighting(ctx);
        const auto before = draws;
        lighting.execute_external(ctx);
        EXPECT_EQ(draws, before + 1);
        std::array<std::uint16_t, 4> pixel{};
        glGetTextureImage(
            RenderProbe::Name(lighting.lighting_fbo(), lighting.lighting_fbo().scene.color),
            0,
            GL_RGBA,
            GL_HALF_FLOAT,
            sizeof(pixel),
            pixel.data());
        capture.plane(label, 1, 1, "RGBA16F", sizeof(pixel), std::as_bytes(std::span(pixel)));
        EXPECT_EQ(pixel[3], 0x3c00u);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        return pixel;
    };
    const auto off = render("off");
    EXPECT_FALSE(ctx.aether_active);
    const glm::vec2 origin{-1.f, -2.f};
    constexpr auto energy = std::to_array<float>({1.f, .25f, .5f, .75f});
    constexpr auto polarity = std::to_array<float>({1.f, -.75f, .25f, -1.f});
    textures.update_aether_field(energy, origin, 2, 2.f);
    const auto single = render("single");
    const auto first = registry.texture("aether_field");
    ASSERT_TRUE(registry.valid(first));
    ASSERT_TRUE(ctx.aether_active);
    EXPECT_FALSE(ctx.aether_polarity_active);
    EXPECT_EQ(ctx.aether_extent, 2);
    EXPECT_EQ(ctx.aether_cell_size, 2.f);
    EXPECT_EQ(ctx.aether_world_origin, origin);
    ASSERT_EQ(level_value(RenderProbe::Name(ctx, ctx.aether_field), 0, GL_TEXTURE_INTERNAL_FORMAT),
              GL_R32F);
    std::array<float, 4> red{};
    glGetTextureImage(
        RenderProbe::Name(ctx, ctx.aether_field), 0, GL_RED, GL_FLOAT, sizeof(red), red.data());
    EXPECT_EQ(red, energy);
    capture.plane("energy", 2, 2, "R32F", 2 * sizeof(float), std::as_bytes(std::span(red)));
    EXPECT_GT(single[2], off[2]);

    textures.update_aether_field_dual(energy, polarity, origin, 2, 2.f);
    const auto positive = render("positive");
    const auto dual = registry.texture("aether_field");
    ASSERT_TRUE(registry.valid(dual));
    EXPECT_FALSE(registry.valid(first));
    EXPECT_TRUE(ctx.aether_polarity_active);
    ASSERT_EQ(level_value(RenderProbe::Name(ctx, ctx.aether_field), 0, GL_TEXTURE_INTERNAL_FORMAT),
              GL_RG32F);
    std::array<float, 8> rg{};
    glGetTextureImage(
        RenderProbe::Name(ctx, ctx.aether_field), 0, GL_RG, GL_FLOAT, sizeof(rg), rg.data());
    capture.plane("polarity", 2, 2, "RG32F", 4 * sizeof(float), std::as_bytes(std::span(rg)));
    for (std::size_t i = 0; i < energy.size(); ++i) {
        EXPECT_EQ(rg[2 * i], energy[i]);
        EXPECT_EQ(rg[2 * i + 1], polarity[i]);
    }
    auto reversed = polarity;
    reversed.front() = -1.f;
    textures.update_aether_field_dual(energy, reversed, origin, 2, 2.f);
    const auto negative = render("negative");
    EXPECT_EQ(registry.texture("aether_field"), dual);
    EXPECT_GT(positive[0], negative[0]);
    EXPECT_LT(positive[2], negative[2]);
    textures.update_aether_field_dual(energy, {}, origin, 2, 2.f);
    EXPECT_EQ(render("invalid"), off);
    EXPECT_FALSE(ctx.aether_active);
    EXPECT_FALSE(ctx.aether_polarity_active);

    textures.update_aether_field(energy, origin, 2, 2.f);
    EXPECT_EQ(render("single_again"), single);
    EXPECT_FALSE(registry.valid(dual));
    EXPECT_EQ(level_value(RenderProbe::Name(ctx, ctx.aether_field), 0, GL_TEXTURE_INTERNAL_FORMAT),
              GL_R32F);
    const auto restored = registry.texture("aether_field");
    textures.update_aether_field(std::span(energy).first<1>(), origin, 1, 2.f);
    EXPECT_EQ(render("resized"), single);
    EXPECT_FALSE(registry.valid(restored));
    EXPECT_EQ(level_value(RenderProbe::Name(ctx, ctx.aether_field), 0, GL_TEXTURE_WIDTH), 1);
    textures.update_aether_field_dual(energy, polarity, origin, 2, 2.f);
    EXPECT_EQ(render("dual_again"), positive);
    lighting.destroy_environment_brdf(registry);
    lighting.destroy_lighting_fbo(registry);
    glDeleteTextures(static_cast<GLsizei>(images.size()), images.data());
}

TEST(RhiMigration, ArraysFallbackAndFields) {
    luminumbra_shieldrt::HiddenGlContext context("scene-textures");
    ASSERT_TRUE(context.ready()) << context.error();
    MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                             luminumbra_shieldrt::GlString(GL_VERSION));
    const Luminumbra::TestSupport::ScopedTempFile file("scene-textures-", ".ltex");
    RenderResourceRegistry registry;
    Rhi::SceneTextures textures(registry);
    ASSERT_NO_FATAL_FAILURE(check_arrays(textures, file.Path().parent_path(), capture));
    ASSERT_NO_FATAL_FAILURE(check_lut(textures, capture));
    EXPECT_EQ(textures.texture_count(), 9u);
    const auto pinned = registry.tracked_texture_bytes();
    const auto skins = textures.skinned_set_count();
    EXPECT_EQ(skins, 2u); // check_arrays leaves two animal models loaded.
    EXPECT_EQ(pinned, Rhi::SceneTextures::pinned_bytes(true, 1, skins));
    EXPECT_EQ(pinned - textures.static_model_texture_bytes(),
              Rhi::SceneTextures::pinned_bytes(false, 1, skins));
    EXPECT_LT(pinned, Rhi::SceneTextures::pinned_bytes(true, 0, skins));
    {
        // A kit tree page is an array of its own that a refused kit gives back.
        std::array<StaticTexture, 3> maps;
        for (auto& map : maps)
            for (unsigned size = 4; size; size /= 2)
                map.mips.push_back(
                    {size, size, std::vector<std::uint8_t>(std::size_t{4} * size * size, 102)});
        maps[0].encoding = StaticEncoding::Srgb;
        const auto shared = textures.static_model_texture_bytes();
        const auto page = textures.upload_model_page(maps);
        EXPECT_EQ(textures.model_page_bytes(), 3u * 4u * (16u + 4u + 1u));
        EXPECT_EQ(textures.static_model_texture_bytes(), shared + textures.model_page_bytes());
        EXPECT_NEAR(page.roughness, 102.f / 255, 1e-5f);
        for (std::size_t map = 0; map < maps.size(); ++map) {
            GLint width = 0, wrap = 0;
            glGetTextureLevelParameteriv(page.names[map], 0, GL_TEXTURE_WIDTH, &width);
            glGetTextureParameteriv(page.names[map], GL_TEXTURE_WRAP_S, &wrap);
            EXPECT_EQ(width, 4);
            EXPECT_EQ(wrap, GL_REPEAT); // Bark repeats.
            EXPECT_TRUE(page.maps[map]);
        }
        textures.release_model_pages();
        EXPECT_EQ(textures.model_page_bytes(), 0u);
        EXPECT_EQ(textures.static_model_texture_bytes(), shared);
        EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
    }
    std::size_t draws = 0;
    ASSERT_NO_FATAL_FAILURE(check_fields(registry, textures, capture, draws));
    EXPECT_EQ(draws, 8u);
    EXPECT_EQ(textures.texture_count(), 10u);
    EXPECT_EQ(registry.tracked_texture_bytes(), pinned);
    RenderContext ctx;
    textures.populate_gbuffer(ctx);
    textures.populate_lighting(ctx);
    const auto field = registry.texture("aether_field");
    const auto names = std::to_array({RenderProbe::Name(ctx, ctx.terrain_textures),
                                      RenderProbe::Name(ctx, ctx.terrain_normals),
                                      RenderProbe::Name(ctx, ctx.terrain_roughness),
                                      RenderProbe::Name(ctx, ctx.skinned_textures),
                                      RenderProbe::Name(ctx, ctx.skinned_normals),
                                      RenderProbe::Name(ctx, ctx.material_lut),
                                      textures.static_model_texture_array(),
                                      textures.static_model_normal_array(),
                                      textures.static_model_surface_array(),
                                      RenderProbe::Name(ctx, ctx.aether_field)});
    textures.destroy();
    textures.destroy();
    for (auto name : names)
        EXPECT_FALSE(glIsTexture(name));
    EXPECT_FALSE(registry.valid(field));
    EXPECT_EQ(textures.texture_count(), 0u);
    EXPECT_EQ(registry.allocated_bytes(), 0u);
    capture.finish(static_cast<unsigned>(draws), 0, "released", glGetError());
}
} // namespace
