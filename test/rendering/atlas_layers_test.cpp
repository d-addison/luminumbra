#include "app/FrameAudioState.h"
#include "atlas_fixture.h"
#include "foliage_rebuild_fixture.h"
#include "luminumbra_common/world/BiomeTable.h"
#include "luminumbra_common/world/MaterialRegistry.h"
#include "rendering/Shader.h"
#include "rendering/TerrainLayers.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>

namespace AtlasTest {
namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using Json = nlohmann::json;

Json Materials() {
    return Json::parse(ReadAtlasFile(root / "data/common/materials.json")).at("materials");
}

const Json& Named(const Json& rows, const std::string& name) {
    const auto it = std::find_if(
        rows.begin(), rows.end(), [&](const auto& row) { return row.at("name") == name; });
    if (it == rows.end())
        throw std::runtime_error("missing material " + name);
    return *it;
}

glm::vec4 TextureRow(const Json& row) {
    return TerrainTextureRow(row.at("texture_layer").get<int>(),
                             row.at("normal_layer").get<int>(),
                             row.at("tiling").get<float>());
}

enum class LayerCheck {
    Match,
    Identity,
    Density
};

LayerCheck
CheckLayer(const Json& material, const Json& expected, const World::MaterialRegistry& registry) {
    const auto id = registry.Resolve(expected.at("name").get<std::string>());
    if (!id.has_value() || *id != expected.at("byte") || *id != material.at("id") ||
        material.at("texture_layer") != expected.at("texture") ||
        material.at("normal_layer") != expected.at("normal"))
        return LayerCheck::Identity;
    // Include the actual UNORM8 quantization between the CPU and shader.
    const auto repeat = std::round(TextureRow(material).b * 255.0f) * (64.0f / 255.0f);
    const float target = expected.at("texels_per_m").get<float>();
    if (material.at("tiling") != expected.at("repeat_m") || !(repeat > 0 && target > 0) ||
        std::abs(kTerrainTextureResolution / repeat / target - 1) > 0.05f)
        return LayerCheck::Density;
    return LayerCheck::Match;
}

TEST(AtlasLayers, RegistryAndContactAgreeForEverySurfaceRole) {
    using Client::App::FrameAudioState;
    const auto materials = Materials();
    const auto reference =
        Json::parse(ReadAtlasFile(root / "test/fixtures/world_content/terrain_layers.json"));
    ASSERT_EQ(reference.at("schema"), "luminumbra.terrain_layer.v1");
    ASSERT_EQ(reference.at("normal_convention"), "tangent_opengl");
    const auto& layers = reference.at("layers");
    ASSERT_EQ(layers.size(), kTerrainLayers.size());
    const World::MaterialRegistry registry;
    auto soil = Named(materials, "Soil"), grass = Named(materials, "Grass");
    std::swap(soil.at("id"), grass.at("id"));
    for (const auto& row : {soil, grass})
        EXPECT_EQ(CheckLayer(row, Named(layers, row.at("name")), registry), LayerCheck::Identity);
    auto scaled = Named(materials, "Sand");
    scaled.at("tiling") = scaled.at("tiling").get<float>() * 1.2f;
    EXPECT_EQ(CheckLayer(scaled, Named(layers, "Sand"), registry), LayerCheck::Density);

    const auto calibration =
        Json::parse(ReadAtlasFile(root / "data/common/albedo_calibration_reference.json"));
    const auto kit = Kit();
    const auto sounds = Sounds(kit);
    std::map<u8, std::string> by_id;
    for (const auto& layer : layers) {
        const auto name = layer.at("name").get<std::string>();
        SCOPED_TRACE(name);
        const auto& material = Named(materials, name);
        ASSERT_EQ(CheckLayer(material, layer, registry), LayerCheck::Match);
        const auto id = layer.at("byte").get<u8>();
        const auto part = layer.at("part").get<std::string>();
        ASSERT_TRUE(by_id.emplace(id, part).second);
        const auto& sound = sounds.at(part);
        EXPECT_EQ(sound.acousticClass, Client::App::AcousticClass::Contact);
        EXPECT_EQ(sound.soundId, layer.at("sound_id").get<std::string>());
        EXPECT_EQ(sound.event,
                  FrameAudioState::FootstepEvent(static_cast<MaterialType>(id), false));
        EXPECT_STREQ(FrameAudioState::FootstepEvent(static_cast<MaterialType>(id), true),
                     "footstep_water");
        const auto& assets = kTerrainLayers.at(layer.at("texture").get<std::size_t>());
        const auto plate = layer.at("plate").get<std::string>();
        const auto prefix = "data/textures/ground/" + plate + "/" + plate;
        EXPECT_EQ(prefix + "_albedo_1024.ltex", assets.albedo);
        EXPECT_EQ(prefix + "_normal_1024.ltex", assets.normal);
        EXPECT_EQ(prefix + "_roughness_1024.ltex", assets.roughness);
        EXPECT_EQ(layer.at("roughness"), material.at("roughness"));
        EXPECT_EQ(layer.at("linear_albedo"), material.at("base_color"));
        const auto& sample = Named(calibration.at("materials"), name);
        EXPECT_EQ(sample.at("measured_albedo_linear"), material.at("base_color"));
        const auto rgb = material.at("base_color").get<std::array<float, 3>>();
        const float luminance = rgb[0] * 0.2126f + rgb[1] * 0.7152f + rgb[2] * 0.0722f;
        const auto band = sample.at("reference_band_linear_lum").get<std::array<float, 2>>();
        EXPECT_GE(luminance, band.front());
        EXPECT_LE(luminance, band.back());
    }
    const auto atlas =
        World::BiomeTable::LoadWithRegistry(root / "data/common/atlas_biomes.json", registry);
    ASSERT_TRUE(atlas.ok());
    ASSERT_EQ(kit.biomes.size(), 9u);
    std::size_t slots = 0;
    for (const auto& biome : kit.biomes) {
        SCOPED_TRACE(biome.name);
        const auto& palette = atlas.palette_for(biome.id);
        for (const auto& [role, id] :
             std::map<std::string, u8>{{"top", palette.top},
                                       {"filler", palette.filler},
                                       {"depth", palette.depth},
                                       {"underwater", palette.underwater}}) {
            ASSERT_EQ(by_id.at(id), biome.surfaceParts.at(role)) << role;
            ++slots;
        }
    }
    EXPECT_EQ(slots, 36u);
}

struct Surface {
    glm::vec4 color{};
    glm::vec4 normal_material{};
};

glm::vec3 DecodeNormal(glm::vec4 packed) {
    const glm::vec2 xy = glm::vec2(packed) * 2.0f - 1.0f;
    glm::vec3 n(xy, 1.0f - std::abs(xy.x) - std::abs(xy.y));
    if (n.z < 0) {
        n.x = std::copysign(1.0f - std::abs(xy.y), xy.x);
        n.y = std::copysign(1.0f - std::abs(xy.x), xy.y);
    }
    return glm::normalize(n);
}

testing::AssertionResult Continuous(const Surface& a, const Surface& b) {
    const auto step = glm::abs(a.color - b.color);
    const float color = std::max({step.r, step.g, step.b, step.a});
    const float normal = glm::dot(DecodeNormal(a.normal_material), DecodeNormal(b.normal_material));
    const bool same =
        color <= 2.0f / 255.0f && normal >= 0.99f && a.normal_material.a == b.normal_material.a;
    return (same ? testing::AssertionSuccess() : testing::AssertionFailure())
           << "largest color step " << color * 255 << "/255, normal dot " << normal << ", material "
           << a.normal_material.a * 255 << " and " << b.normal_material.a * 255;
}

class AtlasLayerReadback : public FoliageTest::FoliageRebuildTest {
protected:
    GLuint fbo{}, vao{}, vbo{};
    std::array<GLuint, 6> images{};

    void TearDown() override {
        if (fbo) {
            glDeleteFramebuffers(1, &fbo);
            glDeleteVertexArrays(1, &vao);
            glDeleteBuffers(1, &vbo);
            glDeleteTextures(static_cast<GLsizei>(images.size()), images.data());
        }
        FoliageRebuildTest::TearDown();
    }

    void BindPlates() {
        constexpr int side = kTerrainTextureResolution;
        constexpr auto depth = static_cast<GLsizei>(kTerrainLayers.size());
        // Read mip zero of the reviewed RGBA8 LTEX v1 plates, just as the renderer uploads them.
        constexpr auto header = std::to_array<unsigned char>(
            {'L', 'T', 'E', 'X', 1, 0, 11, 0, 0, 4, 0, 0, 0, 4, 0, 0, 4});
        std::vector<unsigned char> data(side * side * 4);
        for (GLuint unit = 1; unit <= 3; ++unit) {
            glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &images[unit]);
            const auto image = images[unit];
            glTextureStorage3D(image, 1, unit == 1 ? GL_SRGB8_ALPHA8 : GL_RGBA8, side, side, depth);
            glTextureParameteri(image, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            for (int layer = 0; layer < depth; ++layer) {
                const auto& paths = kTerrainLayers.at(static_cast<std::size_t>(layer));
                const auto file = root / (unit == 1   ? paths.albedo
                                          : unit == 2 ? paths.normal
                                                      : paths.roughness);
                SCOPED_TRACE(file.string());
                std::ifstream in(file, std::ios::binary);
                auto bytes = header;
                ASSERT_TRUE(in.read(reinterpret_cast<char*>(bytes.data()),
                                    static_cast<std::streamsize>(bytes.size())));
                ASSERT_EQ(bytes, header);
                ASSERT_TRUE(in.read(reinterpret_cast<char*>(data.data()),
                                    static_cast<std::streamsize>(data.size())));
                glTextureSubImage3D(
                    image, 0, 0, 0, layer, side, side, 1, GL_RGBA, GL_UNSIGNED_BYTE, data.data());
            }
            glBindTextureUnit(unit, image);
        }
    }

    void Prepare(Shader& shader) {
        glCreateFramebuffers(1, &fbo);
        glCreateVertexArrays(1, &vao);
        glCreateBuffers(1, &vbo);
        glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(glm::vec3), nullptr);
        glCreateTextures(GL_TEXTURE_2D, 2, &images[4]);
        for (GLuint i = 0; i < 2; ++i) {
            glTextureStorage2D(images[4 + i], 1, GL_RGBA32F, 9, 9);
            glNamedFramebufferTexture(fbo, GL_COLOR_ATTACHMENT1 + i, images[4 + i], 0);
        }
        constexpr auto outputs =
            std::to_array<GLenum>({GL_NONE, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2});
        glNamedFramebufferDrawBuffers(fbo, 3, outputs.data());
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glReadBuffer(GL_COLOR_ATTACHMENT1);
        ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
        glViewport(0, 0, 9, 9);
        shader.use();
        shader.setMat4("view", glm::mat4(1));
        shader.setMat3("u_normalViewMatrix", glm::mat3(1));
        shader.setInt("u_useInstanceOrigin", 1);
        shader.setInt("u_terrainTextures", 1);
        shader.setInt("u_terrainNormals", 2);
        shader.setInt("u_terrainRoughness", 3);
        shader.setInt("u_terrainRoughnessValid", 1);
        shader.setInt("u_skinnedTextures", 1);
        shader.setFloat("u_farTileEdge", 32);
        shader.setFloat("u_farOuterRadius", 512);
        std::array<glm::vec4, 4 * 256> lut{};
        for (const auto& m : Materials()) {
            const auto id = m.at("id").get<std::size_t>();
            if (id < 1 || id > 5)
                continue;
            lut[id] = {m.value("metallic", 0.0f), m.at("roughness").get<float>(), 1, 0};
            lut[256 + id] = TextureRow(m);
            lut[512 + id].g = m.value("albedo_scale", 1.0f);
            const auto tint = m.value("albedo_tint", std::array<float, 3>{1, 1, 1});
            lut[768 + id] = {tint[0], tint[1], tint[2], 0};
        }
        glCreateTextures(GL_TEXTURE_2D, 1, &images[0]);
        glTextureStorage2D(images[0], 1, GL_RGBA8, 256, 4);
        glTextureSubImage2D(images[0], 0, 0, 0, 256, 4, GL_RGBA, GL_FLOAT, lut.data());
        glTextureParameteri(images[0], GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTextureParameteri(images[0], GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindTextureUnit(0, images[0]);
        BindPlates();
        ASSERT_EQ(glGetError(), GL_NO_ERROR);
    }
    // Hold the projected position fixed while changing the chunk-local encoding.
    // A shifted texture origin emulates a discontinuity without moving the probe.
    Surface
    Sample(Shader& shader, GLuint material, bool cliff, bool far, float origin, float shift = 0) {
        glm::mat4 projection(0);
        projection[0][0] = projection[cliff ? 1 : 2][1] = 8;
        projection[3] = {-256 * 8, 0, 0.5f, 1};
        shader.setMat4("projection", projection);
        shader.setInt("u_farWorldLadder", far ? 1 : 0);
        shader.setVec3("u_farRelativeOrigin", origin, 0, 0);
        shader.setVec3("u_farWorldOrigin", origin + shift, 0, 0);
        glVertexAttrib3f(3, origin, 0, 0);
        if (far)
            // As fetched from a far tile: position bytes in XY, the octahedral normal in ZW.
            glVertexAttrib4f(1, 0.5f, -0.5f, 0, cliff ? 1 : 0);
        else
            glVertexAttrib3f(1, 0, cliff ? 0 : 1, cliff ? 1 : 0);
        glVertexAttribI1ui(2, material);
        std::array<glm::vec3, 4> points{};
        for (std::size_t i = 0; i < points.size(); ++i) {
            auto& v = points[i];
            v.x = (256 - origin) + ((i & 1) ? 0.125f : -0.125f);
            v[cliff ? 1 : 2] = (i & 2) ? 0.125f : -0.125f;
            if (far)
                v *= glm::vec3(1024, 256, 1024);
        }
        glBufferData(GL_ARRAY_BUFFER, sizeof(points), points.data(), GL_STREAM_DRAW);
        glClear(GL_COLOR_BUFFER_BIT);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        Surface result;
        glReadBuffer(GL_COLOR_ATTACHMENT1);
        glReadPixels(4, 4, 1, 1, GL_RGBA, GL_FLOAT, &result.normal_material);
        glReadBuffer(GL_COLOR_ATTACHMENT2);
        glReadPixels(4, 4, 1, 1, GL_RGBA, GL_FLOAT, &result.color);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        EXPECT_NEAR(result.normal_material.a * 255, static_cast<float>(material & 255u), 0.001f);
        EXPECT_GT(glm::length(glm::vec3(result.color)), 0);
        return result;
    }
};

TEST_F(AtlasLayerReadback, CutsBedsAndCliffsMeetAcrossChunksAndFarTiles) {
    const auto shaders = root / "res/shaders";
    Shader shader((shaders / "g_buffer.vert").string().c_str(),
                  (shaders / "g_buffer.frag").string().c_str());
    ASSERT_TRUE(shader.IsValid());
    ASSERT_NO_FATAL_FAILURE(Prepare(shader));
    for (bool cliff : {false, true}) {
        SCOPED_TRACE(cliff);
        for (GLuint material = 1; material <= 5; ++material) {
            SCOPED_TRACE(material);
            const auto reference = Sample(shader, material, cliff, false, 256);
            EXPECT_TRUE(Continuous(reference, Sample(shader, material, cliff, false, 240)));
            EXPECT_TRUE(Continuous(reference, Sample(shader, material, cliff, true, 224)));
            EXPECT_TRUE(Continuous(reference, Sample(shader, material, cliff, true, 256)));
            EXPECT_FALSE(Continuous(reference, Sample(shader, material, cliff, true, 256, 0.5f)));
        }
    }
    // Packed vertices can collectively expose five positive lanes. Break ties
    // by retaining the lower material bytes and renormalize the remaining four.
    constexpr GLuint packed =
        0x80000001u | (2u << 8) | (1u << 11) | (1u << 14) | (1u << 17) | (1u << 20);
    glm::vec4 expected = Sample(shader, 1, false, false, 256).color;
    for (GLuint id = 1; id <= 4; ++id)
        expected += Sample(shader, id, false, false, 256).color;
    expected /= 5;
    const auto blended = Sample(shader, packed, false, false, 256);
    EXPECT_LE(glm::distance(expected, blended.color), 0.0001f);
    EXPECT_TRUE(Continuous(blended, Sample(shader, packed, false, true, 224)));

    // On cliffs the rock substitution itself consumes the Stone slot. Keep
    // three other materials, even when Stone had no packed weight.
    shader.setInt("u_macroRockOverlay", 1);
    constexpr GLuint cliff_pack = 0x80000002u | (2u << 11) | (2u << 14) | (1u << 17) | (1u << 20);
    // Keep the flat Soil byte even when the overlay fully substitutes Stone.
    const auto rock = Sample(shader, 2, true, false, 256);
    const auto cliff_mix = Sample(shader, cliff_pack, true, false, 256);
    EXPECT_TRUE(Continuous(rock, cliff_mix));
    EXPECT_TRUE(Continuous(cliff_mix, Sample(shader, cliff_pack, true, true, 224)));
}
} // namespace
} // namespace AtlasTest
