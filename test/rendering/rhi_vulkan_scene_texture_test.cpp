#include "../support/UniqueTempPath.h"
#include "luminumbra_client/rendering/GBufferInstanceData.h"
#include "luminumbra_client/rendering/GroundPatch.h"
#include "luminumbra_client/rendering/PassShaderLayouts.h"
#include "luminumbra_client/rendering/RenderContext.h"
#include "luminumbra_client/rendering/TerrainLayers.h"
#include "luminumbra_client/rendering/TreeAtlas.h"
#include "luminumbra_client/rendering/TreeAtlasBake.h"
#include "luminumbra_client/rendering/rhi/PassResources.h"
#include "luminumbra_client/rendering/rhi/SceneTextures.h"
#include "luminumbra_client/rendering/rhi/diligent/StaticImages.h"
#include "luminumbra_client/rendering/rhi/gl/KitTexture.h"
#include "rhi_vulkan_pass_fixture.h"

#include <bit>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <luminumbra/rendering/StaticScene.h>
#include <memory>
#include <string_view>

// The images that every scene draw reads, made by the same code on both devices.
namespace VulkanTest {
namespace {
using Texel = std::array<unsigned char, 4>;
using Plane = std::vector<Texel>;

// Detail at every size, so a wrong level, layer or filter shows.
Plane plane(std::uint32_t side, unsigned seed) {
    Plane result(std::size_t{side} * side);
    for (std::uint32_t y = 0; y < side; ++y)
        for (std::uint32_t x = 0; x < side; ++x) {
            const auto coarse = 200 * x / side, tall = 200 * y / side;
            result[std::size_t{y} * side + x] = {
                static_cast<unsigned char>(20 + coarse + seed % 30),
                static_cast<unsigned char>(20 + tall),
                static_cast<unsigned char>((x * 7 + y * 13 + seed * 31) % 256),
                static_cast<unsigned char>(((x / 4 + y / 4) % 2) ? 255 : 40)};
        }
    return result;
}

// The levels do not follow from each other, so a chain that was made anew shows.
void write_plate(const std::filesystem::path& path,
                 std::uint32_t side,
                 std::uint16_t levels,
                 unsigned seed,
                 const Plane& base = {}) {
    ASSERT_TRUE(base.empty() || base.size() == std::size_t{side} * side);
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
    for (unsigned level = 0; level < levels; ++level, side /= 2) {
        const auto pixels = level == 0 && !base.empty() ? base : plane(side, seed + level);
        file.write(reinterpret_cast<const char*>(pixels.data()),
                   static_cast<std::streamsize>(pixels.size() * sizeof(Texel)));
    }
    file.close();
    ASSERT_TRUE(file);
}

class RhiVulkanSceneTexture : public RhiVulkanPass {
protected:
    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(RhiVulkanPass::SetUp());
        const auto* test = testing::UnitTest::GetInstance()->current_test_info();
        folder = std::filesystem::path(testing::TempDir()) /
                 (std::string("lumin_vulkan_textures_") + test->name());
        std::filesystem::create_directories(folder);
        opengl_device = &Rhi::current_device();
        reference = std::make_unique<Rhi::SceneTextures>(registry);
        textures = std::make_unique<Rhi::SceneTextures>(own);
    }
    void TearDown() override {
        reference.reset();
        textures.reset();
        own.reset();
        std::error_code ignored;
        std::filesystem::remove_all(folder, ignored);
        RhiVulkanPass::TearDown();
    }

    // The same call on OpenGL and then on Vulkan.
    template<class Make>
    void on_both(const Make& make) {
        make(*reference);
        const Rhi::DeviceScope scope(*draws);
        make(*textures);
    }
    struct Contexts {
        RenderContext gl, vulkan;
    };
    std::unique_ptr<Contexts> contexts() const {
        auto result = std::make_unique<Contexts>();
        reference->populate_gbuffer(result->gl);
        reference->populate_lighting(result->gl);
        textures->populate_gbuffer(result->vulkan);
        textures->populate_lighting(result->vulkan);
        return result;
    }

    static GLint level_value(GLuint texture, GLint level, GLenum key) {
        GLint value = 0;
        glGetTextureLevelParameteriv(texture, level, key, &value);
        return value;
    }

    void expect_format(Rhi::TextureHandle gl_image,
                       Rhi::TextureHandle vk_image,
                       bool colour,
                       StaticStorage storage = StaticStorage::Rgba8) {
        const auto* image = draws->texture(vk_image);
        ASSERT_TRUE(image);
        expect_native(gl_name(gl_image), *image, colour, storage);
    }

    // Check native storage independently. A byte readback alone misses sRGB decoding,
    // and backend agreement alone would also accept the same mistake on both devices.
    static void expect_native(GLuint name,
                              const Diligent::ITexture& image,
                              bool colour,
                              StaticStorage storage) {
        expect_gl_format(name, image.GetDesc().MipLevels, colour, storage);
        expect_vk_format(image, colour, storage);
    }

    static void
    expect_gl_format(GLuint name, std::uint32_t levels, bool colour, StaticStorage storage) {
        ASSERT_TRUE(glIsTexture(name));
        const bool bc7 = storage == StaticStorage::Bc7;
        const bool bc5 = storage == StaticStorage::Bc5;
        const GLint expected =
            bc5   ? GL_COMPRESSED_RG_RGTC2
            : bc7 ? (colour ? GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM : GL_COMPRESSED_RGBA_BPTC_UNORM)
                  : (colour ? GL_SRGB8_ALPHA8 : GL_RGBA8);
        ASSERT_GT(levels, 0u);
        for (std::uint32_t mip = 0; mip < levels; ++mip) {
            EXPECT_EQ(level_value(name, static_cast<GLint>(mip), GL_TEXTURE_INTERNAL_FORMAT),
                      expected);
        }
    }

    static void
    expect_vk_format(const Diligent::ITexture& image, bool colour, StaticStorage storage) {
        const bool bc7 = storage == StaticStorage::Bc7;
        const bool bc5 = storage == StaticStorage::Bc5;
        const auto native =
            bc5   ? Diligent::TEX_FORMAT_BC5_UNORM
            : bc7 ? (colour ? Diligent::TEX_FORMAT_BC7_UNORM_SRGB : Diligent::TEX_FORMAT_BC7_UNORM)
                  : (colour ? Diligent::TEX_FORMAT_RGBA8_UNORM_SRGB
                            : Diligent::TEX_FORMAT_RGBA8_UNORM);
        EXPECT_EQ(image.GetDesc().Format, native);
    }

    // Large levels are compared in the first layers only.
    void expect_same_image(GLuint expected, Rhi::TextureHandle actual, int tolerance) {
        ASSERT_TRUE(glIsTexture(expected));
        auto* texture = draws->texture(actual);
        ASSERT_TRUE(texture);
        const auto& desc = texture->GetDesc();
        const auto layers = static_cast<std::uint32_t>(level_value(expected, 0, GL_TEXTURE_DEPTH));
        ASSERT_EQ(desc.Width, static_cast<unsigned>(level_value(expected, 0, GL_TEXTURE_WIDTH)));
        ASSERT_EQ(desc.Height, static_cast<unsigned>(level_value(expected, 0, GL_TEXTURE_HEIGHT)));
        ASSERT_EQ(desc.GetArraySize(), layers);
        for (std::uint32_t level = 0; level < desc.MipLevels; ++level) {
            const auto wide = std::max(desc.Width >> level, 1u);
            const auto high = std::max(desc.Height >> level, 1u);
            ASSERT_EQ(wide,
                      static_cast<unsigned>(
                          level_value(expected, static_cast<GLint>(level), GL_TEXTURE_WIDTH)));
            for (std::uint32_t layer = 0; layer < (wide > 64 ? std::min(layers, 2u) : layers);
                 ++layer) {
                Plane want(std::size_t{wide} * high);
                glGetTextureSubImage(expected,
                                     static_cast<GLint>(level),
                                     0,
                                     0,
                                     static_cast<GLint>(layer),
                                     static_cast<GLsizei>(wide),
                                     static_cast<GLsizei>(high),
                                     1,
                                     GL_RGBA,
                                     GL_UNSIGNED_BYTE,
                                     static_cast<GLsizei>(want.size() * sizeof(Texel)),
                                     want.data());
                const auto got = vulkan->read(*texture, sizeof(Texel), level, layer);
                const auto bytes = std::as_bytes(std::span(want));
                ASSERT_EQ(got.size(), bytes.size());
                // What was uploaded must be exact.
                const int allowed = level ? tolerance : 0;
                for (std::size_t i = 0; i < got.size(); ++i)
                    ASSERT_LE(
                        std::abs(std::to_integer<int>(got[i]) - std::to_integer<int>(bytes[i])),
                        allowed)
                        << "level " << level << " layer " << layer << " x " << i / 4 % wide << " y "
                        << i / 4 / wide << " channel " << i % 4;
            }
        }
    }
    GLuint gl_name(Rhi::TextureHandle handle) const {
        return Resources::name(registry, handle);
    }
    void expect_same_accounts() const {
        EXPECT_EQ(textures->texture_count(), reference->texture_count());
        EXPECT_EQ(textures->static_model_texture_bytes(), reference->static_model_texture_bytes());
        EXPECT_EQ(textures->model_page_bytes(), reference->model_page_bytes());
    }

    // Draws one image across the target on both devices, at its own size and smaller. At a
    // grazing angle a texel covers eight times as much of the image one way as the other.
    void expect_same_picture(Rhi::TextureHandle expected,
                             Rhi::TextureHandle actual,
                             bool flat = false,
                             std::string_view grazing = {}) {
        const auto path = folder / (!grazing.empty() ? "grazing.frag"
                                    : flat           ? "flat.frag"
                                                     : "page.frag");
        std::ofstream(path, std::ios::trunc)
            << R"(#version 450 core
in vec2 TexCoords;
layout(location = 0) out vec4 color;
layout(binding = 0) uniform )"
            << (flat ? "sampler2D" : "sampler2DArray") << R"( u_page;
void main() {
    )" << (flat ? "vec2 at = vec2" : "vec3 at = vec3")
            << R"((vec3(TexCoords * vec2(2.5, 1.5) - 0.4, 0.0));
    )"
            << (grazing.empty() ? "color = gl_FragCoord.x < 8.0 ? texture(u_page, at)"
                                  " : textureLod(u_page, at, 1.5);"
                                : "at.xy = gl_FragCoord.xy * vec2(1, 8) / vec2(textureSize(u_page, "
                                  "0).xy);\n    ")
            << grazing << "\n}\n";
        const std::string root = LUMINUMBRA_SOURCE_ROOT;
        Shader shader((root + "/res/shaders/ssao.vert").c_str(), path.string().c_str());
        ASSERT_TRUE(shader.IsValid());
        ExpectedLayout layout;
        layout.pass_name = "page";
        layout.samplers = {
            {"u_page", flat ? SamplerType::Sampler2D : SamplerType::Sampler2DArray, 0}};
        ASSERT_TRUE(shader.ValidateLayout(layout));
        ASSERT_NO_FATAL_FAILURE(add(shader));
        if (!target)
            shown = output("page");
        const auto draw = [&](Rhi::CommandEncoder& device,
                              RenderResourceRegistry& resources,
                              Rhi::TextureHandle page) {
            const Rhi::SampledTexture inputs[] = {
                {"u_page", page, flat ? Rhi::ViewDimension::Image2D : Rhi::ViewDimension::Array2D}};
            return device.draw_fullscreen({.program = shader.handle(),
                                           .resources = resources,
                                           .target = shown,
                                           .width = width,
                                           .height = height,
                                           .geometry = quad,
                                           .state = Rhi::ClearColor{.set_viewport = true},
                                           .binding_exit = Rhi::BindingExit::Unbind,
                                           .textures = inputs});
        };
        ASSERT_TRUE(draw(Rhi::current_device().graphics(), registry, expected));
        ASSERT_TRUE(draw(draws->graphics(), registry, actual)) << draws->last_refusal();
        const auto pixels = gl_pixels();
        expect_vertical_detail(pixels, "page");
        expect_near(vulkan_pixels(*drawn), pixels, 2, "page");
    }

    void expect_same_sharpness(std::string_view sample) {
        for (const auto* plate : {kTerrainLayers[0].albedo, kTerrainLayers[0].normal})
            write_plate(folder / plate, 1024, 2, 3);
        write_plate(folder / "skin.ltex", 256, 2, 5);
        on_both([&](auto& images) {
            int albedo = -1, normal = -1;
            images.init_terrain_textures(folder, 0);
            images.init_skinned_texture_array();
            EXPECT_TRUE(images.load_skinned_texture_set(
                folder / "skin.ltex", folder / "skin.ltex", albedo, normal));
        });
        const auto both = contexts();
        for (const auto image : {&RenderContext::terrain_textures,
                                 &RenderContext::terrain_normals,
                                 &RenderContext::skinned_textures,
                                 &RenderContext::skinned_normals}) {
            SCOPED_TRACE(image == &RenderContext::skinned_textures);
            ASSERT_NO_FATAL_FAILURE(
                expect_same_picture(both->gl.*image, both->vulkan.*image, false, sample));
        }
    }

    std::filesystem::path folder;
    RenderResourceRegistry own; // For Vulkan. The fixture has the one for OpenGL.
    std::unique_ptr<Rhi::SceneTextures> reference, textures;
    Rhi::TargetHandle shown;
    Rhi::Device* opengl_device = nullptr;
};

TEST_F(RhiVulkanSceneTexture, LoadsTerrainAndReplacesItAtHalfSize) {
    for (std::size_t layer : {0u, 1u}) {
        const auto& plates = kTerrainLayers[layer];
        const auto seed = static_cast<unsigned>(layer * 10);
        write_plate(folder / plates.albedo, 1024, 2, seed + 1);
        write_plate(folder / plates.normal, 1024, 2, seed + 4);
        write_plate(folder / plates.roughness, 1024, 2, seed + 7);
    }
    for (const unsigned first_mip : {0u, 1u}) {
        SCOPED_TRACE(first_mip);
        on_both([&](auto& images) { images.init_terrain_textures(folder, first_mip); });
        const auto both = contexts();
        EXPECT_TRUE(textures->has_terrain());
        EXPECT_EQ(textures->terrain_fallback_layers(), kTerrainLayers.size() - 2);
        EXPECT_EQ(both->vulkan.terrain_roughness_valid, 0);
        for (const auto image : {&RenderContext::terrain_textures,
                                 &RenderContext::terrain_normals,
                                 &RenderContext::terrain_roughness}) {
            expect_format(
                both->gl.*image, both->vulkan.*image, image == &RenderContext::terrain_textures);
            ASSERT_NO_FATAL_FAILURE(
                expect_same_image(gl_name(both->gl.*image), both->vulkan.*image, 2));
        }
        const auto& means = textures->terrain_layer_means();
        const auto& expected = reference->terrain_layer_means();
        ASSERT_EQ(means.size(), kTerrainLayers.size());
        ASSERT_EQ(expected.size(), means.size());
        for (std::size_t i = 0; i < means.size(); ++i)
            for (int channel = 0; channel < 4; ++channel)
                EXPECT_NEAR(means[i][channel], expected[i][channel], .02f) << i;
        EXPECT_EQ(own.allocated_bytes(), registry.tracked_texture_bytes());
        expect_same_accounts();
    }
    // Every plate at hand: the arrays then have real roughness.
    for (const auto& plates : kTerrainLayers)
        for (const auto* plate : {plates.albedo, plates.normal, plates.roughness})
            if (!std::filesystem::exists(folder / plate))
                write_plate(folder / plate, 1024, 2, 3);
    on_both([&](auto& images) { images.init_terrain_textures(folder, 1); });
    EXPECT_EQ(textures->terrain_fallback_layers(), 0u);
    EXPECT_EQ(contexts()->vulkan.terrain_roughness_valid, 1);
    const auto old = contexts()->vulkan.terrain_textures;
    textures->destroy();
    EXPECT_FALSE(own.valid(old));
    EXPECT_EQ(textures->texture_count(), 0u);
    EXPECT_EQ(own.allocated_bytes(), 0u);
}

TEST_F(RhiVulkanSceneTexture, LoadsSkinnedSetsAndKeepsWhatCannotBeReplaced) {
    write_plate(folder / "color.ltex", 256, 2, 5);
    write_plate(folder / "normal.ltex", 256, 2, 9);
    write_plate(folder / "small.ltex", 64, 1, 9);
    const auto same = [&] {
        const auto both = contexts();
        EXPECT_EQ(both->vulkan.skinned_albedo_layer, 0);
        EXPECT_EQ(both->vulkan.skinned_normal_layer, 0);
        expect_format(both->gl.skinned_textures, both->vulkan.skinned_textures, true);
        expect_format(both->gl.skinned_normals, both->vulkan.skinned_normals, false);
        expect_same_image(gl_name(both->gl.skinned_normals), both->vulkan.skinned_normals, 0);
        expect_same_image(gl_name(both->gl.skinned_textures), both->vulkan.skinned_textures, 2);
    };
    EXPECT_EQ(textures->skinned_albedo_layer(), -1);
    // The texture budget counts one set for each animal model, on either backend.
    on_both([](auto& images) {
        images.init_skinned_texture_array(3);
        EXPECT_EQ(images.skinned_set_count(), 3u);
        images.init_skinned_texture_array();
        EXPECT_EQ(images.skinned_set_count(), 1u);
    });
    ASSERT_NO_FATAL_FAILURE(same());
    on_both([&](auto& images) {
        int albedo = -1, normal = -1;
        EXPECT_TRUE(images.load_skinned_texture_set(
            folder / "color.ltex", folder / "normal.ltex", albedo, normal));
        EXPECT_EQ(albedo, 0);
        EXPECT_EQ(normal, 0);
    });
    ASSERT_NO_FATAL_FAILURE(same());
    on_both([&](auto& images) {
        int albedo = -1, normal = -1;
        EXPECT_FALSE(images.load_skinned_texture_set(folder / "small.ltex", {}, albedo, normal));
    });
    ASSERT_NO_FATAL_FAILURE(same());
    on_both([&](auto& images) {
        EXPECT_TRUE(
            images.load_skinned_texture_sets({{folder / "color.ltex", folder / "normal.ltex"},
                                              {folder / "normal.ltex", folder / "color.ltex"}}));
    });
    ASSERT_NO_FATAL_FAILURE(same());
}

TEST_F(RhiVulkanSceneTexture, SamplesLinearNormalAndItsVectorMip) {
    // Opposing X slopes should give a unit +Z normal, even with unequal alpha.
    constexpr auto tilted = std::to_array<unsigned char>({204, 128, 230, 255});
    Plane slopes(256 * 256, tilted);
    for (std::size_t i = 1; i < slopes.size(); i += 2) {
        slopes[i] = {51, 127, 230, 0};
    }
    const auto path = folder / "slopes.ltex";
    write_plate(path, 256, 1, 0, slopes);
    on_both(
        [&](auto& images) { ASSERT_TRUE(images.load_skinned_texture_sets({{path, path, {}}})); });
    const auto both = contexts();
    expect_format(both->gl.skinned_normals, both->vulkan.skinned_normals, false);
    ASSERT_NO_FATAL_FAILURE(
        expect_same_picture(both->gl.skinned_normals,
                            both->vulkan.skinned_normals,
                            false,
                            "color = textureLod(u_page, vec3(vec2(0.5 / 256.0), 0.0), "
                            "gl_FragCoord.x < 8.0 ? 0.0 : 8.0); "
                            "if (gl_FragCoord.x < 1.0) { color.a = TexCoords.y; }"));
    constexpr auto flat = std::to_array<unsigned char>({128, 128, 255, 128});
    for (const auto& pixels : {gl_pixels(), vulkan_pixels(*drawn)}) {
        for (std::size_t i = 0; i < pixels.size(); i += 4) {
            const auto& want = i / 4 % width < 8 ? tilted : flat;
            const std::size_t channels = (i / 4) % width == 0 ? 3 : 4;
            for (std::size_t c = 0; c < channels; ++c) {
                EXPECT_NEAR(pixels[i + c], want[c], 1) << i << " channel " << c;
            }
        }
    }
}

TEST_F(RhiVulkanSceneTexture, StaysAsSharpAtGrazingAngles) {
    expect_same_sharpness("color = texture(u_page, at);");
}

// The ground is read this way. Mesa's software Vulkan driver ignores anisotropic filtering
// for such reads and its OpenGL driver does not, so only a graphics card gets the angle.
TEST_F(RhiVulkanSceneTexture, StaysAsSharpWithExplicitGradients) {
    const bool software = vulkan->device().GetAdapterInfo().Type == Diligent::ADAPTER_TYPE_SOFTWARE;
    expect_same_sharpness(
        software ? "at.y /= 8; color = textureGrad(u_page, at, dFdx(at.xy), dFdy(at.xy));"
                 : "color = textureGrad(u_page, at, dFdx(at.xy), dFdy(at.xy));");
}

TEST_F(RhiVulkanSceneTexture, KeepsTheAuthoredLevelsOfModels) {
    on_both([](auto& images) { images.init_static_model_texture_array(); });
    const auto same = [&] {
        const auto expected = std::to_array(
            {reference->model_albedo(), reference->model_normal(), reference->model_surface()});
        const std::array actual{
            textures->model_albedo(), textures->model_normal(), textures->model_surface()};
        for (std::size_t map = 0; map < actual.size(); ++map) {
            SCOPED_TRACE(map);
            expect_format(expected[map], actual[map], map == 0);
            ASSERT_NO_FATAL_FAILURE(expect_same_image(gl_name(expected[map]), actual[map], 0));
        }
        expect_same_accounts();
    };
    ASSERT_NO_FATAL_FAILURE(same());
    for (const unsigned seed : {1u, 2u, 3u})
        write_plate(folder / (std::to_string(seed) + ".ltex"), 512, 10, seed * 20);
    write_plate(folder / "short.ltex", 512, 2, 1);
    on_both([&](auto& images) {
        int albedo = -1, normal = -1;
        EXPECT_FALSE(images.load_static_model_texture_set(
            folder / "1.ltex", folder / "2.ltex", folder / "short.ltex", albedo, normal));
        for (int layer = 0; layer < 4; ++layer) {
            EXPECT_TRUE(images.load_static_model_texture_set(
                folder / "1.ltex", folder / "2.ltex", folder / "3.ltex", albedo, normal));
            EXPECT_EQ(albedo, layer);
            EXPECT_EQ(normal, layer);
        }
        EXPECT_FALSE(images.load_static_model_texture_set(
            folder / "1.ltex", folder / "2.ltex", folder / "3.ltex", albedo, normal))
            << "all layers are taken";
    });
    ASSERT_NO_FATAL_FAILURE(same());
}

// Any sixteen bytes are a BC7 block when a bit of the first one is set.
StaticTexture page_map(StaticStorage storage, StaticEncoding encoding, unsigned seed) {
    StaticTexture map;
    map.storage = storage;
    map.encoding = encoding;
    for (std::uint32_t side = 16; side; side /= 2) {
        std::vector<std::uint8_t> data;
        if (storage == StaticStorage::Bc7) {
            const auto blocks = std::max(side / 4, 1u);
            for (std::uint32_t i = 0; i < blocks * blocks * 16; ++i)
                data.push_back(i % 16 ? static_cast<std::uint8_t>(i * 73 + i / 16 * 41 + seed * 29)
                                      : std::uint8_t{0x40});
        } else {
            for (const auto& texel : plane(side, seed))
                data.insert(data.end(), texel.begin(), texel.end());
        }
        map.mips.push_back({side, side, std::move(data)});
    }
    return map;
}

TEST_F(RhiVulkanSceneTexture, StaticKitFormatsFollowMapRole) {
    namespace Kit = Luminumbra::Kit;
    const auto directory = std::filesystem::path(KIT_FIXTURE_DIR) / "moving_model";
    const Rhi::Gl::TextureUnpack unpack;
    for (const auto kind : {Kit::MapKind::Color, Kit::MapKind::Normal, Kit::MapKind::Orm}) {
        const bool colour = kind == Kit::MapKind::Color;
        const bool normal = kind == Kit::MapKind::Normal;
        const auto file = directory / (colour ? "color.ktx2" : normal ? "normal.ktx2" : "orm.ktx2");
        std::ifstream input(file, std::ios::binary);
        ASSERT_TRUE(input);
        const std::vector<std::uint8_t> payload{std::istreambuf_iterator<char>(input), {}};
        for (const bool blocks : {false, true}) {
            if (blocks && !vulkan->snapshot().adapter.block_compression) {
                continue;
            }
            const auto map = Kit::Transcode(payload, kind, {.bc5 = blocks, .bc7 = blocks});
            const auto storage = !blocks  ? StaticStorage::Rgba8
                                 : normal ? StaticStorage::Bc5
                                          : StaticStorage::Bc7;
            ASSERT_EQ(map.storage, storage);
            ASSERT_EQ(map.encoding, colour ? StaticEncoding::Srgb : StaticEncoding::Linear);
            GLuint name = 0;
            ASSERT_TRUE(Rhi::Gl::UploadSampledTexture(map, {}, name, "kit"));
            names.push_back(name);
            const auto image = Vk::static_image(vulkan->device(), map, 0);
            ASSERT_TRUE(image);
            expect_native(name, *image, colour, storage);
        }
    }
}

TEST(AtlasNormals, FiltersAcrossOctahedralFolds) {
    // All four codes point to the same pole. Their average code points the other way.
    constexpr auto corners_rgba = std::to_array<std::uint8_t>(
        {0, 0, 64, 100, 255, 0, 64, 100, 0, 255, 64, 100, 255, 255, 64, 100});
    const auto map = Luminumbra::Kit::EncodeAtlas(corners_rgba, 2, 2, {255, 255, 255, 255});
    const auto sample = Luminumbra::Kit::LastTexel(map);
    EXPECT_GT(sample[0], 250);
    EXPECT_GT(sample[1], 250);
    EXPECT_NEAR(sample[2], 64, 2);
    EXPECT_NEAR(sample[3], 100, 2);
}

TEST_F(RhiVulkanSceneTexture, DrawsModelPagesOfBothKinds) {
    for (const auto storage : {StaticStorage::Rgba8, StaticStorage::Bc7}) {
        SCOPED_TRACE(static_cast<int>(storage));
        if (storage == StaticStorage::Bc7 && !vulkan->snapshot().adapter.block_compression)
            GTEST_SKIP() << "this device has no block compression";
        const std::array maps{page_map(storage, StaticEncoding::Srgb, 1),
                              page_map(storage, StaticEncoding::Linear, 2),
                              page_map(storage, StaticEncoding::Linear, 3)};
        std::vector<Rhi::SceneTextures::ModelPage> pages;
        on_both([&](auto& images) { pages.push_back(images.upload_model_page(maps)); });
        EXPECT_NEAR(pages[1].roughness, pages[0].roughness, 1e-5f);
        std::vector<Rhi::SceneTextures::CoverArrays> covers;
        on_both([&](auto& images) {
            covers.push_back(images.upload_cover_pages(std::span(&maps, 1)));
        });
        for (std::size_t map = 0; map < maps.size(); ++map) {
            SCOPED_TRACE(map);
            expect_format(pages[0].maps[map], pages[1].maps[map], map == 0, storage);
            expect_format(covers[0].maps[map], covers[1].maps[map], map == 0, storage);
            ASSERT_NO_FATAL_FAILURE(expect_same_picture(pages[0].maps[map], pages[1].maps[map]));
            ASSERT_NO_FATAL_FAILURE(expect_same_picture(covers[0].maps[map], covers[1].maps[map]));
        }
        expect_same_accounts();
        on_both([](auto& images) {
            images.release_model_pages();
            images.release_cover_pages();
        });
        EXPECT_FALSE(own.valid(pages[1].maps[0]));
        EXPECT_FALSE(draws->texture(pages[1].maps[0]));
        EXPECT_EQ(textures->model_page_bytes(), 0u);
    }
    auto wrong = std::array{page_map(StaticStorage::Rgba8, StaticEncoding::Linear, 1),
                            page_map(StaticStorage::Rgba8, StaticEncoding::Linear, 2),
                            page_map(StaticStorage::Rgba8, StaticEncoding::Linear, 3)};
    on_both([&](auto& images) {
        EXPECT_THROW((void)images.upload_model_page(wrong), std::invalid_argument);
    });
}

// The packed pictures of distant trees, from the first level or without the largest one.
TEST_F(RhiVulkanSceneTexture, KeepsTheAtlasOfDistantTrees) {
    if (!vulkan->snapshot().adapter.block_compression)
        GTEST_SKIP() << "this device has no block compression";
    TreeAtlasBake bake;
    bake.albedo = page_map(StaticStorage::Bc7, StaticEncoding::Linear, 5);
    bake.normal = page_map(StaticStorage::Bc7, StaticEncoding::Linear, 6);
    bake.coverage.state = ImpostorCoverageState::Accepted;
    bake.grid = 4;
    bake.radius = 2;
    for (const unsigned first : {0u, 1u}) {
        SCOPED_TRACE(first);
        const unsigned side = 16 >> first;
        auto expected = bake.upload(first);
        ASSERT_TRUE(expected.drawable()) << expected.error;
        auto opengl = expected.adopt(registry, side);
        const Rhi::DeviceScope scope(*draws);
        auto uploaded = bake.upload(first);
        ASSERT_TRUE(uploaded.drawable()) << uploaded.error;
        EXPECT_FALSE(uploaded.albedoTex || uploaded.normalTex);
        const auto albedo = uploaded.albedoImage;
        auto trees = uploaded.adopt(own, side);
        EXPECT_EQ(trees.albedo, albedo);
        EXPECT_FALSE(uploaded.drawable()) << "the registry has the images now";
        EXPECT_EQ(own.allocated_bytes(), 2 * TreeAtlasBytes(side));
        {
            const Rhi::DeviceScope back(*opengl_device);
            expect_format(opengl.albedo, trees.albedo, false, StaticStorage::Bc7);
            expect_format(opengl.normal, trees.normal, false, StaticStorage::Bc7);
            ASSERT_NO_FATAL_FAILURE(expect_same_picture(opengl.albedo, trees.albedo, true));
            ASSERT_NO_FATAL_FAILURE(expect_same_picture(opengl.normal, trees.normal, true));
        }
        // A second set under the same names goes away and leaves the first alone.
        auto second = bake.upload(first);
        const auto spare = second.normalImage;
        EXPECT_THROW((void)second.adopt(own, side), std::logic_error);
        EXPECT_FALSE(draws->texture(spare));
        EXPECT_TRUE(own.valid(trees.normal));
        auto wrong = bake.upload(first);
        EXPECT_THROW((void)wrong.adopt(own, side * 2, "other"), std::invalid_argument);
        trees.retire(own);
        EXPECT_FALSE(draws->texture(albedo));
        EXPECT_EQ(own.allocated_bytes(), 0u);
        opengl.retire(registry);
    }
}

TEST_F(RhiVulkanSceneTexture, KeepsMaterialsAndFields) {
    Rhi::SceneTextures::MaterialTextureLut materials;
    materials.texture_layer[6] = 3;
    materials.normal_layer[6] = 2;
    materials.tiling[6] = 16.f;
    materials.metallic_set[6] = materials.roughness_set[6] = true;
    materials.metallic[6] = .25f;
    materials.roughness[6] = .7f;
    materials.emissive_intensity[6] = 2.3f;
    materials.albedo_tint[6] = {.21f, 1.f, .77f};
    for (int round = 0; round < 2; ++round) {
        on_both([&](auto& images) { images.init_material_lut(materials); });
        const auto both = contexts();
        EXPECT_TRUE(textures->has_material_lut());
        // The driver may round a half either way.
        std::array<unsigned char, 256 * 4 * 4> want{};
        glGetTextureImage(gl_name(both->gl.material_lut),
                          0,
                          GL_RGBA,
                          GL_UNSIGNED_BYTE,
                          sizeof(want),
                          want.data());
        expect_format(both->gl.material_lut, both->vulkan.material_lut, false);
        auto* lut = draws->texture(both->vulkan.material_lut);
        ASSERT_TRUE(lut);
        const auto got = vulkan->read(*lut, 4);
        ASSERT_EQ(got.size(), want.size());
        for (std::size_t i = 0; i < got.size(); ++i)
            ASSERT_LE(std::abs(std::to_integer<int>(got[i]) - int(want[i])), 1) << i;
        materials.roughness[6] = .2f; // The next round replaces the values in place.
    }

    constexpr auto energy = std::to_array<float>({1.f, .25f, .5f, .75f});
    constexpr auto polarity = std::to_array<float>({1.f, -.75f, .25f, -1.f});
    const auto field = [&] {
        auto* image = draws->texture(contexts()->vulkan.aether_field);
        EXPECT_TRUE(image);
        const auto channels = contexts()->vulkan.aether_polarity_active ? 2u : 1u;
        const auto raw =
            image ? vulkan->read(*image, channels * sizeof(float)) : std::vector<std::byte>{};
        std::vector<float> values(raw.size() / sizeof(float));
        std::memcpy(values.data(), raw.data(), values.size() * sizeof(float));
        return values;
    };
    on_both([&](auto& images) { images.update_aether_field(energy, {-1, -2}, 2, 2.f); });
    EXPECT_TRUE(contexts()->vulkan.aether_active);
    EXPECT_EQ(field(), std::vector<float>(energy.begin(), energy.end()));
    on_both(
        [&](auto& images) { images.update_aether_field_dual(energy, polarity, {-1, -2}, 2, 2.f); });
    EXPECT_EQ(field(), (std::vector<float>{1.f, 1.f, .25f, -.75f, .5f, .25f, .75f, -1.f}));
    on_both([&](auto& images) { images.update_aether_field_dual(energy, {}, {-1, -2}, 2, 2.f); });
    EXPECT_FALSE(contexts()->vulkan.aether_active);
    expect_same_accounts();
}

// A model with textures of its own size gets the same picture on both devices.
TEST_F(RhiVulkanSceneTexture, GrowsThePagesOfMovingModels) {
    const std::filesystem::path made = std::filesystem::path(KIT_FIXTURE_DIR) / "moving_model";
    const auto support = Rhi::Gl::KitTextureSupport();
    const bool blocks = vulkan->snapshot().adapter.block_compression;
    write_plate(folder / "color.ltex", 512, 10, 5);
    write_plate(folder / "small.ltex", 256, 9, 5);
    on_both([&](auto& images) {
        images.skinned_pages().configure({4096, 64 * kTextureMiB});
        EXPECT_TRUE(images.load_skinned_texture_sets(
            {{made / "color.ktx2", made / "normal.ktx2", made / "orm.ktx2"},
             {folder / "color.ltex", folder / "color.ltex", folder / "color.ltex"},
             {folder / "small.ltex", {}, {}}}));
        EXPECT_EQ(images.skinned_set_layer(2), 0);
    });
    const auto same = [&](std::uint32_t side) {
        for (const std::uint32_t set : {0u, 1u}) {
            const auto* want = reference->skinned_pages().view(set);
            const auto* got = textures->skinned_pages().view(set);
            ASSERT_TRUE(want && got);
            EXPECT_EQ(want->side, side);
            EXPECT_EQ(got->side, side);
            for (std::size_t map = 0; map < 3; ++map) {
                SCOPED_TRACE(map);
                ASSERT_TRUE(want->maps[map] && got->maps[map]);
                const auto storage = [&](bool compressed) {
                    if (set != 0 || !compressed) {
                        return StaticStorage::Rgba8;
                    }
                    return map == 1 ? StaticStorage::Bc5 : StaticStorage::Bc7;
                };
                const auto* image = draws->texture(got->maps[map]);
                ASSERT_TRUE(image);
                const auto gl_format = storage(map == 1 ? support.bc5 : support.bc7);
                expect_vk_format(*image, map == 0, storage(blocks));
                expect_gl_format(
                    gl_name(want->maps[map]), image->GetDesc().MipLevels, map == 0, gl_format);
                // Raw BC5 reads zero for blue. The RGBA fallback already rebuilt Z.
                if (gl_format == storage(blocks)) {
                    ASSERT_NO_FATAL_FAILURE(expect_same_picture(want->maps[map], got->maps[map]));
                }
            }
        }
        if (blocks == support.bc5 && blocks == support.bc7) {
            EXPECT_EQ(textures->skinned_pages().bytes(), reference->skinned_pages().bytes());
        }
    };
    ASSERT_NO_FATAL_FAILURE(same(128));
    on_both([&](auto& images) {
        for (int frame = 0; frame < 20; ++frame) {
            for (const std::uint32_t set : {0u, 1u})
                images.skinned_pages().request(set, 1000);
            images.skinned_pages().update();
        }
    });
    ASSERT_NO_FATAL_FAILURE(same(512));
    on_both([&](auto& images) {
        EXPECT_FALSE(images.load_skinned_texture_sets({{folder / "missing.ltex", {}, {}}}));
        EXPECT_EQ(images.skinned_errors().size(), 1u);
        EXPECT_EQ(images.skinned_pages().bytes(), 0u);
    });
    const auto both = contexts();
    expect_same_image(gl_name(both->gl.skinned_textures), both->vulkan.skinned_textures, 2);
}

TEST_F(RhiVulkanSceneTexture, PlacesTheGroundUntilItIsReleased) {
    using Luminumbra::Rendering::GroundPatch;
    using Rhi::ViewDimension;
    constexpr auto unit = Rhi::SceneTextures::kGroundPatchUnit;
    // A format conversion can preserve the apparent height but erase bank depth.
    const std::vector<glm::vec4> ground{{.1f, .2f, .3f, GroundPatch::BankHeight(4, 4.25f)},
                                        {.5f, .6f, .7f, GroundPatch::BankHeight(8, 7.75f)},
                                        {1, 0, 1, GroundPatch::BankHeight(0, 0)},
                                        {0, 0, 0, GroundPatch::unknown}};
    {
        const Rhi::DeviceScope scope(*draws);
        EXPECT_FALSE(textures->upload_ground_patch(ground, 3));
        ASSERT_TRUE(textures->upload_ground_patch(ground, 2));
        textures->bind_ground_patch();
    }
    EXPECT_TRUE(textures->has_ground_patch());
    auto* view = draws->images().placed(unit, ViewDimension::Image2D);
    ASSERT_TRUE(view);
    const auto raw = vulkan->read(*view->GetTexture(), sizeof(glm::vec4));
    ASSERT_EQ(raw.size(), std::as_bytes(std::span(ground)).size());
    EXPECT_TRUE(std::ranges::equal(raw, std::as_bytes(std::span(ground))));
    EXPECT_FALSE(draws->images().placed(unit, ViewDimension::Array2D)) << "another kind of image";
    EXPECT_FALSE(draws->images().placed(unit + 1, ViewDimension::Image2D));
    textures->destroy();
    EXPECT_FALSE(textures->has_ground_patch());
    EXPECT_FALSE(draws->images().placed(unit, ViewDimension::Image2D));
}

TEST_F(RhiVulkanSceneTexture, MakesNothingOnALostDevice) {
    vulkan->lose("removed by the test");
    const Rhi::DeviceScope scope(*draws);
    textures->init_skinned_texture_array();
    EXPECT_EQ(textures->skinned_albedo_layer(), -1);
    textures->init_static_model_texture_array();
    EXPECT_EQ(textures->upload_static_model_layer({}), -1);
    EXPECT_FALSE(textures->upload_ground_patch(std::vector<glm::vec4>(4), 2));
    constexpr std::array<float, 1> energy{1};
    textures->update_aether_field(energy, {}, 1, 1.f);
    const std::array maps{page_map(StaticStorage::Rgba8, StaticEncoding::Srgb, 1),
                          page_map(StaticStorage::Rgba8, StaticEncoding::Linear, 2),
                          page_map(StaticStorage::Rgba8, StaticEncoding::Linear, 3)};
    EXPECT_THROW((void)textures->upload_model_page(maps), std::runtime_error);
    textures->release_model_pages();
    EXPECT_EQ(textures->texture_count(), 0u);
    EXPECT_EQ(own.allocated_bytes(), 0u);
}
} // namespace
} // namespace VulkanTest
