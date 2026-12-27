#include "../support/UniqueTempPath.h"
#include "canopy_fixture.h"
#include "core/DeterministicMath.h"
#include "foliage_rebuild_fixture.h"
#include "luminumbra_client/core/IsolationConfig.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "pass_resource_probe.h"
#include "rendering/Camera.h"
#include "rendering/FarLodSystem.h"
#include "rendering/GeneratedTrees.h"
#include "rendering/ImpostorBake.h"
#include "rendering/LocalPrecipitation.h"
#include "rendering/Mesh.h"
#include "rendering/RenderPipeline.h"
#include "rendering/RenderResourceRegistry.h"
#include "rendering/Shader.h"
#include "rendering/TreeAtlasBake.h"
#include "rendering/passes/GBufferPass.h"
#include "rendering/rhi/gl/Resources.h"
#include "rhi_program_probe.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering {
struct TextureFileTestPeer {
    static void AllocateTreeArrays(RenderPipeline& pipeline) {
        pipeline.m_scene_textures.init_static_model_texture_array();
    }
    static void BindFixtureMaterials(RenderPipeline& pipeline) {
        AllocateTreeArrays(pipeline);
        for (std::size_t role = 0; role < Canopy::roles.size(); ++role) {
            auto& part = pipeline.m_staticModelTextures[Canopy::Key(role)];
            part.albedoLayer = part.normalLayer = part.surfaceLayer = 3;
            part.doubleSided = true;
        }
    }
    static float Range(const RenderPipeline& pipeline) {
        return pipeline.m_treeImpostorRange;
    }
    static const auto& Bakes(const RenderPipeline& pipeline) {
        return pipeline.m_treeBakes;
    }
};
} // namespace Luminumbra::Rendering

namespace CanopyTest {
namespace {
using namespace Luminumbra::Rendering;
using CanopyRender = FoliageTest::FoliageRebuildTest;
constexpr int side = 256;

struct Counts {
    std::size_t draws = 0, triangles = 0, parts = 0, quads = 0;
    std::set<GLint> atlases;
    GLuint64 fragments = 0;
    GLint quad = 0, stream = 0;
};

// Forward the real instanced calls, including any splits or duplicate submissions.
struct Capture {
    PFNGLDRAWELEMENTSINSTANCEDPROC elements = glDrawElementsInstanced;
    PFNGLDRAWARRAYSINSTANCEDPROC arrays = glDrawArraysInstanced;
    Counts counts;
    static inline Capture* active = nullptr;

    static void APIENTRY
    Elements(GLenum mode, GLsizei n, GLenum type, const void* indices, GLsizei instances) {
        auto& c = active->counts;
        EXPECT_EQ(mode, GLenum{GL_TRIANGLES});
        ++c.draws;
        c.parts += static_cast<std::size_t>(instances);
        c.triangles += static_cast<std::size_t>(n / 3) * static_cast<std::size_t>(instances);
        active->elements(mode, n, type, indices, instances);
    }
    static void APIENTRY Arrays(GLenum mode, GLint first, GLsizei n, GLsizei instances) {
        auto& c = active->counts;
        EXPECT_EQ(mode, GLenum{GL_TRIANGLE_STRIP});
        EXPECT_EQ(n, 4);
        ++c.draws;
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &c.quad);
        glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &c.stream);
        GLint unit = 0, image = 0;
        glGetIntegerv(GL_ACTIVE_TEXTURE, &unit);
        glActiveTexture(GL_TEXTURE0);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &image);
        glActiveTexture(static_cast<GLenum>(unit));
        c.atlases.insert(image);
        c.quads += static_cast<std::size_t>(instances);
        c.triangles += static_cast<std::size_t>(n - 2) * static_cast<std::size_t>(instances);
        active->arrays(mode, first, n, instances);
    }
    Capture() {
        active = this;
        glad_glDrawElementsInstanced = Elements;
        glad_glDrawArraysInstanced = Arrays;
    }
    ~Capture() {
        glad_glDrawElementsInstanced = elements;
        glad_glDrawArraysInstanced = arrays;
        active = nullptr;
    }
};

struct Stand {
    std::shared_ptr<const Canopy> tree;
    entt::registry entities;
    SubmittedLiveTerrain terrain;
    RenderResourceRegistry resources;
    GBufferPass pass;
    TreeBakeMaterials materials;
    ImpostorAtlasTextures atlas;
    GBufferPassInput input;
    Luminumbra::Client::ScenarioHarness::IsolationConfig isolation;
    glm::vec4 planes[6];
    RenderContext ctx;
    GLuint lut = 0;
    explicit Stand(Canopy source = Load(), glm::vec4 leafLight = {1, 1, 1, 0})
        : tree(std::make_shared<const Canopy>(std::move(source))) {
        glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &materials.albedo);
        glTextureStorage3D(materials.albedo, 1, GL_RGBA8, 1, 1, 1);
        const std::array<unsigned char, 4> white{255, 255, 255, 255};
        glClearTexImage(materials.albedo, 0, GL_RGBA, GL_UNSIGNED_BYTE, white.data());
        materials.normal = materials.surface = materials.albedo;
        StaticModelTex part;
        part.albedoLayer = part.normalLayer = part.surfaceLayer = 0;
        part.alphaTest = part.doubleSided = true;
        materials.parts.fill(part);
        materials.parts[2].leafLight = leafLight;
        atlas = BakeCanopyAtlas(*tree, materials);
    }
    void init(bool bound = true) {
        pass.init_geometry_shader(root);
        pass.init_instanced_static_mesh(root);
        pass.init_skinned_mesh(root);
        pass.init_gbuffer(resources, side, side);
        glCreateTextures(GL_TEXTURE_2D, 1, &lut);
        glTextureStorage2D(lut, 1, GL_RGBA8, 1, 1);
        glClearTexImage(lut, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        ctx.registry = &resources;
        ctx.material_lut = RenderProbe::Texture(ctx, "material_lut", lut);
        ctx.screen_width = ctx.screen_height = side;
        std::fill_n(planes, 6, glm::vec4(0, 0, 0, 1));
        ctx.frustum_planes = planes;
        ctx.isolation = &isolation;
        input.root_path = root;
        input.submit_terrain_chunks = [](const glm::vec4(&)[6]) {
            return TerrainSubmitStats{};
        };
        input.submit_ladder = [](const FarWorldPrepareDraw&) {
            return FarWorldSubmitStats{};
        };
        input.static_model_tex = [this](const std::string&) {
            return &materials.parts[0];
        };
        input.static_model_texture_array =
            RenderProbe::Array(resources, "model_texture", materials.albedo);
        input.static_model_normal_array =
            RenderProbe::Array(resources, "model_normal", materials.normal);
        input.static_model_surface_array =
            RenderProbe::Array(resources, "model_surface", materials.surface);
        input.tree_impostor_enabled = true;
        input.tree_impostor_images = atlas.adopt(
            resources,
            static_cast<unsigned>(tree->grid.gridResolution * tree->grid.tileResolution));
        input.tree_impostor_grid = atlas.grid;
        input.tree_impostor_center = tree->center;
        input.tree_impostor_radius = atlas.radius;
        input.resident_live_terrain = &terrain;
        if (bound)
            pass.bind_canopy(tree);
        else
            for (std::size_t i = 0; i < 3; ++i)
                for (std::size_t j = 0; j < 3; ++j)
                    pass.register_cached_mesh(LodMeshPath(Canopy::Key(j), static_cast<int>(i)),
                                              MeshLoader::Adopt(tree->meshes[i][j]));
    }
    void plant(glm::vec3 position, bool duplicate = false) {
        using namespace Luminumbra::Components;
        terrain.add_origin(position);
        for (std::size_t role = 0; role < (duplicate ? 4u : 3u); ++role) {
            const auto id = entities.create();
            entities.emplace<TransformComponent>(id).position = position;
            entities.emplace<StaticMeshComponent>(id).meshPath =
                Canopy::Key(std::min(role, std::size_t{2}));
        }
    }
    Counts draw(Camera& camera, bool query = false) {
        ctx.camera = &camera;
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        glViewport(0, 0, side, side);
        Capture capture;
        GLuint handle = 0;
        if (query) {
            glGenQueries(1, &handle);
            glBeginQuery(GL_FRAGMENT_SHADER_INVOCATIONS, handle);
        }
        const auto stats = pass.execute_external(ctx, entities, input);
        EXPECT_EQ(stats.invalid_program_refusals, 0u);
        if (query) {
            glEndQuery(GL_FRAGMENT_SHADER_INVOCATIONS);
            glGetQueryObjectui64v(handle, GL_QUERY_RESULT, &capture.counts.fragments);
            glDeleteQueries(1, &handle);
        }
        EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
        return capture.counts;
    }
    ~Stand() {
        if (lut) {
            pass.destroy_gbuffer(resources);
            pass.destroy_instanced_static_mesh();
            pass.destroy_skinned_mesh();
        }
        glDeleteTextures(1, &lut);
        glDeleteTextures(1, &materials.albedo);
        input.tree_impostor_images.retire(resources);
        atlas.discard();
    }
};

std::vector<std::uint8_t> AtlasPixels(GLuint texture, std::size_t width) {
    std::vector<std::uint8_t> rgba(width * width * 4);
    glGetTextureImage(
        texture, 0, GL_RGBA, GL_UNSIGNED_BYTE, static_cast<GLsizei>(rgba.size()), rgba.data());
    return rgba;
}

void CheckTierBake(bool smallGpu) {
    Stand stand;
    const auto tier = TreeAtlasFor({.small_gpu = smallGpu});
    const auto bake = [&] {
        return BakeRuntimeTreeAtlas({}, stand.materials, tier, stand.tree.get());
    };
    const auto first = bake();
    auto second = bake();
    ASSERT_TRUE(first.coverage.usable()) << first.error;
    ASSERT_TRUE(second.coverage.usable()) << second.error;
    EXPECT_EQ(first.coverage.cell_count, smallGpu ? 64u : 144u);
    for (bool normal : {false, true}) {
        const auto& a = normal ? first.normal : first.albedo;
        const auto& b = normal ? second.normal : second.albedo;
        EXPECT_EQ(a.storage, StaticStorage::Bc7);
        ASSERT_EQ(a.mips.size(), smallGpu ? 11u : 12u);
        ASSERT_EQ(a.mips.size(), b.mips.size());
        std::size_t bytes = 0;
        for (std::size_t i = 0; i < a.mips.size(); ++i) {
            EXPECT_EQ(a.mips[i].width, tier.side >> i);
            EXPECT_EQ(a.mips[i].height, tier.side >> i);
            EXPECT_EQ(a.mips[i].rgba8, b.mips[i].rgba8);
            bytes += a.mips[i].rgba8.size();
        }
        EXPECT_EQ(bytes, smallGpu ? 1398128u : 5592432u);
    }
    second.normal.mips.back().rgba8.clear();
    auto damaged = second.upload(1);
    EXPECT_FALSE(damaged.drawable());
    damaged.discard();

    // Read the actual compressed texture through the sampler's RGBA format.
    // Strip only the clear border before comparing all independent ray views.
    auto uploaded = first.upload(0);
    ASSERT_TRUE(uploaded.drawable()) << uploaded.error;
    auto rgba = AtlasPixels(uploaded.albedoTex, tier.side);
    stand.init();
    stand.plant({});
    Camera camera({0, 2, 110});
    stand.input.tree_impostor_grid = first.grid;
    for (unsigned mip : {0u, 1u}) {
        if (mip)
            uploaded = first.upload(mip);
        ASSERT_TRUE(uploaded.drawable()) << uploaded.error;
        stand.input.tree_impostor_images.retire(stand.resources);
        stand.input.tree_impostor_images = uploaded.adopt(stand.resources, tier.side >> mip);
        EXPECT_EQ(stand.draw(camera).quads, 1u);
    }
    auto reference = *stand.tree;
    reference.grid = tier.grid;
    const auto masks = Read(directory / (smallGpu ? "views-8.alpha" : "views-12.alpha"));
    reference.reference.assign(masks.begin(), masks.end());
    const std::size_t width = smallGpu ? 1024u : 2040u;
    for (std::size_t y = 0; y < tier.side; ++y) {
        for (std::size_t x = y < width ? width : 0; x < tier.side; ++x)
            ASSERT_EQ(rgba[(y * tier.side + x) * 4 + 3], 0);
        if (y < width && width < tier.side && y)
            std::memmove(rgba.data() + y * width * 4, rgba.data() + y * tier.side * 4, width * 4);
    }
    rgba.resize(width * width * 4);
    EXPECT_GE(reference.CheckViews(rgba, 3), .90);
}

TEST_F(CanopyRender, FloorTierRepeatsEveryMipAndMatchesReferenceViews) {
    CheckTierBake(true);
}

TEST_F(CanopyRender, UpperTierRepeatsEveryMipAndMatchesReferenceViews) {
    CheckTierBake(false);
}

// The shipped forest with no asset pack: startup qualifies every mesh level of every tree
// against its own full-detail views, using the real generated bark and leaf textures.
TEST_F(CanopyRender, GeneratedTreesQualifyWithTheirOwnTexturesAndNoPack) {
    auto trees = GenerateTrees();
    const auto count = trees.size();
    auto pipeline = std::make_unique<RenderPipeline>();
    pipeline->set_canopy_variants(std::move(trees));
    ASSERT_NO_THROW(ASSERT_TRUE(pipeline->startup(32, 24, root)));
    ASSERT_TRUE(pipeline->tree_impostor_enabled());
    std::set<int> layers;
    for (std::size_t role = 0; role < Canopy::roles.size(); ++role) {
        const auto* texture = pipeline->static_model_tex(Canopy::Key(role));
        ASSERT_NE(texture, nullptr) << Canopy::Key(role);
        EXPECT_GE(texture->albedoLayer, 0);
        EXPECT_EQ(texture->alphaTest, role == 2);
        layers.insert(texture->albedoLayer);
    }
    EXPECT_EQ(layers.size(), Canopy::roles.size());
    const auto& bakes = TextureFileTestPeer::Bakes(*pipeline);
    ASSERT_EQ(bakes.size(), count);
    for (std::size_t i = 0; i < count; ++i) {
        EXPECT_TRUE(bakes[i]->coverage.usable()) << bakes[i]->error;
        for (std::size_t j = 0; j < i; ++j)
            EXPECT_NE(bakes[i]->albedo.mips.front().rgba8, bakes[j]->albedo.mips.front().rgba8);
    }
}

void CheckTierResidency(bool smallGpu) {
    // Use independent fixture keys so installed game assets cannot override
    // the solid material used to generate the reference masks.
    struct RestoreName {
        std::string name = TreeImpostorAtlasName();
        ~RestoreName() {
            SetTreeImpostorAtlasName(std::move(name));
        }
    } restore;
    SetTreeImpostorAtlasName("fixture_oak/test");
    auto pipeline = std::make_unique<RenderPipeline>();
    WorldContentKit kit;
    kit.speciesVariants["oak"] = {"oak_a", "oak_b", "oak_c"};
    std::vector<Canopy> trees(3, Load());
    for (std::size_t i = 0; i < trees.size(); ++i) {
        trees[i].part = kit.speciesVariants.at("oak")[i];
        trees[i].impostorRange = 2200.f;
        // Like the engine's trees, the last two levels switch together: 21 draws, not 30.
        trees[i].deviation[2] = trees[i].deviation[1];
        // Distinct shading with the same pinned silhouettes.
        const auto offset = glm::vec3(.25f * static_cast<float>(i), 0, 0);
        for (auto& mesh : trees[i].meshes.front())
            for (auto& vertex : mesh.vertices)
                vertex.norm = glm::normalize(vertex.norm + offset);
    }
    trees.back().impostorRange = 2600.f;
    EXPECT_THROW(pipeline->set_canopy_variants(kit, "oak", trees), std::invalid_argument);
    trees.back().impostorRange = 2200.f;
    pipeline->set_canopy_variants(kit, "oak", std::move(trees));
    TextureFileTestPeer::BindFixtureMaterials(*pipeline);
    pipeline->set_texture_memory(0, false, smallGpu);
    EXPECT_EQ(pipeline->texture_pool_meter().config.small_gpu, smallGpu);
    pipeline->set_texture_memory((smallGpu ? 6144u : 12288u) * kTextureMiB, false);
    luminumbra::core::ResolvedGraphics settings;
    settings.values.texture_pool_mib = 512;
    ASSERT_FALSE(settings.values.shared_tree_impostors);
    ASSERT_TRUE(pipeline->apply_graphics(settings));
    ASSERT_TRUE(pipeline->startup(32, 24, root));
    ASSERT_TRUE(pipeline->tree_impostor_enabled());
    EXPECT_EQ(pipeline->tree_impostor_grid(), smallGpu ? 8 : 12);
    EXPECT_FLOAT_EQ(TextureFileTestPeer::Range(*pipeline), smallGpu ? 1500.f : 2200.f);
    const Camera camera({0, 2, 110});
    const auto meshBias = pipeline->lod_view(camera).policy.bias;
    const auto& bakes = TextureFileTestPeer::Bakes(*pipeline);
    ASSERT_EQ(bakes.size(), 3u);
    for (std::size_t i = 0; i < bakes.size(); ++i)
        for (std::size_t j = 0; j < i; ++j)
            EXPECT_NE(bakes[i]->normal.mips.front().rgba8, bakes[j]->normal.mips.front().rgba8);
    const auto primary = bakes.front();

    const auto check = [&](std::size_t sets, unsigned first) {
        const auto stats = pipeline->get_runtime_render_stats();
        const auto meter = pipeline->texture_pool_meter();
        const std::size_t full = smallGpu ? 1398128u : 5592432u;
        const auto image = first ? full - (smallGpu ? 1048576u : 4194304u) : full;
        std::set<unsigned> names;
        std::size_t pinned = 0;
        for (const auto& entry : pipeline->allocation_ledger()) {
            if (entry.name.starts_with("tree_impostor_")) {
                EXPECT_EQ(entry.bytes, image);
                EXPECT_NE(entry.gl_id, 0u);
                EXPECT_TRUE(names.insert(entry.gl_id).second);
                pinned += entry.bytes;
            } else if (entry.name == "terrain_albedo" || entry.name == "terrain_normal" ||
                       entry.name == "terrain_roughness" ||
                       entry.name.starts_with("static_model_") || entry.name == "material_lut" ||
                       entry.name == "skinned_array" || entry.name == "skinned_normal") {
                pinned += entry.bytes;
            }
        }
        EXPECT_EQ(names.size(), 2 * sets);
        ASSERT_EQ(bakes.size(), sets);
        EXPECT_EQ(bakes.front(), primary);
        EXPECT_EQ(stats.tree_impostor_texture_bytes, image * 2 * sets);
        EXPECT_EQ(meter.used(), pinned);
        EXPECT_LE(meter.used(), meter.config.budget);
        EXPECT_EQ(meter.resident.dropped, first);
        EXPECT_EQ(meter.resident.bias, 0u);
        EXPECT_FLOAT_EQ(pipeline->lod_view(camera).policy.bias, meshBias);
    };
    check(3, 0);
    settings.values.texture_pool_mib = 64;
    ASSERT_TRUE(pipeline->apply_graphics(settings));
    check(3, 1);
    settings.values.texture_pool_mib = 512;
    ASSERT_TRUE(pipeline->apply_graphics(settings));
    check(3, 0);
    settings.values.shared_tree_impostors = true;
    ASSERT_TRUE(pipeline->apply_graphics(settings));
    check(1, 0);
    pipeline->shutdown();
    EXPECT_EQ(pipeline->texture_pool_meter().used(), 0u);
}

TEST_F(CanopyRender, FloorTierLoadsVariantsAndResizesResidentStorage) {
    CheckTierResidency(true);
}

TEST_F(CanopyRender, UpperTierLoadsVariantsAndResizesResidentStorage) {
    CheckTierResidency(false);
}

TEST_F(CanopyRender, BakeChecksEveryLevelAgainstIndependentViews) {
    Stand stand;
    ASSERT_TRUE(stand.atlas.drawable()) << stand.atlas.error;
    EXPECT_GE(stand.atlas.min_iou, .90);
    EXPECT_LE(stand.atlas.max_switch_pixels, 2.);
    std::cout << "Minimum per-view IoU " << stand.atlas.min_iou << " maximum switch px "
              << stand.atlas.max_switch_pixels << '\n';
    const auto tile = static_cast<std::size_t>(stand.tree->grid.tileResolution);
    const auto width = tile * static_cast<std::size_t>(stand.atlas.grid);
    const auto pixels = [width](GLuint texture) {
        return AtlasPixels(texture, width);
    };
    const auto retained = pixels(stand.atlas.albedoTex);
    const auto normals = pixels(stand.atlas.normalTex);
    EXPECT_NE(normals, retained);
    const auto repeat = BakeCanopyAtlas(*stand.tree, stand.materials);
    ASSERT_TRUE(repeat.drawable()) << repeat.error;
    EXPECT_EQ(pixels(repeat.albedoTex), retained);
    EXPECT_EQ(pixels(repeat.normalTex), normals);
    DeleteImpostorTextures(repeat.albedoTex, repeat.normalTex);
    EXPECT_FALSE(glIsTexture(repeat.albedoTex));
    EXPECT_FALSE(glIsTexture(repeat.normalTex));
    EXPECT_EQ(pixels(stand.atlas.albedoTex), retained);
    EXPECT_EQ(pixels(stand.atlas.normalTex), normals);
    const auto extent = stand.tree->quadExtent;
    EXPECT_LT(extent.x, 1);
    for (std::size_t i = 0; i < width * width; ++i) {
        if (retained[i * 4 + 3] == 0)
            continue;
        const auto edge = [tile](std::size_t coordinate) {
            const float size = static_cast<float>(tile);
            return std::abs((2.f * static_cast<float>(coordinate % tile) + 1) / size - 1) +
                   1 / size;
        };
        ASSERT_LE(edge(i % width), extent.x);
        ASSERT_LE(edge(i / width), extent.y);
    }
    auto damaged = *stand.tree;
    for (auto& v : damaged.meshes[1][2].vertices)
        v.pos.x += .45f;
    const auto bad = BakeCanopyAtlas(damaged, stand.materials);
    EXPECT_FALSE(bad.drawable());
    EXPECT_NE(bad.error.find("silhouette"), std::string::npos) << bad.error;
}

// A square card pitched almost edge-on. At four metres the centre pixel covers
// about 3 texels across and 26 along the card. The elliptical cutouts project
// to roughly round leaves, but an isotropic mip merges each row into a stripe.
void UploadLeafCutouts(GLuint texture) {
    constexpr int size = 512;
    std::vector<std::array<std::uint8_t, 4>> pixels;
    pixels.reserve(size * size);
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const float u = (static_cast<float>(x % 16) - 7.5f) / 6.f;
            const float v = (static_cast<float>(y % 128) - 63.5f) / 56.f;
            const std::uint8_t alpha = u * u + v * v < 1.f ? 255 : 0;
            pixels.push_back({64, 255, 32, alpha});
        }
    }
    glTextureSubImage3D(
        texture, 0, 0, 0, 0, size, size, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    glGenerateTextureMipmap(texture);
}

double CanopyStreakRatio(Stand& stand, Camera& camera) {
    const auto counts = stand.draw(camera);
    EXPECT_EQ(counts.parts, 3u);
    EXPECT_EQ(counts.quads, 0u);
    // Stay inside the card's left and right edges. Use green albedo so that
    // lighting, normal maps and temporal history cannot hide the cutout gaps.
    constexpr int width = 64, height = 28;
    std::array<std::array<std::uint8_t, 4>, width * height> crop{};
    glGetTextureSubImage(RenderProbe::Name(stand.pass.gbuffer(), stand.pass.gbuffer().albedo()),
                         0,
                         (side - width) / 2,
                         (side - height) / 2,
                         0,
                         width,
                         height,
                         1,
                         GL_RGBA,
                         GL_UNSIGNED_BYTE,
                         static_cast<GLsizei>(sizeof(crop)),
                         crop.data());
    EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
    double rows = 0, columns = 0;
    for (std::size_t i = 0; i < crop.size(); ++i) {
        if (i >= width)
            rows += std::abs(crop[i][1] - crop[i - width][1]);
        if (i % width)
            columns += std::abs(crop[i][1] - crop[i - 1][1]);
    }
    EXPECT_GT(rows, 255 * width);
    return rows / std::max(columns, 1.);
}

TEST_F(CanopyRender, NearGrazingLeavesRetainGapsAcrossRows) {
    if (!GLAD_GL_VERSION_4_6 &&
        glfwExtensionSupported("GL_ARB_texture_filter_anisotropic") != GLFW_TRUE &&
        glfwExtensionSupported("GL_EXT_texture_filter_anisotropic") != GLFW_TRUE) {
        GTEST_SKIP() << "Anisotropic filtering unavailable";
    }

    auto pipeline = std::make_unique<RenderPipeline>();
    TextureFileTestPeer::AllocateTreeArrays(*pipeline);
    Stand stand;
    ASSERT_TRUE(stand.atlas.drawable()) << stand.atlas.error;
    stand.init(false);
    stand.input.static_model_texture_array = RenderProbe::Array(
        stand.resources, "model_texture", pipeline->static_model_texture_array());
    stand.input.static_model_normal_array =
        RenderProbe::Array(stand.resources, "model_normal", pipeline->static_model_normal_array());
    stand.input.static_model_surface_array = RenderProbe::Array(
        stand.resources, "model_surface", pipeline->static_model_surface_array());
    UploadLeafCutouts(pipeline->static_model_texture_array());
    const auto footprint = [](GLuint texture) {
        GLfloat value = 0;
        glGetTextureParameterfv(texture, GL_TEXTURE_MAX_ANISOTROPY, &value);
        return value;
    };
    const auto albedo = footprint(pipeline->static_model_texture_array());
    EXPECT_FLOAT_EQ(albedo, footprint(pipeline->static_model_normal_array()));
    EXPECT_FLOAT_EQ(albedo, footprint(pipeline->static_model_surface_array()));
    EXPECT_LE(albedo, 8.f);

    const glm::vec3 normal = glm::normalize(glm::vec3(0, -8, 1));
    const std::vector<Vertex> card{{{-1, 3.375f, -1}, normal, {0, 0}},
                                   {{1, 3.375f, -1}, normal, {1, 0}},
                                   {{1, 3.625f, 1}, normal, {1, 1}},
                                   {{-1, 3.625f, 1}, normal, {0, 1}}};
    stand.pass.register_cached_mesh(Canopy::Key(2),
                                    MeshLoader::CreateFromArrays(card, {0, 1, 2, 0, 2, 3}));
    stand.plant({});
    Camera camera({0, 3.5f, 4});
    const double production = CanopyStreakRatio(stand, camera);
    // Replay the same mesh, time and mips with the old isotropic footprint.
    glTextureParameterf(pipeline->static_model_texture_array(), GL_TEXTURE_MAX_ANISOTROPY, 1.f);
    const double isotropic = CanopyStreakRatio(stand, camera);
    std::cout << "Near canopy row/column gradients " << production << " (isotropic " << isotropic
              << ")\n";
    constexpr double streakLimit = 2.5;
    EXPECT_GT(isotropic, streakLimit);
    EXPECT_LT(production, streakLimit);
}

TEST_F(CanopyRender, BoundTreesNeverReadMeshFiles) {
    // A capture refuses to run once anything is sought outside its inventoried content, and
    // tree keys name no content directory.
    Stand stand;
    stand.init();
    // Variants after the first carry their own keys; the stand is wide enough to plant them all.
    std::vector<std::shared_ptr<const Canopy>> trees{stand.tree};
    for (const auto* part : {"oak_b", "oak_c"}) {
        auto tree = std::make_shared<Canopy>(*stand.tree);
        tree->part = part;
        trees.push_back(tree);
    }
    stand.pass.bind_canopies(trees);
    for (int x = -5; x <= 5; ++x)
        for (int z = -5; z <= 5; ++z)
            stand.plant({static_cast<float>(x), 0, static_cast<float>(z)});
    const auto before = MeshLoader::file_read_count();
    const auto prepared =
        stand.pass.prepare_meshes(stand.entities, root, UploadPresentation::Settled);
    EXPECT_GT(prepared.inventory_visits, 0u);
    EXPECT_EQ(prepared.pending, 0u);
    EXPECT_EQ(MeshLoader::file_read_count(), before);
    // Drawing first asks for the variants' own keys; the next preparation would read them.
    Camera camera({0, 2, 6}, {0, 1, 0}, -90, 0);
    const auto near = stand.draw(camera);
    EXPECT_EQ(near.draws, trees.size() * 3);
    stand.pass.prepare_meshes(stand.entities, root, UploadPresentation::Settled);
    EXPECT_EQ(MeshLoader::file_read_count(), before);
}

TEST_F(CanopyRender, SpeciesVariantsBatchEachMeshChainAndAtlasSeparately) {
    Stand stand;
    stand.init();
    std::vector<std::shared_ptr<const Canopy>> trees{stand.tree};
    std::vector<Rhi::ImpostorImages> extra;
    for (const auto* part : {"oak_b", "oak_c"}) {
        auto tree = std::make_shared<Canopy>(*stand.tree);
        tree->part = part;
        auto atlas = BakeCanopyAtlas(*tree, stand.materials);
        ASSERT_TRUE(atlas.drawable()) << atlas.error;
        const auto extent = static_cast<unsigned>(atlas.grid * tree->grid.tileResolution);
        extra.push_back(atlas.adopt(stand.resources, extent, part));
        trees.push_back(tree);
    }
    stand.pass.bind_canopies(trees);
    stand.input.tree_variant_images = extra;
    for (int x = -5; x <= 5; ++x)
        for (int z = -5; z <= 5; ++z)
            stand.plant({static_cast<float>(x), 0, static_cast<float>(z)});
    Camera nearCamera({0, 2, 6}, {0, 1, 0}, -90, 0);
    const auto near = stand.draw(nearCamera);
    EXPECT_EQ(near.parts, 121u * 3);
    EXPECT_EQ(near.draws, trees.size() * 3);
    Camera farCamera({0, 2, 110}, {0, 1, 0}, -90, 0);
    const auto far = stand.draw(farCamera);
    EXPECT_EQ(far.quads, 121u);
    EXPECT_EQ(far.draws, trees.size());
    EXPECT_EQ(far.atlases.size(), trees.size());
    EXPECT_FALSE(far.atlases.contains(0));
    for (auto& images : extra)
        images.retire(stand.resources);
    stand.input.tree_variant_images = {};
    stand.input.shared_tree_impostors = true;
    const auto shared = stand.draw(farCamera);
    EXPECT_EQ(shared.quads, 121u);
    EXPECT_EQ(shared.draws, 1u);
    EXPECT_EQ(shared.atlases.size(), 1u);
    EXPECT_FALSE(shared.atlases.contains(0));
    stand.ctx.temporal_resolve = true;
    stand.ctx.lod_crossfade_all = false;
    EXPECT_EQ(stand.draw(nearCamera).parts, 121u * 3);
    for (int step = 1; step < LodFade::steps; ++step) {
        const auto mixed = stand.draw(farCamera);
        EXPECT_EQ(mixed.parts, 121u * 3);
        EXPECT_EQ(mixed.quads, 121u);
        EXPECT_EQ(mixed.atlases, shared.atlases);
    }
    EXPECT_EQ(stand.draw(farCamera).parts, 0u);
    const auto returning = stand.draw(nearCamera);
    EXPECT_EQ(returning.parts, 121u * 3);
    EXPECT_EQ(returning.quads, 121u);
    EXPECT_EQ(returning.atlases, shared.atlases);
    stand.ctx.temporal_resolve = false;
    stand.input.tree_impostor_range = 100.f;
    const auto outside = stand.draw(farCamera);
    EXPECT_EQ(outside.quads, 0u);
    EXPECT_EQ(outside.parts, 0u);
    EXPECT_EQ(stand.draw(nearCamera).parts, 121u * 3);
}

TEST_F(CanopyRender, ANamedCanopyDrawsItsOwnVariantWithTheSharedMaterials) {
    using namespace Luminumbra::Components;
    Stand stand;
    stand.init();
    std::vector<std::shared_ptr<const Canopy>> trees{stand.tree};
    std::vector<Rhi::ImpostorImages> extra;
    for (const auto* part : {"oak_b", "oak_c"}) {
        auto tree = std::make_shared<Canopy>(*stand.tree);
        tree->part = part;
        auto atlas = BakeCanopyAtlas(*tree, stand.materials);
        ASSERT_TRUE(atlas.drawable()) << atlas.error;
        const auto extent = static_cast<unsigned>(atlas.grid * tree->grid.tileResolution);
        extra.push_back(atlas.adopt(stand.resources, extent, part));
        trees.push_back(tree);
    }
    stand.pass.bind_canopies(trees);
    stand.input.tree_variant_images = extra;
    std::set<std::string> asked;
    const auto materials = stand.input.static_model_tex;
    stand.input.static_model_tex = [&](const std::string& path) {
        asked.insert(path);
        return materials(path);
    };
    // Every site names one canopy, so a choice made from the site would mix all three.
    const auto rename = [&](const std::string& prefix) {
        stand.entities.clear();
        for (int x = -5; x <= 5; ++x)
            for (int z = -5; z <= 5; ++z)
                stand.plant({static_cast<float>(x), 0, static_cast<float>(z)});
        for (const auto id : stand.entities.view<StaticMeshComponent>()) {
            stand.entities.patch<StaticMeshComponent>(id, [&](auto& mesh) {
                mesh.meshPath = prefix + mesh.meshPath.substr(mesh.meshPath.rfind('/') + 1);
            });
        }
    };
    Camera nearCamera({0, 2, 6}, {0, 1, 0}, -90, 0);
    Camera farCamera({0, 2, 110}, {0, 1, 0}, -90, 0);
    std::set<std::set<GLint>> atlases;
    for (const auto& tree : trees) {
        rename(CanopyVariantPrefix(tree->part));
        const auto near = stand.draw(nearCamera);
        EXPECT_EQ(near.parts, 121u * 3) << tree->part;
        EXPECT_EQ(near.draws, 3u) << tree->part;
        const auto far = stand.draw(farCamera);
        EXPECT_EQ(far.quads, 121u) << tree->part;
        EXPECT_EQ(far.draws, 1u) << tree->part;
        EXPECT_EQ(far.atlases.size(), 1u) << tree->part;
        EXPECT_FALSE(far.atlases.contains(0)) << tree->part;
        atlases.insert(far.atlases);
    }
    EXPECT_EQ(atlases.size(), trees.size());
    EXPECT_TRUE(asked.contains(Canopy::Key(0)));
    for (const auto& path : asked)
        EXPECT_FALSE(path.starts_with("canopy/")) << path;
    for (auto& images : extra)
        images.retire(stand.resources);
}

TEST_F(CanopyRender, LeafRampTracksTheClockOnRetainedMeshesAndImpostors) {
    Stand stand;
    ASSERT_TRUE(stand.atlas.drawable()) << stand.atlas.error;
    stand.init();
    stand.plant({});
    auto& leaf = stand.materials.parts.back();
    stand.input.static_model_tex = [&](const std::string& path) {
        return path == Canopy::Key(2) ? &leaf : &stand.materials.parts.front();
    };
    const auto render = [&](Camera& camera, float phase) {
        stand.ctx.season_phase = phase;
        const auto counts = stand.draw(camera);
        EXPECT_EQ(counts.quads, camera.Position.z > 90.f ? 1u : 0u);
        std::vector<std::array<std::uint8_t, 4>> pixels(side * side);
        glGetTextureImage(RenderProbe::Name(stand.pass.gbuffer(), stand.pass.gbuffer().albedo()),
                          0,
                          GL_RGBA,
                          GL_UNSIGNED_BYTE,
                          static_cast<GLsizei>(pixels.size() * sizeof(pixels.front())),
                          pixels.data());
        EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
        return pixels;
    };
    const auto green = [](const auto& pixels) {
        std::uint64_t total = 0;
        for (const auto& pixel : pixels)
            total += pixel[1];
        return total;
    };
    for (const float distance : {6.f, 100.f}) {
        Camera camera({0, 2, distance}, {0, 1, 0}, -90, 0);
        leaf.seasonRamp.reset();
        const auto plain = render(camera, 0);
        EXPECT_EQ(plain, render(camera, .25f));
        leaf.seasonRamp.emplace();
        leaf.seasonRamp->keys =
            glm::mat4(glm::vec4(1), glm::vec4(1), glm::vec4(1, .25f, 0, 1), glm::vec4(1));
        EXPECT_EQ(plain, render(camera, 0));
        const auto autumn = render(camera, .25f);
        EXPECT_GT(green(plain), green(autumn));
    }

    LocalPrecipitation local;
    local.Terrain(glm::vec2(0), [](float, float) { return 0.f; });
    stand.pass.shelter_ground(local, {});
    EXPECT_LT(local.catchment[1][1], 0.f);
    EXPECT_EQ(local.catchment[0][0], 0.f);
}

TEST_F(CanopyRender, LeavesPassTheSameLightNearAndFarAndWoodPassesNone) {
    auto source = Load();
    for (auto& level : source.meshes)
        for (auto& vertex : level[2].vertices)
            vertex.norm *= 2.f; // COLOR_0 alpha of 1.
    using Plane = std::vector<glm::vec4>;
    const auto render = [&source](float share, float distance) {
        Stand stand(source, {1, .5f, 0, share});
        EXPECT_TRUE(stand.atlas.drawable()) << stand.atlas.error;
        stand.init();
        stand.plant({});
        stand.input.static_model_tex = [&stand](const std::string& path) {
            return &stand.materials.parts[path == Canopy::Key(2) ? 2 : 0];
        };
        Camera camera({0, 2, distance}, {0, 1, 0}, -90, 0);
        EXPECT_EQ(stand.draw(camera).quads, distance > 90.f ? 1u : 0u);
        const auto read = [&stand](Rhi::TextureHandle texture) {
            Plane pixels(side * side);
            if (texture)
                glGetTextureImage(RenderProbe::Name(stand.pass.gbuffer(), texture),
                                  0,
                                  GL_RGBA,
                                  GL_FLOAT,
                                  static_cast<GLsizei>(pixels.size() * sizeof(glm::vec4)),
                                  pixels.data());
            return pixels;
        };
        const auto& gbuffer = stand.pass.gbuffer();
        EXPECT_EQ(static_cast<bool>(gbuffer.authored()), share > 0);
        std::array planes{read(gbuffer.authored()), read(gbuffer.normal()), read(gbuffer.albedo())};
        EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
        return planes;
    };
    std::array<unsigned, 2> strongest{};
    for (const bool distant : {false, true}) {
        const float distance = distant ? 100.f : 6.f;
        const auto dark = render(0, distance);
        const auto lit = render(.6f, distance);
        std::size_t leaves = 0, wood = 0;
        for (std::size_t i = 0; i < lit[0].size(); ++i) {
            EXPECT_EQ(dark[0][i].a, 0.f);
            const auto tag = static_cast<unsigned>(std::lround(lit[0][i].a));
            if (tag != 0) {
                ASSERT_GE(tag, 3072u); // The tag that takes snow, near and far.
                ++leaves;
                const auto& packed = lit[1][i];
                const auto bits = (tag - 3072) / 2 |
                                  static_cast<unsigned>(std::lround(packed.b * 255)) << 8 |
                                  static_cast<unsigned>(std::lround(packed.a * 255)) << 16;
                EXPECT_EQ(bits & 31, 31u);
                EXPECT_EQ(bits >> 5 & 31, 16u);
                EXPECT_EQ(bits >> 10 & 31, 0u);
                strongest[distant] = std::max(strongest[distant], bits >> 15 & 31);
            } else if (dark[2][i] != glm::vec4(0)) {
                ++wood;
                if (!distant) {
                    EXPECT_EQ(lit[1][i], dark[1][i]);
                    EXPECT_EQ(lit[2][i], dark[2][i]);
                }
            }
        }
        EXPECT_GT(leaves, 0u) << distance;
        EXPECT_GT(wood, 0u) << distance;
    }
    EXPECT_EQ(strongest[0], 19u); // 0.6 of 31 steps.
    EXPECT_NEAR(strongest[1], strongest[0], 1);
}

TEST_F(CanopyRender, OneQuadPerTransformAndCameraHistory) {
    Stand stand;
    ASSERT_TRUE(stand.atlas.drawable()) << stand.atlas.error;
    stand.init();
    stand.plant({}, true);
    Camera camera({0, 2, 100}, {0, 1, 0}, -90, 0);
    const auto motion = [&] {
        const auto counts = stand.draw(camera);
        EXPECT_EQ(counts.parts, 0u);
        EXPECT_EQ(counts.quads, 1u);
        EXPECT_EQ(counts.triangles, 2u);
        std::vector<float> values(side * side * 2);
        glGetTextureImage(RenderProbe::Name(stand.pass.gbuffer(), stand.pass.gbuffer().motion()),
                          0,
                          GL_RG,
                          GL_FLOAT,
                          static_cast<GLsizei>(values.size() * sizeof(float)),
                          values.data());
        return *std::max_element(values.begin(), values.end());
    };
    stand.ctx.prev_view_proj = glm::mat4(0);
    EXPECT_EQ(motion(), 0);
    stand.ctx.prev_view_proj = glm::translate(glm::mat4(1), glm::vec3(.15f, 0, 0)) *
                               camera.GetProjectionMatrix(side, side) * camera.GetViewMatrix();
    EXPECT_NEAR(motion(), .075f * side, 1.f / 16.f);
}

TEST_F(CanopyRender, RetiresQuadAndStreamWithStaticMeshes) {
    Stand stand;
    ASSERT_TRUE(stand.atlas.drawable()) << stand.atlas.error;
    const auto albedo = stand.atlas.albedoTex;
    const auto normal = stand.atlas.normalTex;
    stand.init();
    EXPECT_EQ(stand.atlas.albedoTex, 0u);
    EXPECT_EQ(stand.atlas.normalTex, 0u);
    const auto images = stand.input.tree_impostor_images;
    EXPECT_EQ(stand.resources.texture("tree_impostor_albedo"), images.albedo);
    EXPECT_EQ(stand.resources.texture("tree_impostor_normal"), images.normal);
    stand.plant({});
    Camera camera({0, 2, 100}, {0, 1, 0}, -90, 0);
    const auto recorded = stand.draw(camera);
    const auto quad = static_cast<GLuint>(recorded.quad);
    const auto stream = static_cast<GLuint>(recorded.stream);
    ASSERT_TRUE(glIsVertexArray(quad));
    ASSERT_TRUE(glIsBuffer(stream));
    stand.pass.destroy_instanced_static_mesh();
    EXPECT_FALSE(glIsVertexArray(quad));
    EXPECT_FALSE(glIsBuffer(stream));
    EXPECT_TRUE(glIsTexture(albedo));
    EXPECT_TRUE(glIsTexture(normal));
    const auto bytes = stand.resources.allocated_bytes();
    stand.input.tree_impostor_images.retire(stand.resources);
    const auto extent =
        static_cast<std::size_t>(stand.tree->grid.gridResolution * stand.tree->grid.tileResolution);
    EXPECT_EQ(bytes - stand.resources.allocated_bytes(), 2 * extent * extent * 4);
    EXPECT_FALSE(stand.resources.valid(images.albedo));
    EXPECT_FALSE(stand.resources.valid(images.normal));
    EXPECT_FALSE(glIsTexture(albedo));
    EXPECT_FALSE(glIsTexture(normal));
}

TEST_F(CanopyRender, AtlasTransferRollsBackOnlyItsOwnImages) {
    Stand stand;
    ASSERT_TRUE(stand.atlas.drawable()) << stand.atlas.error;
    const auto albedo = stand.atlas.albedoTex;
    const auto normal = stand.atlas.normalTex;
    TextureDesc desc;
    desc.width = desc.height = 1;
    desc.format = Rhi::StorageFormat::RGBA8Unorm;
    const auto other = stand.resources.create_texture("tree_impostor_normal", desc);
    ASSERT_TRUE(stand.resources.valid(other));
    const auto extent =
        static_cast<unsigned>(stand.tree->grid.gridResolution * stand.tree->grid.tileResolution);
    EXPECT_THROW((void)stand.atlas.adopt(stand.resources, extent), std::logic_error);
    EXPECT_TRUE(stand.resources.valid(other));
    EXPECT_FALSE(stand.resources.texture("tree_impostor_albedo"));
    EXPECT_EQ(stand.resources.allocated_bytes(), 4u);
    EXPECT_FALSE(glIsTexture(albedo));
    EXPECT_FALSE(glIsTexture(normal));
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

void LinkWindProgram(GLuint program, bool shadow) {
    auto source = Read(root / "res/shaders" / (shadow ? "shadow_map.vert" : "instanced_mesh.vert"));
    if (shadow) {
        source.insert(source.find('\n') + 1, "#define LUMIN_SHADOW_CASTER 1\n");
    } else {
        const std::string directive = "#include \"season_ramp.glsl\"";
        source.replace(
            source.find(directive), directive.size(), Read(root / "res/shaders/season_ramp.glsl"));
    }
    const auto* text = source.c_str();
    const auto vertex = glCreateShader(GL_VERTEX_SHADER);
    glShaderSource(vertex, 1, &text, nullptr);
    glCompileShader(vertex);
    glAttachShader(program, vertex);
    glDeleteShader(vertex);
    const char* outputs[] = {"gl_Position", "VS_OUT.PrevWorldPos"};
    glTransformFeedbackVaryings(program, shadow ? 1 : 2, outputs, GL_INTERLEAVED_ATTRIBS);
    glLinkProgram(program);
    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    std::array<char, 512> message{};
    glGetProgramInfoLog(program, static_cast<GLsizei>(message.size()), nullptr, message.data());
    ASSERT_EQ(linked, GL_TRUE) << message.data();
}

TEST(PlantMeshReadback, GrowthAndWindAreIndependentCpuStreams) {
    namespace A = Luminumbra::Authoring;
    const Luminumbra::TestSupport::ScopedTempFile fixture("growth-", ".lmesh");
    const A::LMeshHeader header{A::kLMeshGrowthMagic, 3, 3, {0, 0, 0, 3}};
    const std::array<Vertex, 3> vertices{};
    constexpr auto indices = std::to_array<std::uint32_t>({0, 1, 2});
    constexpr auto wind = std::to_array<A::WindWeights>({{0, 0, 0, 8}, {1, 2, 3, 4}, {9, 8, 7, 6}});
    const auto read = [&](float last) {
        const auto order = std::to_array<float>({0.f, .375f, last});
        std::ofstream file(fixture.Path(), std::ios::binary);
        file.write(reinterpret_cast<const char*>(&header), sizeof(header));
        file.write(reinterpret_cast<const char*>(vertices.data()), sizeof(vertices));
        file.write(reinterpret_cast<const char*>(indices.data()), sizeof(indices));
        file.write(reinterpret_cast<const char*>(wind.data()), sizeof(wind));
        file.write(reinterpret_cast<const char*>(order.data()), sizeof(order));
        file.close();
        return MeshLoader::Read(fixture.Path().string());
    };
    const auto payload = read(1.f);
    ASSERT_TRUE(payload);
    EXPECT_TRUE(std::ranges::equal(payload->wind, wind));
    EXPECT_EQ(payload->growthOrder, (std::vector<float>{0.f, .375f, 1.f}));
    EXPECT_EQ(payload->upload_bytes(), sizeof(vertices) + sizeof(indices) + sizeof(wind));
    EXPECT_FALSE(read(-.25f));
    const auto truncated = sizeof(header) + sizeof(vertices) + sizeof(indices) + sizeof(wind);
    std::filesystem::resize_file(fixture.Path(), truncated);
    EXPECT_FALSE(MeshLoader::Read(fixture.Path().string()));
}

TEST_F(CanopyRender, AuthoredWindWeightsAndBranchPhase) {
    using Wind = std::array<std::uint8_t, 4>;
    constexpr auto weights = std::to_array<Wind>({{0, 0, 0, 0},
                                                  {0, 0, 0, 97},
                                                  {64, 0, 0, 0},
                                                  {128, 0, 0, 0},
                                                  {255, 0, 0, 0},
                                                  {255, 0, 0, 0},
                                                  {0, 128, 0, 0},
                                                  {0, 255, 0, 0},
                                                  {0, 255, 0, 80},
                                                  {0, 0, 128, 0},
                                                  {0, 0, 255, 0},
                                                  {0, 0, 255, 80}});
    std::array<Vertex, weights.size()> vertices{};
    for (auto& vertex : vertices) {
        vertex.pos = {0, 2, 0};
        vertex.norm = {0, 1, 0};
    }
    vertices[5].pos.x = 1;
    const Luminumbra::TestSupport::ScopedTempFile fixture("wind-", ".lmesh");
    {
        std::ofstream file(fixture.Path(), std::ios::binary);
        const Luminumbra::Authoring::LMeshHeader header{
            0x35534d4c, weights.size(), 3, {0, 0, 0, 3}};
        const std::array<std::uint32_t, 3> indices{0, 1, 2};
        file.write(reinterpret_cast<const char*>(&header), sizeof(header));
        file.write(reinterpret_cast<const char*>(vertices.data()), sizeof(vertices));
        file.write(reinterpret_cast<const char*>(indices.data()), sizeof(indices));
        file.write(reinterpret_cast<const char*>(weights.data()), sizeof(weights));
    }
    auto payload = MeshLoader::Read(fixture.Path().string());
    ASSERT_TRUE(payload);
    ASSERT_EQ(payload->wind.size(), weights.size());
    EXPECT_TRUE(std::ranges::equal(payload->wind, weights));
    EXPECT_EQ(payload->upload_bytes(), sizeof(vertices) + sizeof(weights) + 12);
    auto mesh = MeshLoader::Adopt(*payload);
    ASSERT_TRUE(mesh);
    ASSERT_TRUE(mesh->hasWind);
    const auto names = Rhi::Gl::Resources::mesh_names(mesh->geometry());
    ASSERT_NE(names.wind, 0u);
    glBindVertexArray(names.vao);
    const glm::mat4 identity(1);
    for (int i = 0; i < 4; ++i)
        glVertexAttrib4fv(static_cast<GLuint>(3 + i), &identity[i][0]);
    GLuint buffer = 0;
    glCreateBuffers(1, &buffer);
    std::array<float, 7> result{};
    glNamedBufferData(buffer, sizeof(result), nullptr, GL_STREAM_READ);
    glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, buffer);
    glEnable(GL_RASTERIZER_DISCARD);
    std::array<glm::vec3, weights.size()> delta{};
    for (bool shadow : {false, true}) {
        const auto program = glCreateProgram();
        ASSERT_NO_FATAL_FAILURE(LinkWindProgram(program, shadow));
        glUseProgram(program);
        for (const char* key : {"projection", "view", "u_lightSpaceMatrix"})
            glUniformMatrix4fv(glGetUniformLocation(program, key), 1, GL_FALSE, &identity[0][0]);
        glUniform1i(glGetUniformLocation(program, "u_hasWind"), 1);
        glUniform1f(glGetUniformLocation(program, "u_windStrength"), 1);
        glUniform1f(glGetUniformLocation(program, "u_time"), 1);
        glUniform1f(glGetUniformLocation(program, "u_prevTime"), .5f);
        for (std::size_t i = 0; i < weights.size(); ++i) {
            const auto sample = [&] {
                glBeginTransformFeedback(GL_POINTS);
                glDrawArrays(GL_POINTS, static_cast<GLint>(i), 1);
                glEndTransformFeedback();
                glGetNamedBufferSubData(buffer, 0, sizeof(result), result.data());
                return glm::vec3(result[0], result[1], result[2]);
            };
            const auto actual = sample();
            EXPECT_EQ(actual, sample());
            if (shadow) {
                EXPECT_LT(glm::distance(actual - vertices[i].pos, delta[i]), 1e-6f);
            } else {
                delta[i] = actual - vertices[i].pos;
                // A fixed-time reference detects swapped channels and unnormalized uploads.
                const auto expected = [&](float time) {
                    const auto& w = weights[i];
                    const float phase = 6.28318530718f * w[3] / 255.f;
                    const float x = (.060f * w[0] * std::sin(time * 1.3f) +
                                     .018f * w[1] * std::sin(time * 2.7f + phase) +
                                     .007f * w[2] * std::sin(time * 10.1f + phase)) /
                                    255.f;
                    return vertices[i].pos + glm::vec3(x, 0, .6f * x);
                };
                EXPECT_LT(glm::distance(actual, expected(1)), 1e-6f);
                const glm::vec3 previous(result[4], result[5], result[6]);
                EXPECT_LT(glm::distance(previous, expected(.5f)), 1e-6f);
            }
        }
        glUseProgram(0);
        glDeleteProgram(program);
    }
    glDisable(GL_RASTERIZER_DISCARD);
    glDeleteBuffers(1, &buffer);
    EXPECT_EQ(delta[0], glm::vec3(0));
    EXPECT_EQ(delta[1], glm::vec3(0));
    EXPECT_LT(0.f, glm::length(delta[2]));
    EXPECT_LT(glm::length(delta[2]), glm::length(delta[3]));
    EXPECT_LT(glm::length(delta[3]), glm::length(delta[4]));
    EXPECT_LT(glm::distance(delta[4], delta[5]), 1e-6f);
    for (auto i : {6u, 9u}) {
        EXPECT_GT(glm::length(delta[i]), 0.f);
        EXPECT_LT(glm::length(delta[i]), glm::length(delta[i + 1]));
        EXPECT_GT(glm::distance(delta[i + 1], delta[i + 2]), 1e-5f);
    }
}

TEST_F(CanopyRender, RootAndHistoryMatchTheShadowCaster) {
    const auto tree = Load();
    GLuint vao = 0, buffer = 0;
    glCreateVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glCreateBuffers(1, &buffer);
    std::array<float, 7> result{};
    glNamedBufferData(buffer, sizeof(result), nullptr, GL_STREAM_READ);
    glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, buffer);
    const glm::mat4 identity(1);
    for (int i = 0; i < 4; ++i)
        glVertexAttrib4fv(static_cast<GLuint>(3 + i), &identity[i][0]);
    glEnable(GL_RASTERIZER_DISCARD);
    glm::vec3 tip{};
    for (bool shadow : {false, true}) {
        const auto program = glCreateProgram();
        ASSERT_NO_FATAL_FAILURE(LinkWindProgram(program, shadow));
        glUseProgram(program);
        for (const char* key : {"projection", "view", "u_lightSpaceMatrix"})
            glUniformMatrix4fv(glGetUniformLocation(program, key), 1, GL_FALSE, &identity[0][0]);
        glUniform1f(glGetUniformLocation(program, "u_windStrength"), tree.windStrength);
        glUniform1f(glGetUniformLocation(program, "u_time"), 1);
        glUniform1f(glGetUniformLocation(program, "u_prevTime"), 0);
        for (float height : {0.f, 4.f}) {
            glVertexAttrib3f(0, 0, height, 0);
            glBeginTransformFeedback(GL_POINTS);
            glDrawArrays(GL_POINTS, 0, 1);
            glEndTransformFeedback();
            glGetNamedBufferSubData(buffer, 0, sizeof(result), result.data());
            const glm::vec3 actual(result[0], result[1], result[2]);
            const glm::vec3 rest(0, height, 0);
            if (!shadow) {
                EXPECT_EQ(glm::vec3(result[4], result[5], result[6]), rest);
            }
            if (height == 0) {
                EXPECT_EQ(actual, rest);
            } else if (shadow) {
                EXPECT_LT(glm::distance(tip, actual), 1e-6f);
            } else {
                tip = actual;
                EXPECT_GT(glm::distance(tip, rest), .01f);
                EXPECT_LE(glm::distance(tip, rest), tree.windBound);
            }
        }
        glUseProgram(0);
        glDeleteProgram(program);
    }
    glDisable(GL_RASTERIZER_DISCARD);
    glDeleteBuffers(1, &buffer);
    glDeleteVertexArrays(1, &vao);
}

TEST_F(CanopyRender, SameTreeAndSoundOnBothSidesOfEverySwitch) {
    Stand stand;
    ASSERT_TRUE(stand.atlas.drawable()) << stand.atlas.error;
    stand.init();
    stand.plant({});
    Camera camera({0, 0, 27}, {0, 1, 0}, -90, 0);
    Shader caster((root / "res/shaders/shadow_map.vert").string().c_str(),
                  (root / "res/shaders/shadow_map.frag").string().c_str(),
                  {},
                  {"LUMIN_SHADOW_CASTER 1"});
    ASSERT_TRUE(caster.IsValid());
    std::uint64_t site = 0;
    for (const float z : {27.f, 28.f, 47.f, 48.f, 79.f, 80.f, 79.f, 48.f, 47.f, 28.f, 27.f}) {
        camera.Position.z = z;
        const auto counts = stand.draw(camera);
        const auto level = z < 28 ? 0u : z < 48 ? 1u : z < 80 ? 2u : 3u;
        EXPECT_EQ(counts.triangles, stand.tree->triangles[level]);
        EXPECT_EQ(counts.quads, level == 3 ? 1u : 0u);
        const auto sound = stand.pass.canopy_source(camera.Position, true);
        if (!site)
            site = sound.site;
        EXPECT_EQ(sound.site, site);
        EXPECT_EQ(sound.level, level);
        EXPECT_EQ(sound.sound, &stand.tree->sound);
        if (z <= GBufferPass::kTreeCasterMaxDistance) {
            stand.pass.prepare_shadow_casters(stand.ctx, stand.entities, true);
            caster.use();
            caster.setMat4("u_lightSpaceMatrix", glm::mat4(1));
            glEnable(GL_RASTERIZER_DISCARD);
            Capture capture;
            stand.pass.draw_shadow_casters(
                caster,
                {.camera_position = camera.Position,
                 .time_seconds = 1,
                 .cascade = 0,
                 .static_model_texture_array = stand.input.static_model_texture_array,
                 .static_model_tex = stand.input.static_model_tex});
            glDisable(GL_RASTERIZER_DISCARD);
            EXPECT_EQ(capture.counts.triangles, counts.triangles);
            GLfloat wind = 0;
            const auto program = RenderProbe::Program(caster.handle());
            glGetUniformfv(program, glGetUniformLocation(program, "u_windStrength"), &wind);
            EXPECT_FLOAT_EQ(wind, stand.tree->windStrength);
        }
    }
}

TEST_F(CanopyRender, LiveProjectionMovesAllRolesAndRespectsAtlasAvailability) {
    Stand stand;
    ASSERT_TRUE(stand.atlas.drawable()) << stand.atlas.error;
    stand.init();
    stand.plant({});
    Camera camera({0, 0, 3.3f});
    const auto draw = [&](float fov, std::size_t level) {
        camera.Zoom = fov;
        stand.ctx.lod_view =
            LodView::FromProjection(side, camera.GetProjectionMatrix(side, side)[1][1]);
        const auto counts = stand.draw(camera);
        EXPECT_EQ(counts.triangles, stand.tree->triangles.at(level));
        EXPECT_EQ(counts.quads, level == 3 ? 1u : 0u);
        EXPECT_EQ(
            stand.pass.canopy_source(camera.Position, stand.input.tree_impostor_enabled).level,
            level);
    };
    draw(60, 2);
    draw(30, 1);
    camera.Position.z = 10;
    draw(60, 3);
    stand.input.tree_impostor_enabled = false;
    draw(60, 2);
}

TEST_F(CanopyRender, SixteenThousandTreesAndPairedFill) {
    namespace dm = Luminumbra::DeterministicMath;
    constexpr std::size_t count = 16000;
    const float rim = 1.6f * dm::Sqrt(static_cast<float>(count)) + 8;
    std::array<Camera, 3> cameras{Camera({-rim, 2, 0}, {0, 1, 0}, 0, 0),
                                  Camera({0, 240, 0}, {0, 1, 0}, 0, -89),
                                  Camera({-rim, 92, 0}, {0, 1, 0}, 0, -24)};
    const bool query = glfwExtensionSupported("GL_ARB_pipeline_statistics_query") == GLFW_TRUE;
    std::array<GLuint64, 3> baseline{};
    std::vector<glm::vec3> positions;
    for (std::size_t i = 0; i < count; ++i) {
        const float angle = static_cast<float>(i) * 2.39996323f;
        const float radius = 1.6f * dm::Sqrt(static_cast<float>(i));
        positions.emplace_back(radius * dm::Cos(angle), 0, radius * dm::Sin(angle));
    }
    for (bool bound : {false, true}) {
        Stand stand;
        ASSERT_TRUE(stand.atlas.drawable()) << stand.atlas.error;
        stand.init(bound);
        for (const auto& p : positions)
            stand.plant(p);
        for (std::size_t pose = 0; pose < cameras.size(); ++pose) {
            const auto c = stand.draw(cameras[pose], query);
            std::size_t quads = 0, triangles = 0;
            const auto lod = bound ? stand.tree->lod : AuthoredTreeLodConfig(true);
            for (const auto& p : positions) {
                const auto level = static_cast<std::size_t>(
                    SelectTreeLod(glm::distance(cameras[pose].Position, p), lod));
                quads += level == 3;
                triangles += stand.tree->triangles[level];
            }
            std::cout << (bound ? "Bound " : "Legacy ") << pose << " draws " << c.draws
                      << " triangles " << c.triangles << " quads " << c.quads << " fragments "
                      << c.fragments << '\n';
            EXPECT_EQ(c.quads, quads);
            EXPECT_EQ(c.parts, (count - quads) * 3);
            EXPECT_EQ(c.triangles, triangles);
            EXPECT_LE(c.draws, 24u);
            EXPECT_LE(c.triangles, 60000000u);
            if (query) {
                EXPECT_GT(c.fragments, 0u);
                if (bound) {
                    EXPECT_LE(c.fragments, baseline[pose]);
                } else {
                    baseline[pose] = c.fragments;
                }
            }
        }
    }
}
} // namespace
} // namespace CanopyTest
