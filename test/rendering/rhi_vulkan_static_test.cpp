#include "rhi_vulkan_lockstep.h"

#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/GBufferTargets.h"
#include "luminumbra_client/rendering/PerfLeverProbe.h"
#include "luminumbra_client/rendering/SurfaceWeatherFrame.h"
#include "luminumbra_client/rendering/passes/GlassOitPass.h"
#include "luminumbra_client/rendering/passes/StaticDrawPass.h"
#include "luminumbra_client/rendering/rhi/PassResources.h"
#include "luminumbra_client/rendering/rhi/SceneTextures.h"
#include "pass_resource_probe.h"

#include <glm/ext/matrix_clip_space.hpp>
#include <glm/ext/matrix_transform.hpp>
#include <glm/gtc/matrix_inverse.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <luminumbra/rendering/RenderView.h>
#include <luminumbra/rendering/StaticScene.h>

namespace VulkanTest {
namespace {

using Snapshot = std::shared_ptr<const StaticDrawSnapshot>;

// The real pass for authored models, drawing into a scene of its own.
class RhiVulkanStatic : public VulkanLockstep {
protected:
    static constexpr int wide = 64, high = 32;

    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(VulkanLockstep::SetUp());
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        glViewport(0, 0, wide, high);
        glDisable(GL_BLEND);
        glDisable(GL_DITHER);
        image_tolerance = 4e-3f;
        CreateGBufferTargets(scene, registry, wide, high, true);
        ASSERT_TRUE(scene.target && scene.authored());
        clear();
        pass = std::make_unique<StaticDrawPass>(LUMINUMBRA_SOURCE_ROOT);
    }
    void TearDown() override {
        pass.reset();
        DestroyGBufferTargets(scene, registry);
        VulkanLockstep::TearDown();
    }

    void clear() {
        const std::array<float, 4> nothing{};
        for (std::size_t i = 0; i < scene.images.size(); ++i) {
            const auto name = Resources::name(registry, scene.images[i]);
            const bool depth = scene.images[i] == scene.depth();
            glClearTexImage(
                name, 0, depth ? GL_DEPTH_COMPONENT : GL_RGBA, GL_FLOAT, nothing.data());
        }
    }

    // A larger zoom shows the same scene from closer by.
    RenderView view() const {
        RenderViewDescription description;
        description.width = wide;
        description.height = high;
        description.revision = 1;
        description.near_plane = 1;
        description.far_plane = 9;
        const auto projection =
            glm::orthoRH_ZO(-4. / zoom, 4. / zoom, -2. / zoom, 2. / zoom, 9., 1.);
        std::copy_n(glm::value_ptr(projection), 16, description.projection.begin());
        return RenderView::Validate(description);
    }

    // A low pyramid without a base. A wrong winding shows its inside.
    static std::shared_ptr<StaticMesh> pyramid(const char* name, bool worn = false) {
        auto mesh = std::make_shared<StaticMesh>();
        mesh->identity = name;
        const std::array<glm::vec3, 4> corners{{{-1, -1, 0}, {1, -1, 0}, {1, 1, 0}, {-1, 1, 0}}};
        const glm::vec3 tip(.2f, .1f, .5f);
        for (std::size_t side = 0; side < 4; ++side) {
            const std::array points{corners[side], corners[(side + 1) % 4], tip};
            const auto normal =
                glm::normalize(glm::cross(points[1] - points[0], points[2] - points[0]));
            for (const auto& at : points) {
                mesh->indices.push_back(static_cast<std::uint32_t>(mesh->vertices.size()));
                mesh->vertices.push_back({{at.x, at.y, at.z},
                                          {normal.x, normal.y, normal.z},
                                          {at.x * .5f + .5f, at.y * .5f + .5f}});
                if (worn)
                    mesh->wear.push_back({static_cast<std::uint8_t>(60 * side),
                                          static_cast<std::uint8_t>(200 - 40 * side),
                                          180,
                                          static_cast<std::uint8_t>(30 + 50 * side)});
            }
        }
        return mesh;
    }

    static std::shared_ptr<StaticMaterial> material(const char* name) {
        auto result = std::make_shared<StaticMaterial>();
        result->identity = name;
        result->base_color = {.8, .5, .3, 1};
        result->metallic = .2;
        result->roughness = .6;
        return result;
    }

    // A checkerboard, with every smaller image down to one pixel.
    static StaticTextureBinding checks(const char* name,
                                       std::array<std::uint8_t, 4> one,
                                       std::array<std::uint8_t, 4> other,
                                       StaticEncoding encoding = StaticEncoding::Linear,
                                       std::uint32_t edge = 8) {
        auto texture = std::make_shared<StaticTexture>();
        texture->identity = name;
        texture->encoding = encoding;
        for (auto size = edge; size; size /= 2) {
            StaticMip mip{size, size, {}};
            for (std::uint32_t y = 0; y < size; ++y)
                for (std::uint32_t x = 0; x < size; ++x) {
                    const auto& pixel = (x / 2 + y / 2) % 2 ? one : other;
                    mip.rgba8.insert(mip.rgba8.end(), pixel.begin(), pixel.end());
                }
            texture->mips.push_back(std::move(mip));
        }
        StaticTextureBinding binding;
        binding.texture = std::move(texture);
        return binding;
    }
    static StaticTextureBinding& map(StaticMaterial& material, StaticTextureRole role) {
        return material.textures[static_cast<std::size_t>(role)];
    }

    static StaticDraw place(std::shared_ptr<const StaticMesh> mesh,
                            std::shared_ptr<const StaticMaterial> material,
                            const glm::dmat4& model) {
        StaticDraw result;
        result.key = {"instance", "node", 0};
        result.mesh = std::move(mesh);
        result.material = std::move(material);
        const auto normal = glm::inverseTranspose(glm::dmat3(model));
        std::copy_n(glm::value_ptr(model), 16, result.model.begin());
        std::copy_n(glm::value_ptr(normal), 9, result.normal.begin());
        result.reverse_front_face = glm::determinant(glm::dmat3(model)) < 0;
        return result;
    }
    static glm::dmat4 at(double x, double depth = -4, glm::dvec3 size = {1, 1, 1}) {
        return glm::scale(glm::translate(glm::dmat4(1), glm::dvec3(x, 0, depth)), size);
    }
    static Snapshot snapshot(std::vector<StaticDraw> draws) {
        auto result = std::make_shared<StaticDrawSnapshot>();
        static std::uint64_t revision = 0;
        result->revision = ++revision;
        for (std::size_t i = 0; i < draws.size(); ++i)
            draws[i].key.primitive_index = static_cast<std::uint32_t>(i);
        result->draws = std::move(draws);
        return result;
    }

    StaticDrawStats render(const Snapshot& given, const StaticCallerState* caller = nullptr) {
        const auto before = static_scenes();
        StaticDrawStats stats;
        lockstep([&] { stats = pass->Render(view(), given, scene, false, caller); });
        EXPECT_EQ(static_scenes(), before + 1);
        return stats;
    }
    float covered() {
        const auto depth = gl_values(scene.depth());
        const auto hit = std::ranges::count_if(depth, [](float value) { return value > 0; });
        return static_cast<float>(hit) / static_cast<float>(depth.size());
    }
    StaticCallerState caller_state() const {
        StaticCallerState state;
        state.draw_framebuffer = Resources::name(registry, scene.target);
        state.depth = PassDepthState::QueryExternal();
        return state;
    }

    GBuffer scene;
    std::unique_ptr<StaticDrawPass> pass;
    double zoom = 1;
};

TEST_F(RhiVulkanStatic, MatchesOpaqueCutMirroredAndTwoSidedModels) {
    const auto mesh = pyramid("shape");
    auto cut = material("cut");
    cut->alpha_mode = StaticAlphaMode::Mask;
    map(*cut, StaticTextureRole::BaseColor) =
        checks("holes", {255, 255, 255, 255}, {40, 200, 90, 0}, StaticEncoding::Srgb);
    auto both = material("both sides");
    both->double_sided = true;
    const auto stats = render(snapshot({
        place(mesh, material("plain"), at(-3)),
        place(mesh, cut, at(-1)),
        place(mesh, material("mirrored"), at(1, -4, {-1, 1, 1})),
        place(mesh, both, glm::rotate(at(3), 3.0, glm::dvec3(0, 1, 0))),
    }));
    EXPECT_EQ(stats.draws, 4u);
    EXPECT_EQ(stats.uploaded_meshes, 1u);
    // The four shapes fill half of the picture when nothing is cut away.
    EXPECT_GT(covered(), .4f);
    EXPECT_LT(covered(), .5f) << "the holes were filled";
}

TEST_F(RhiVulkanStatic, RepeatedMaterialsKeepAllAttachments) {
    const auto mesh = pyramid("plain");
    auto cut = material("cut");
    cut->alpha_mode = StaticAlphaMode::Mask;
    cut->wear.enabled = true;
    cut->wear.edge_gain = .75;
    cut->wear.layer_albedo = {.3, .8, .1};
    map(*cut, StaticTextureRole::BaseColor) =
        checks("holes", {255, 255, 255, 255}, {40, 200, 90, 0}, StaticEncoding::Srgb);
    auto mirrored = place(mesh, cut, at(-1, -4, {-1, 1, 1}));
    mirrored.variation.dirt = .7f;
    const auto given = snapshot({place(mesh, cut, at(-3)),
                                 mirrored,
                                 place(pyramid("worn", true), cut, at(1)),
                                 place(mesh, material("opaque"), at(3))});
    const auto capture = [&](bool reuse) {
        const auto switches = PerfLeverSwitches::Parse(reuse ? "" : "draw_submission_reuse");
        const PerfLeverProbe::Queries ids{};
        PerfLeverProbe arm(switches, ids, [](std::uint32_t) {});
        clear();
        EXPECT_EQ(render(given).draws, 4u);
        EXPECT_EQ(arm.vulkan_material_view_builds, reuse ? 2u : 4u);
        EXPECT_GT(covered(), .3f);
        EXPECT_LT(covered(), .5f);
        std::vector<std::vector<float>> images;
        for (const auto handle : scene.images) {
            images.push_back(gl_values(handle));
            images.push_back(vulkan_values(handle));
            EXPECT_FALSE(images.back().empty());
            if (handle == scene.position()) {
                // RGB32F has an unused fourth channel in the Vulkan mirror.
                auto& position = images.back();
                for (std::size_t i = 3; i < position.size(); i += 4) {
                    position[i] = 0;
                }
            }
        }
        return images;
    };
    const auto original = capture(false);
    EXPECT_EQ(capture(true), original);
}

TEST_F(RhiVulkanStatic, MatchesEveryMapAndItsPlacement) {
    auto full = material("full");
    full->emissive = {.5, .4, .3};
    full->emissive_strength = 2;
    map(*full, StaticTextureRole::BaseColor) =
        checks("base", {230, 60, 40, 255}, {40, 90, 220, 255}, StaticEncoding::Srgb);
    map(*full, StaticTextureRole::MetallicRoughness) =
        checks("surface", {255, 60, 200, 255}, {255, 220, 20, 255});
    map(*full, StaticTextureRole::Normal) =
        checks("normal", {170, 128, 240, 255}, {90, 150, 235, 255});
    map(*full, StaticTextureRole::Occlusion) =
        checks("occlusion", {90, 90, 90, 255}, {240, 240, 240, 255});
    map(*full, StaticTextureRole::Emissive) =
        checks("emission", {255, 0, 0, 255}, {0, 255, 80, 255}, StaticEncoding::Srgb);
    auto moved = std::make_shared<StaticMaterial>(*full);
    moved->identity = "moved";
    auto& base = map(*moved, StaticTextureRole::BaseColor);
    base.offset = {.25, .1};
    base.scale = {2, 3};
    base.rotation = .4;
    base.sampler = {33071, 33648, 9984, 9728};
    const auto mesh = pyramid("shape");
    const auto stats =
        render(snapshot({place(mesh, full, at(-1.5)), place(mesh, moved, at(1.5, -5))}));
    EXPECT_EQ(stats.uploaded_textures, 5u);
}

TEST_F(RhiVulkanStatic, MatchesWearAndFinishes) {
    auto worn = material("worn");
    worn->wear = {.enabled = true,
                  .edge_gain = .9,
                  .edge_threshold = .3,
                  .grime_gain = .8,
                  .grime_threshold = .2,
                  .layer_albedo = {.9, .8, .7},
                  .layer_roughness = .3,
                  .layer_metallic = 1,
                  .grime_color = {.2, .15, .1},
                  .grime_roughness = .4,
                  .cavity_ao = .5,
                  .macro_amplitude = .2,
                  .macro_scale = 2};
    auto coat = material("coat");
    coat->finish.kind = StaticFinishKind::Coat;
    coat->finish.coat = .7;
    auto wax = material("wax");
    wax->finish.kind = StaticFinishKind::Subsurface;
    render(snapshot({
        place(pyramid("worn shape", true), worn, at(-3)),
        place(pyramid("shape"), worn, at(-1)),
        place(pyramid("shape"), coat, at(1)),
        place(pyramid("shape"), wax, at(3)),
    }));
}

TEST_F(RhiVulkanStatic, EquipmentAndCameraMoveIndependentlyInRenderPixels) {
    auto given = std::make_shared<StaticDrawSnapshot>();
    given->revision = 1;
    given->draws.push_back(place(pyramid("gear"), material("leather"), at(0)));
    given->equipment_count = 1;
    auto caller = caller_state();
    const auto projection = glm::make_mat4(view().projection().data());
    caller.temporal = StaticTemporalView{projection, projection, {}};
    const auto check = [&](float x, float y, std::size_t updates) {
        clear();
        const auto stats = render(given, &caller);
        EXPECT_EQ(stats.draws, 1u);
        EXPECT_EQ(stats.updated_instances, updates);
        const auto depth = gl_values(scene.depth());
        const auto motion = gl_values(scene.motion());
        constexpr auto centre = (high / 2) * wide + wide / 2;
        ASSERT_EQ(depth.size(), std::size_t(wide * high));
        ASSERT_EQ(motion.size(), depth.size() * 2);
        ASSERT_GT(depth[centre], 0.f);
        EXPECT_NEAR(motion[centre * 2], x, 1e-3f);
        EXPECT_NEAR(motion[centre * 2 + 1], y, 1e-3f);
    };
    check(0, 0, 1);
    given->draws.front().model[12] = .5;
    given->draws.front().model[13] = .25;
    check(-4, 2, 1);
    caller.temporal->previous_view_projection[3][0] += .125f;
    caller.temporal->previous_view_projection[3][1] += .125f;
    check(4, -2, 0);
    given->draws.front().shadow_only = true;
    clear();
    EXPECT_EQ(render(given, &caller).draws, 0u);
    EXPECT_FLOAT_EQ(covered(), 0.f);
}

TEST_F(RhiVulkanStatic, MatchesModelsThatSway) {
    const auto still = pyramid("still");
    const auto leaves = pyramid("leaves");
    for (std::size_t i = 0; i < leaves->vertices.size(); ++i)
        leaves->wind.push_back({255, 200, 90, static_cast<std::uint8_t>(20 * i)});
    const auto given = snapshot(
        {place(still, material("plain"), at(-2)), place(leaves, material("plain"), at(2))});
    auto caller = caller_state();
    caller.wind = StaticWind{.time = 1.2f, .previous_time = 1.0f, .strength = 0};
    render(given, &caller);
    const auto calm = gl_values(scene.depth());
    clear();
    caller.wind->strength = 6;
    render(given, &caller);
    EXPECT_NE(gl_values(scene.depth()), calm) << "nothing moved";
}

TEST_F(RhiVulkanStatic, MatchesCloseUpGrain) {
    zoom = 24;
    auto draws = std::vector{place(pyramid("shape"), material("bare"), at(.1, -2))};
    const auto picture = [&](StaticGrain grain) {
        auto surface = material("surface");
        surface->identity += std::to_string(int(grain));
        surface->grain = grain;
        draws[0].material = surface;
        draws[0].world_bounds = {{-.9, -1, -2}, {1.1, 1, -1.5}};
        clear();
        render(snapshot(draws));
        return gl_values(scene.normal());
    };
    const auto bare = picture(StaticGrain::None);
    for (const auto grain :
         {StaticGrain::Cloth, StaticGrain::Wood, StaticGrain::Leather, StaticGrain::Stone})
        EXPECT_NE(picture(grain), bare) << int(grain);
    // The next plain model does not keep the relief of the last one.
    EXPECT_EQ(picture(StaticGrain::None), bare);
}

TEST_F(RhiVulkanStatic, SkipsWhatTheCameraCannotSee) {
    const auto mesh = pyramid("shape");
    auto seen = place(mesh, material("plain"), at(0));
    seen.world_bounds = {{-1, -1, -4}, {1, 1, -3.5}};
    auto hidden = place(mesh, material("plain"), at(30));
    hidden.world_bounds = {{29, -1, -4}, {31, 1, -3.5}};
    auto caller = caller_state();
    caller.frustum_cull = true;
    const auto stats = render(snapshot({seen, hidden}), &caller);
    EXPECT_EQ(stats.draws, 1u);
    EXPECT_EQ(stats.culled, 1u);
    EXPECT_GT(covered(), 0);
}

TEST_F(RhiVulkanStatic, MatchesTheMaterialLibrary) {
    auto library = std::make_shared<StaticTextureArray>();
    library->identity = "library";
    library->edge = 4;
    library->entries = 2;
    const auto fill = [](std::vector<std::uint8_t>& pixels, std::size_t layers) {
        for (std::size_t i = 0; i < layers * 4 * 4 * 4; ++i)
            pixels.push_back(static_cast<std::uint8_t>(60 + (i * 37 + i / 64 * 50) % 190));
    };
    fill(library->base_srgb8_alpha8, 2);
    fill(library->data_rgba8, 4);
    std::vector<StaticDraw> draws;
    const auto mesh = pyramid("shape");
    for (std::uint32_t entry = 0; entry < 2; ++entry) {
        auto tile = material(entry ? "second" : "first");
        tile->library = library;
        tile->library_entry = entry;
        if (entry)
            tile->strip_v = {.25f, .5f};
        draws.push_back(place(mesh, tile, at(entry ? 1.5 : -1.5)));
    }
    render(snapshot(std::move(draws)));
}

TEST_F(RhiVulkanStatic, SamplesLinearLibraryData) {
    auto library = std::make_shared<StaticTextureArray>();
    library->identity = "linear data";
    library->edge = 4;
    library->entries = 1;
    constexpr std::size_t plane = 4 * 4 * 4;
    library->base_srgb8_alpha8.assign(plane, 128);
    library->data_rgba8.assign(2 * plane, 128);
    for (std::size_t i = 2; i < plane; i += 4) {
        library->data_rgba8[i] = 255;
    }
    auto tile = material("tile");
    tile->library = library;
    tile->metallic = 1;
    ASSERT_EQ(render(snapshot({place(pyramid("shape"), tile, at(0))})).draws, 1u);
    const auto depth = gl_values(scene.depth());
    const auto values = gl_values(scene.material());
    ASSERT_EQ(values.size(), 2 * depth.size());
    std::size_t hits = 0;
    for (std::size_t i = 0; i < depth.size(); ++i) {
        if (depth[i] > 0) {
            ++hits;
            EXPECT_NEAR(values[2 * i], 128.f / 255.f, .002f) << "metal";
            EXPECT_NEAR(values[2 * i + 1], 128.f / 255.f, .002f) << "occlusion";
        }
    }
    EXPECT_GT(hits, 0u);
}

TEST_F(RhiVulkanStatic, MatchesCompressedImages) {
    // One block of BC1: two colours, and each pixel picks one of four mixes.
    const std::vector<std::uint8_t> block{0x00, 0xf8, 0x1f, 0x00, 0xe4, 0x1b, 0xb1, 0x4e};
    auto image = std::make_shared<StaticTexture>();
    image->identity = "packed";
    image->encoding = StaticEncoding::Srgb;
    image->storage = StaticStorage::Bc1;
    for (std::uint32_t size = 4; size; size /= 2)
        image->mips.push_back({size, size, block});
    auto packed = material("packed");
    map(*packed, StaticTextureRole::BaseColor).texture = std::move(image);
    const auto stats = render(snapshot({place(pyramid("shape"), packed, at(0))}));
    EXPECT_EQ(stats.uploaded_textures, 1u);
}

TEST_F(RhiVulkanStatic, UploadsOnceAndDrawsTheNextScene) {
    const auto mesh = pyramid("shape");
    const auto first = snapshot({place(mesh, material("one"), at(-2))});
    EXPECT_EQ(render(first).uploaded_meshes, 1u);
    clear();
    EXPECT_EQ(render(first).uploaded_meshes, 0u);
    clear();
    const auto next = snapshot({place(mesh, material("one"), at(2)),
                                place(pyramid("other"), material("two"), at(-2, -5))});
    EXPECT_EQ(render(next).uploaded_meshes, 1u);
}

TEST_F(RhiVulkanStatic, MatchesASmallTexturePool) {
    auto detailed = material("detailed");
    map(*detailed, StaticTextureRole::BaseColor) =
        checks("big", {230, 60, 40, 255}, {40, 90, 220, 255}, StaticEncoding::Srgb, 64);
    const auto given = snapshot({place(pyramid("shape"), detailed, at(0))});
    auto caller = caller_state();
    const auto full = render(given, &caller);
    EXPECT_EQ(full.residency.dropped, 0u);
    caller.texture_pool.budget = 2048;
    clear();
    const auto reduced = render(given, &caller);
    EXPECT_GT(reduced.residency.dropped, 0u);
    EXPECT_LT(reduced.residency.bytes, full.residency.bytes);
    clear();
    EXPECT_GT(render(given, &caller).residency.bias, 0u);
}

TEST_F(RhiVulkanStatic, MatchesWeatherWhenTheFirstModelStaysTheSame) {
    SurfaceWeatherFrame weather;
    weather.profiles["matte_dielectric"] = {.8f, .6f, .7f, .5f};
    weather.profiles["painted_worn_metal"] = {.5f, .3f, .4f, .6f};
    weather.history = {.7f, .5f, .3f, .2f};
    auto caller = caller_state();
    caller.surface_weather = &weather;
    const auto given = snapshot({place(pyramid("shape"), material("wet"), at(0))});
    render(given, &caller);
    const auto wet = gl_values(scene.albedo());
    clear();
    render(given, &caller);
    EXPECT_EQ(gl_values(scene.albedo()), wet);
}

// The ground is not part of the draw command. It stays in its place between draws.
TEST_F(RhiVulkanStatic, MatchesSoilAtTheFootOfAModel) {
    constexpr int size = 8;
    std::vector<glm::vec4> ground;
    for (int i = 0; i < size * size; ++i)
        ground.emplace_back(.1f + .1f * float(i % size), .9f, .1f * float(i / size), i % 3 * .1f);
    Rhi::SceneTextures on_opengl(registry);
    RenderResourceRegistry own;
    Rhi::SceneTextures on_vulkan(own);
    ASSERT_TRUE(on_opengl.upload_ground_patch(ground, size));
    on_opengl.bind_ground_patch();
    {
        const Rhi::DeviceScope scope(*draws);
        ASSERT_TRUE(on_vulkan.upload_ground_patch(ground, size));
        on_vulkan.bind_ground_patch();
    }
    SurfaceWeatherFrame weather;
    weather.profiles["matte_dielectric"] = {.8f, .6f, .7f, .5f};
    weather.profiles["painted_worn_metal"] = {.5f, .3f, .4f, .6f};
    auto caller = caller_state();
    caller.surface_weather = &weather;
    const auto given = snapshot({place(pyramid("shape"), material("post"), at(0))});
    render(given, &caller);
    const auto clean = gl_values(scene.albedo());
    clear();
    weather.contact = {0, 0, 28, 1};
    render(given, &caller);
    EXPECT_NE(gl_values(scene.albedo()), clean) << "no soil reached the model";
}

TEST_F(RhiVulkanStatic, RejectedCastersReleaseTheirSourcesAndRetryOnBothDevices) {
    const auto resident = snapshot({place(pyramid("resident"), material("solid"), at(0))});
    ASSERT_EQ(render(resident).uploaded_meshes, 1u);
    const auto prepare = [&](const Snapshot& given) {
        StaticDrawStats stats;
        lockstep([&] { stats = pass->PrepareCasters(view(), given, {}); });
        return stats;
    };
    const auto equipment = [](bool bad_mesh, bool bad_image) {
        auto mesh = pyramid("replacement equipment mesh");
        auto image = std::make_shared<StaticTexture>();
        image->identity = "replacement equipment image";
        image->mips = {{1, 1, {255, 255, 255, 255}}};
        if (bad_mesh)
            mesh->indices.front() = static_cast<std::uint32_t>(mesh->vertices.size());
        if (bad_image)
            image->mips.front().rgba8.pop_back();
        auto cut = material("masked");
        cut->alpha_mode = StaticAlphaMode::Mask;
        cut->textures.front().texture = image;
        auto result = std::make_shared<StaticDrawSnapshot>();
        result->draws.push_back(place(mesh, cut, at(0)));
        result->equipment_count = 1;
        return result;
    };
    for (const bool bad_mesh : {true, false}) {
        std::weak_ptr<const StaticMesh> mesh;
        std::weak_ptr<const StaticTexture> texture;
        {
            const auto bad = equipment(bad_mesh, !bad_mesh);
            mesh = bad->draws.front().mesh;
            texture = bad->draws.front().material->textures.front().texture;
            expect_accepted = false;
            const auto before = compared();
            EXPECT_THROW(prepare(bad), std::invalid_argument);
            EXPECT_EQ(compared(), before + 1);
            expect_accepted = true;
        }
        EXPECT_TRUE(mesh.expired());
        EXPECT_TRUE(texture.expired());
        clear();
        const auto kept = render(resident);
        EXPECT_EQ(kept.uploaded_meshes, 0u);
        EXPECT_GT(covered(), 0);
    }
    const auto retry = equipment(false, false);
    const auto prepared = prepare(retry);
    EXPECT_EQ(prepared.uploaded_meshes, 1u);
    EXPECT_EQ(prepared.uploaded_textures, 1u);
    clear();
    const auto camera = render(retry);
    EXPECT_EQ(camera.uploaded_meshes, 1u);
    EXPECT_EQ(camera.uploaded_textures, 1u);
    EXPECT_GT(covered(), 0);
    EXPECT_EQ(render(retry).uploaded_textures, 0u);
}

TEST_F(RhiVulkanStatic, RefusesABadModelBeforeDrawingAnything) {
    auto broken = std::make_shared<StaticMaterial>(*material("broken"));
    broken->roughness = 2;
    const auto mesh = pyramid("shape");
    expect_accepted = false;
    EXPECT_THROW(
        render(snapshot({place(mesh, material("good"), at(-2)), place(mesh, broken, at(2))})),
        std::invalid_argument);
    EXPECT_EQ(covered(), 0);
    expect_accepted = true;
    EXPECT_EQ(render(snapshot({place(mesh, material("good"), at(-2))})).draws, 1u);
}

TEST_F(RhiVulkanStatic, RefusesSrgbDataMaps) {
    const auto mesh = pyramid("shape");
    for (const auto role : {StaticTextureRole::Normal,
                            StaticTextureRole::MetallicRoughness,
                            StaticTextureRole::Occlusion,
                            StaticTextureRole::Thickness,
                            StaticTextureRole::Transmission}) {
        SCOPED_TRACE(static_cast<int>(role));
        auto tile = material("bad encoding");
        map(*tile, role) =
            checks("data", {128, 128, 255, 255}, {64, 64, 192, 255}, StaticEncoding::Srgb);
        expect_accepted = false;
        EXPECT_THROW(render(snapshot({place(mesh, tile, at(0))})), std::invalid_argument);
        EXPECT_EQ(covered(), 0);
    }
    expect_accepted = true;
    EXPECT_EQ(render(snapshot({place(mesh, material("good"), at(0))})).draws, 1u);
}

// Blended models are prepared here and drawn by the glass pass after lighting.
TEST_F(RhiVulkanStatic, MatchesAuthoredGlass) {
    constexpr Rhi::Extent extent{wide, high};
    auto pane = material("pane");
    pane->alpha_mode = StaticAlphaMode::Blend;
    pane->base_color = {.4, .8, .6, .6};
    auto optical = std::make_shared<StaticMaterial>(*pane);
    optical->identity = "optical";
    optical->base_color[3] = 1;
    optical->metallic = 0;
    optical->glass = StaticGlassVolume{.transmission = .8,
                                       .thickness = .2,
                                       .attenuation_distance = .5,
                                       .attenuation_color = {.9, .7, .5}};
    map(*optical, StaticTextureRole::Transmission) =
        checks("transmission", {255, 0, 0, 255}, {90, 0, 0, 255});
    const auto mesh = pyramid("shape");
    const auto given = snapshot({place(mesh, material("solid"), at(-3)),
                                 place(mesh, pane, at(-.5)),
                                 place(mesh, optical, at(1.5, -4, {-1, 1, 1}))});
    const auto stats = render(given);
    EXPECT_EQ(stats.draws, 1u);
    EXPECT_EQ(stats.glass.draws, 2u);
    // The mirror looks images up in the shared registry, so the lit frame takes the G-buffer's
    // place.
    DestroyGBufferTargets(scene, registry);
    const auto image = [&](const char* key, Rhi::ColorFormat format) {
        return Resources::name(
            registry,
            Rhi::create_color(registry, key, extent, format, Rhi::Sampling::NearestRepeat, key));
    };
    const auto color = image("lighting_color", Rhi::ColorFormat::RGBA16);
    const auto motion = image("gbuffer_motion", Rhi::ColorFormat::RG16);
    const auto opaque = image("lighting_opaque_color", Rhi::ColorFormat::RGBA16);
    TextureDesc desc;
    desc.width = wide;
    desc.height = high;
    desc.format = Rhi::StorageFormat::Depth32F;
    desc.min_filter = desc.mag_filter = Rhi::SamplerFilter::Nearest;
    const auto depth = Resources::name(registry, registry.create_texture("gbuffer_depth", desc));
    ASSERT_TRUE(color && motion && opaque && depth);
    ASSERT_TRUE(Rhi::create_depth(registry, "lighting_depth", extent, "lighting.depth"));
    ASSERT_TRUE(Rhi::create_color_target(
        registry, "lighting_fbo", "lighting_color", "lighting", "lighting_depth"));
    const std::array<float, 4> light{.3f, .5f, .2f, 1}, still{};
    for (const auto name : {color, opaque})
        glClearTexImage(name, 0, GL_RGBA, GL_FLOAT, light.data());
    glClearTexImage(motion, 0, GL_RG, GL_FLOAT, still.data());
    glClearTexImage(depth, 0, GL_DEPTH_COMPONENT, GL_FLOAT, still.data());
    glDepthMask(GL_TRUE);
    glClearNamedFramebufferfv(
        Resources::target_name(registry, "lighting_fbo"), GL_DEPTH, 0, still.data());

    const auto corners =
        std::to_array<float>({-1, -1, 0, 0, 0, 1, -1, 0, 1, 0, -1, 1, 0, 0, 1, 1, 1, 0, 1, 1});
    GLuint array = 0, buffer = 0;
    glCreateVertexArrays(1, &array);
    glCreateBuffers(1, &buffer);
    glNamedBufferStorage(buffer, sizeof(corners), corners.data(), 0);
    glVertexArrayVertexBuffer(array, 0, buffer, 0, 5 * sizeof(float));
    for (const GLuint slot : {0u, 1u}) {
        glEnableVertexArrayAttrib(array, slot);
        glVertexArrayAttribFormat(
            array, slot, slot ? 2 : 3, GL_FLOAT, GL_FALSE, slot * 3 * sizeof(float));
        glVertexArrayAttribBinding(array, slot, 0);
    }

    Camera camera{glm::vec3(0, 0, 100)};
    RenderContext context;
    context.registry = &registry;
    context.camera = &camera;
    context.screen_width = context.internal_width = wide;
    context.screen_height = context.internal_height = high;
    context.projection = glm::make_mat4(view().projection().data());
    context.prev_view_proj = context.projection;
    context.fullscreen = Resources::fullscreen_inputs(registry, array);
    context.motion_vectors = RenderProbe::Texture(context, "motion_vectors", motion);
    GlassOitPass glass;
    ASSERT_TRUE(glass.prewarm(context, LUMINUMBRA_SOURCE_ROOT));
    const auto before = gl_values(context.fullscreen.scene.color);
    std::vector<GlassPaneItem> panes;
    GlassOitPassInput input{&panes, {}, LUMINUMBRA_SOURCE_ROOT, {}};
    input.meshes.authored = stats.glass;
    lockstep([&] {
        glass.execute_accum(context, input);
        glass.execute_resolve(context, input);
    });
    EXPECT_NE(gl_values(context.fullscreen.scene.color), before);
    glass.destroy_targets();
    glDeleteVertexArrays(1, &array);
    glDeleteBuffers(1, &buffer);
}

} // namespace
} // namespace VulkanTest
