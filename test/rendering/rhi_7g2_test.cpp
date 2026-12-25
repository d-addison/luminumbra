#include "../support/UniqueTempPath.h"
#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "pass_resource_probe.h"
#include "player/BodyView.h"
#include "rendering/Mesh.h"
#include "rendering/passes/ShadowPass.h"
#include "rendering/rhi/DebugGroups.h"
#include "rhi_7g_fixture.h"
#include "synthetic_mesh_fixture.h"
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <memory>
#include <utility>
#include <vector>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using Player = luminumbra::animation::AnimationPlayerComponent;
using TestSupport::DeferredScene;

struct SkinProbe {
    static inline PFNGLDRAWELEMENTSPROC draw;
    static inline unsigned draws;
    static inline GLuint expected_palette, expected_array;
    static void APIENTRY submit(GLenum mode, GLsizei count, GLenum type, const void* offset) {
        EXPECT_EQ(mode, GL_TRIANGLES);
        EXPECT_EQ(count, 6);
        EXPECT_EQ(type, GL_UNSIGNED_INT);
        EXPECT_EQ(offset, nullptr);
        GLint bound = 0;
        glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, 0, &bound);
        EXPECT_EQ(static_cast<GLuint>(bound), expected_palette);
        glGetIntegeri_v(GL_TEXTURE_BINDING_2D_ARRAY, 3, &bound);
        EXPECT_EQ(static_cast<GLuint>(bound), expected_array);
        const auto attribute = [](GLuint index, GLenum key) {
            GLint value = -1;
            glGetVertexAttribiv(index, key, &value);
            return value;
        };
        for (const auto index : {3u, 4u}) {
            EXPECT_EQ(attribute(index, GL_VERTEX_ATTRIB_ARRAY_TYPE), GL_UNSIGNED_BYTE);
            EXPECT_EQ(attribute(index, GL_VERTEX_ATTRIB_ARRAY_SIZE), 4);
            EXPECT_EQ(attribute(index, GL_VERTEX_ATTRIB_ARRAY_STRIDE), 40);
            EXPECT_EQ(attribute(index, GL_VERTEX_ATTRIB_ARRAY_INTEGER), index == 3);
            EXPECT_EQ(attribute(index, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED), index == 4);
        }
        EXPECT_EQ(DeferredScene::state(GL_DEPTH_FUNC), GL_GREATER);
        ++draws;
        draw(mode, count, type, offset);
    }
    SkinProbe(GLuint palette, GLuint array) {
        expected_palette = palette;
        expected_array = array;
        draws = 0;
        draw = std::exchange(glad_glDrawElements, submit);
    }
    ~SkinProbe() {
        glad_glDrawElements = draw;
    }
};

struct SkinScene : DeferredScene {
    TestSupport::ScopedTempFile asset{"rhi-skin-", ".lmesh"};
    const std::string key = asset.Path().filename().string();
    GLuint skin = 0;
    entt::entity visible{};
    unsigned draws = 0;
    explicit SkinScene(TestSupport::MigrationCapture& output, bool withLods = false)
        : DeferredScene(output) {
        pass.init_skinned_mesh(input.root_path);
        luminumbra::test::WriteTwoBoneMesh(asset.Path(), withLods);
        // Rotate the off-centre sphere onto the camera axis. The second
        // actor's origin passes this plane, but its rotated sphere does not.
        planes[0] = {0, 1, 0, 1.25f};
        for (const bool show : {true, false}) {
            const auto actor = entities.create();
            auto& transform = entities.emplace<Components::TransformComponent>(actor);
            transform.position = {0, show ? -4.f : 0.f, -3};
            transform.rotation =
                glm::angleAxis(glm::radians(show ? 90.f : -90.f), glm::vec3(0, 0, 1));
            auto& mesh = entities.emplace<Components::SkinnedMeshComponent>(actor);
            mesh.meshPath = key;
            mesh.materialId = show ? 17u : 23u;
            mesh.tintR = .5f;
            entities.emplace<Player>(actor).palette = pose(false);
            if (show)
                visible = actor;
        }
        pass.prepare_meshes(entities, asset.Path().parent_path(), UploadPresentation::Settled);
        constexpr std::array<Color, 3> textures{
            {{255, 0, 255, 255}, {88, 172, 224, 255}, {227, 128, 210, 255}}};
        glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &skin);
        glTextureStorage3D(skin, 1, GL_RGBA8, 1, 1, 3);
        glTextureSubImage3D(skin, 0, 0, 0, 0, 1, 1, 3, GL_RGBA, GL_UNSIGNED_BYTE, textures.data());
        glTextureParameteri(skin, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTextureParameteri(skin, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        ctx.skinned_albedo_layer = 1;
    }
    ~SkinScene() {
        glDeleteTextures(1, &skin);
    }
    static std::vector<float> pose(bool animated) {
        std::vector<float> bones(32);
        for (unsigned i = 0; i < 32; i += 16)
            bones[i] = bones[i + 5] = bones[i + 10] = bones[i + 15] = 1.f;
        if (animated) {
            bones[13] = .5f;
            bones[28] = .75f;
            bones[30] = .5f;
        }
        return bones;
    }

    Pixels frame(const std::string& label,
                 bool animated,
                 bool external,
                 bool ids,
                 int normal = 2,
                 int length = 32) {
        SCOPED_TRACE(label);
        const auto valid = length == 32;
        auto& bones = entities.get<Player>(visible).palette;
        bones = pose(animated);
        bones.resize(static_cast<std::size_t>(length));
        ctx.frozen_replay = external;
        ctx.skinned_textures =
            RenderProbe::Array(*ctx.registry, "skinned_textures", normal == -2 ? 0u : skin);
        ctx.skinned_normal_layer = normal;
        DiagnosticTargets targets;
        DiagnosticDrawTable table;
        std::optional<GBufferDiagnosticCapture> diagnostic;
        if (ids)
            diagnostic.emplace(targets, table);
        const auto buffer = pass.joint_palette_ssbo();
        // A poisoned tail exposes both partial writes and overlong uploads.
        std::array<float, 33> expected{};
        expected.fill(-19.f);
        glNamedBufferSubData(buffer, 0, sizeof(expected), expected.data());
        if (valid)
            std::ranges::copy(bones, expected.begin());
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glEnable(GL_CULL_FACE);
        SkinProbe probe(buffer, RenderProbe::Name(ctx, ctx.skinned_textures) ? skin : layers);
        const auto stats = external ? pass.execute_external(ctx, entities, input)
                                    : pass.execute(ctx, entities, input, {.cull_enabled = GL_TRUE});
        EXPECT_EQ(stats.refusal, FarWorldRefusal::None);
        EXPECT_EQ(stats.skinned_draws, valid ? 1u : 0u);
        EXPECT_EQ(stats.skinned_indices, valid ? 6u : 0u);
        EXPECT_EQ(SkinProbe::draws, stats.skinned_draws);
        draws += SkinProbe::draws;
        EXPECT_EQ(state(GL_SHADER_STORAGE_BUFFER_BINDING), 0);
        EXPECT_EQ(state(GL_DRAW_FRAMEBUFFER_BINDING), 0);
        EXPECT_EQ(state(GL_VERTEX_ARRAY_BINDING), 0);
        EXPECT_TRUE(glIsEnabled(GL_CULL_FACE));
        EXPECT_EQ(Rhi::debug_group_depth(), 0);
        GLint indexed = -1;
        glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, 0, &indexed);
        EXPECT_EQ(static_cast<GLuint>(indexed), valid ? buffer : 0u);
        std::array<float, 33> actual{};
        glGetNamedBufferSubData(buffer, 0, sizeof(actual), actual.data());
        EXPECT_EQ(actual, expected);
        capture.plane(
            label + "_palette", 33, 1, "R32F", sizeof(actual), std::as_bytes(std::span(actual)));
        if (diagnostic.has_value()) {
            EXPECT_TRUE(diagnostic->complete());
            EXPECT_TRUE(diagnostic->snapshot_ready());
            EXPECT_EQ(table.resolve(1) != nullptr, valid);
            EXPECT_EQ(table.resolve(2), nullptr);
            if (valid) {
                EXPECT_NE(table.json().find(key), std::string::npos);
                EXPECT_NE(table.json().find(ctx.far_world_ladder ? "skinned_mesh_ladder"
                                                                 : "skinned_mesh"),
                          std::string::npos);
            }
        }
        auto pixels = record(label, ids ? targets.texture() : 0);
        const auto centre = width * (height / 2) + width / 2;
        if (valid) {
            EXPECT_GT(pixels.depth[centre], 0);
            EXPECT_EQ(pixels.normal[centre][3], 17);
            EXPECT_NE(pixels.motion[centre], Pair{});
            if (RenderProbe::Name(ctx, ctx.skinned_textures)) {
                EXPECT_EQ(pixels.albedo[centre][0], 44);
                EXPECT_EQ(pixels.albedo[centre][1], 172);
                EXPECT_EQ(pixels.albedo[centre][2], 224);
            }
        } else {
            EXPECT_TRUE(std::ranges::all_of(pixels.depth, [](float z) { return z == 0; }));
        }
        if (ids) {
            const auto* identity = table.resolve(1);
            for (std::size_t i = 0; i < pixels.ids.size(); ++i)
                EXPECT_EQ(pixels.ids[i], pixels.depth[i] > 0 && identity ? *identity : Id{});
        }
        return pixels;
    }
};

TEST(RhiMigration, SkinPaletteAndBounds) {
    luminumbra_shieldrt::HiddenGlContext context("gbuffer-skinned");
    ASSERT_TRUE(context.ready()) << context.error();
    TestSupport::MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                                          luminumbra_shieldrt::GlString(GL_VERSION));
    SkinScene scene(capture);
    const auto mesh = scene.pass.cached_mesh(scene.key, true);
    if (!mesh.has_value())
        FAIL() << "Missing skinned mesh";
    ASSERT_EQ(mesh->joint_count, 2u);
    ASSERT_NE(scene.pass.joint_palette_ssbo(), 0u);
    for (unsigned scale : {2u, 1u}) {
        scene.resize(scale);
        for (const auto mode : {FarWorldMode::Legacy, FarWorldMode::Ladder}) {
            scene.select(mode);
            const std::string prefix =
                std::string(scene.ctx.far_world_ladder ? "ladder_" : "legacy_") +
                (scale == 1 ? "full_" : "half_");
            const auto rest = scene.frame(prefix + "rest", false, false, false);
            const auto active = scene.frame(prefix + "posed", true, false, false);
            const auto replay = scene.frame(prefix + "external", true, true, false);
            const auto attributed = scene.frame(prefix + "ids", true, false, true);
            const auto flat = scene.frame(prefix + "flat", true, true, true, -1);
            const auto fallback = scene.frame(prefix + "fallback", true, false, true, -2);
            scene.frame(prefix + "short", true, false, true, 2, 31);
            scene.frame(prefix + "long", true, true, true, 2, 33);
            EXPECT_NE(active.depth, rest.depth);
            EXPECT_EQ(active.depth, replay.depth);
            EXPECT_EQ(active.depth, attributed.depth);
            EXPECT_EQ(active.albedo, attributed.albedo);
            EXPECT_NE(active.normal, flat.normal);
            EXPECT_NE(active.albedo, fallback.albedo);
        }
    }
    EXPECT_EQ(scene.draws, 24u);
    const GLuint buffer = scene.pass.joint_palette_ssbo();
    scene.pass.destroy_skinned_mesh();
    EXPECT_EQ(scene.pass.joint_palette_ssbo(), 0u);
    EXPECT_FALSE(glIsBuffer(buffer));
    capture.finish(scene.draws, 0, "slot0/exact/rotated/greater/ids/vao0/fbo0", glGetError());
}

TEST(GBufferDraw, SkinLodSwitchesGeometryAndUploadsOnlyRetainedMatrices) {
    luminumbra_shieldrt::HiddenGlContext context("skin-lod");
    ASSERT_TRUE(context.ready()) << context.error();
    TestSupport::MigrationCapture output(luminumbra_shieldrt::GlString(GL_RENDERER),
                                         luminumbra_shieldrt::GlString(GL_VERSION));
    SkinScene scene(output, true);
    scene.resize(1);
    scene.select(FarWorldMode::Legacy);
    scene.camera.Position = glm::vec3(0.0f);
    scene.ctx.skinned_textures =
        RenderProbe::Array(*scene.ctx.registry, "skinned_textures", scene.skin);
    const auto bones = SkinScene::pose(true);
    scene.entities.get<Player>(scene.visible).palette = bones;
    const auto buffer = scene.pass.joint_palette_ssbo();
    ASSERT_NE(buffer, 0u);
    for (const float depth : {3.f, 14.f, 30.f, 120.f, 3.f}) {
        SCOPED_TRACE(depth);
        scene.entities.get<Components::TransformComponent>(scene.visible).position.z = -depth;
        std::array<float, 33> expected{};
        expected.fill(-19.f);
        glNamedBufferSubData(buffer, 0, sizeof(expected), expected.data());
        const auto stats =
            scene.pass.execute(scene.ctx, scene.entities, scene.input, {.cull_enabled = GL_TRUE});
        EXPECT_EQ(stats.refusal, FarWorldRefusal::None);
        EXPECT_EQ(stats.skinned_draws, 1u);
        EXPECT_EQ(stats.skinned_indices, depth < 10 ? 6u : 3u);
        std::copy_n(bones.begin(), depth < 10 ? 32 : 16, expected.begin());
        std::array<float, 33> actual{};
        glGetNamedBufferSubData(buffer, 0, sizeof(actual), actual.data());
        EXPECT_EQ(actual, expected);
        EXPECT_EQ(scene.entities.get<Player>(scene.visible).palette, bones);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
}

TEST(CreatureTextures, EachModelSamplesItsOwnPair) {
    luminumbra_shieldrt::HiddenGlContext context("creature-textures");
    ASSERT_TRUE(context.ready()) << context.error();
    TestSupport::MigrationCapture output(luminumbra_shieldrt::GlString(GL_RENDERER),
                                         luminumbra_shieldrt::GlString(GL_VERSION));
    SkinScene scene(output);
    // frame() expects this colour. Only the second pair has it now.
    constexpr DeferredScene::Color expected{88, 172, 224, 255};
    glTextureSubImage3D(
        scene.skin, 0, 0, 0, 2, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, expected.data());
    scene.ctx.skinned_albedo_layer = 0;
    scene.resize(1);
    scene.select(FarWorldMode::Legacy);
    scene.entities.get<Components::SkinnedMeshComponent>(scene.visible).textureSet = 1;
    scene.frame("second_pair", false, false, false, -1);
}

TEST(CreatureShadow, NearAnimalsCastMoveLeaveAndKeepTheBudget) {
    luminumbra_shieldrt::HiddenGlContext context("creature-shadow");
    ASSERT_TRUE(context.ready()) << context.error();
    TestSupport::MigrationCapture output(luminumbra_shieldrt::GlString(GL_RENDERER),
                                         luminumbra_shieldrt::GlString(GL_VERSION));
    SkinScene scene(output);
    scene.pass.init_skinned_mesh(scene.input.root_path, true);
    const auto skinned = scene.entities.view<Components::SkinnedMeshComponent>();
    for (const auto actor : std::vector<entt::entity>(skinned.begin(), skinned.end())) {
        if (actor != scene.visible)
            scene.entities.destroy(actor);
    }
    scene.camera.Position = glm::vec3(0.0f);
    auto& place = scene.entities.get<Components::TransformComponent>(scene.visible).position;
    place = {0, -4, -6}; // the mesh sits four units along its local x: world (0, 0, -6)

    constexpr std::size_t size = 16;
    RenderResourceRegistry resources;
    ShadowPass shadow;
    shadow.shadow_map().resolution = size;
    shadow.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(shadow.init_shadow_map(resources));
    ShadowPassInput input;
    input.terrain_revision = 1;
    input.light_space_matrices.assign(ShadowMap::CASCADE_COUNT,
                                      glm::ortho(-4.f, 4.f, -4.f, 4.f, 0.f, 10.f));
    input.creature_casters = &scene.pass;
    int layers = 0;
    input.submit_terrain = [&](const glm::vec4*) {
        ++layers;
        return TerrainSubmitStats{};
    };
    glDisable(GL_CULL_FACE); // the fixture's quad faces the light
    std::vector<float> depth(size * size * ShadowMap::CASCADE_COUNT);
    const auto at = [&](std::size_t cascade, std::size_t x) {
        return depth[(cascade * size + size / 2) * size + x];
    };
    const auto run = [&](std::size_t casters, int rendered, bool enabled = true) {
        layers = 0;
        ++input.frame_index;
        scene.pass.prepare_creature_casters(scene.ctx, scene.entities, enabled);
        EXPECT_EQ(scene.pass.creature_caster_count(), casters);
        shadow.execute_external({}, input);
        EXPECT_EQ(layers, rendered);
        glGetTextureImage(RenderProbe::Name(shadow.shadow_map(), shadow.shadow_map().targets.depth),
                          0,
                          GL_DEPTH_COMPONENT,
                          GL_FLOAT,
                          static_cast<GLsizei>(depth.size() * sizeof(float)),
                          depth.data());
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        for (std::size_t cascade = kTreeCasterCascades; cascade < ShadowMap::CASCADE_COUNT;
             ++cascade) {
            EXPECT_FLOAT_EQ(at(cascade, 8), 1.f) << "animals stay out of far cascade " << cascade;
        }
    };
    const auto expect_shadow = [&](std::size_t x, bool cast) {
        for (std::size_t cascade = 0; cascade < kTreeCasterCascades; ++cascade)
            EXPECT_NEAR(at(cascade, x), cast ? .6f : 1.f, 1e-4f) << cascade << ',' << x;
    };

    run(1, 4);
    expect_shadow(8, true);
    run(1, 2); // the far layers are reused while the animal is animated
    expect_shadow(8, true);
    place.x = 2;
    run(1, 2);
    expect_shadow(8, false);
    expect_shadow(12, true);
    place.z = -100;
    run(0, 2); // one clean render without the animal, then every layer is reused
    expect_shadow(12, false);
    run(0, 0);

    place = {0, -4, -6};
    run(0, 0, false); // the preset gate
    scene.ctx.frozen_replay = true;
    run(0, 0);
    scene.ctx.frozen_replay = false;
    run(1, 2);
    expect_shadow(8, true);

    // The nearest animals own the budget. These stand behind the light's near plane.
    std::vector<entt::entity> nearer;
    for (std::size_t i = 0; i < GBufferPass::kCreatureCasterBudget; ++i) {
        const auto actor = nearer.emplace_back(scene.entities.create());
        scene.entities.emplace<Components::TransformComponent>(actor).position = {0, 0, 3};
        scene.entities.emplace<Components::SkinnedMeshComponent>(actor).meshPath = scene.key;
        scene.entities.emplace<Player>(actor).palette = SkinScene::pose(false);
    }
    run(GBufferPass::kCreatureCasterBudget, 2);
    expect_shadow(8, false);
    scene.entities.destroy(nearer.back());
    run(GBufferPass::kCreatureCasterBudget, 2);
    expect_shadow(8, true);

    // The player's own body stands where its frame says, keeps its place among the nearest
    // animals, and casts the part that the first person view hides.
    const auto whole = depth;
    const auto& actor = scene.entities.get<Components::SkinnedMeshComponent>(scene.visible);
    auto body = std::make_shared<BodyViewFrame>();
    body->palette = scene.entities.get<Player>(scene.visible).palette;
    const auto& stand = scene.entities.get<Components::TransformComponent>(scene.visible);
    body->model =
        glm::translate(glm::mat4(1.0f), place) * glm::mat4_cast(stand.rotation) * actor.drawOffset;
    body->model = glm::scale(body->model, stand.scale);
    body->interior = {0, 3};
    const auto joints = static_cast<std::uint32_t>(body->palette.size() / 16);
    ASSERT_EQ(PlanBodyDraw(*body, BodyPass::Local, joints, 6).ranges[0].count, 0u);
    place.z = -100;
    const auto extra = scene.entities.create();
    scene.entities.emplace<Components::TransformComponent>(extra).position = {0, 0, 3};
    scene.entities.emplace<Components::SkinnedMeshComponent>(extra).meshPath = scene.key;
    scene.entities.emplace<Player>(extra).palette = SkinScene::pose(false);
    run(GBufferPass::kCreatureCasterBudget, 2);
    expect_shadow(8, false);
    scene.pass.select_body_view(scene.visible, body, BodyPass::Local);
    EXPECT_EQ(scene.pass.creature_caster_count(), 0u) << "the list may point into the old frame";
    run(GBufferPass::kCreatureCasterBudget, 2);
    expect_shadow(8, true);
    EXPECT_EQ(depth, whole);
    scene.pass.select_body_view(entt::null, nullptr, BodyPass::Local);
    shadow.destroy_shadow_map(resources);
}

TEST(LodCrossfade, SkinnedLodsCountBothLevelsUntilOptOut) {
    luminumbra_shieldrt::HiddenGlContext context("skin-fade");
    ASSERT_TRUE(context.ready()) << context.error();
    TestSupport::MigrationCapture output(luminumbra_shieldrt::GlString(GL_RENDERER),
                                         luminumbra_shieldrt::GlString(GL_VERSION));
    SkinScene scene(output, true);
    scene.resize(1);
    scene.select(FarWorldMode::Legacy);
    scene.camera.Position = glm::vec3(0.0f);
    scene.ctx.skinned_textures =
        RenderProbe::Array(*scene.ctx.registry, "skinned_textures", scene.skin);
    scene.ctx.temporal_resolve = true;
    scene.ctx.lod_crossfade_all = true;
    const auto render = [&](float depth, unsigned draws, unsigned indices) {
        scene.entities.get<Components::TransformComponent>(scene.visible).position.z = -depth;
        const auto stats = scene.pass.execute_external(scene.ctx, scene.entities, scene.input);
        EXPECT_EQ(stats.refusal, FarWorldRefusal::None);
        EXPECT_EQ(stats.skinned_draws, draws);
        EXPECT_EQ(stats.skinned_indices, indices);
    };
    render(3, 1, 6);
    render(14, 2, 9);
    scene.ctx.lod_crossfade_all = false;
    render(14, 1, 3);
    render(3, 1, 6);
}

TEST(GBufferDraw, RefusesInvalidSkinsBeforeWritingOrJoining) {
    luminumbra_shieldrt::HiddenGlContext context("skinned-validation");
    ASSERT_TRUE(context.ready()) << context.error();
    TestSupport::MigrationCapture output(luminumbra_shieldrt::GlString(GL_RENDERER),
                                         luminumbra_shieldrt::GlString(GL_VERSION));
    SkinScene scene(output);
    scene.resize(1);
    const auto mesh = scene.pass.cached_mesh(scene.key, true);
    if (!mesh.has_value())
        FAIL() << "Missing skinned mesh";
    const Rhi::GBufferBegin stage{scene.resources,
                                  scene.pass.gbuffer().target,
                                  {64, 32},
                                  false,
                                  scene.ctx.gbuffer_samples(scene.resources)};
    const Rhi::GBufferProgram program{
        stage, scene.pass.skinned_mesh_shader()->handle(), false, Rhi::GBufferProducer::Skinned};
    auto& encoder = Rhi::current_device().graphics();
    ASSERT_TRUE(encoder.begin_gbuffer(stage));
    ASSERT_TRUE(encoder.bind_gbuffer(program));
    Rhi::JointPalette storage;
    storage.create();
    const auto expired = storage.handle();
    storage.reset();
    storage.create();
    ASSERT_NE(expired, storage.handle());
    const auto bones = SkinScene::pose(true);
    const glm::mat4 model(1);
    unsigned joins = 0;
    const auto join = [&](Rhi::ProgramHandle) {
        ++joins;
    };
    const Rhi::SkinnedDraw valid{program,
                                 mesh->geometry,
                                 storage.handle(),
                                 6,
                                 2,
                                 bones,
                                 model,
                                 17,
                                 glm::vec3(1),
                                 false,
                                 Rhi::ParameterWriter(join)};
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, 0);
    const auto refused = [&](auto draw) {
        EXPECT_FALSE(encoder.draw_skinned(draw));
        EXPECT_EQ(joins, 0u);
        EXPECT_EQ(DeferredScene::state(GL_VERTEX_ARRAY_BINDING), 0);
        EXPECT_EQ(DeferredScene::state(GL_SHADER_STORAGE_BUFFER_BINDING), 0);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    auto stale = valid;
    stale.palette = expired;
    refused(stale);
    auto truncated = valid;
    truncated.matrices = truncated.matrices.first(31);
    refused(truncated);
    auto oversized = valid;
    ++oversized.indices;
    refused(oversized);
    auto missing = valid;
    missing.geometry = {};
    refused(missing);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    refused(valid);
    glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(scene.pass.gbuffer()));
    // Restore a valid actor after rejection and verify the preallocated capacity.
    ASSERT_TRUE(encoder.draw_skinned(valid));
    EXPECT_EQ(joins, 1u);
    GLint bytes = 0;
    glGetNamedBufferParameteriv(storage.inventory_name(), GL_BUFFER_SIZE, &bytes);
    EXPECT_EQ(bytes, 256 * 64);
    Rhi::finish_skinned();
    Rhi::finish_gbuffer();
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}
// Records every element draw without submitting it: the ranged skinned paths
// differ from the whole-mesh path only in the count and byte offset.
struct RangeProbe {
    static inline PFNGLDRAWELEMENTSPROC draw;
    static inline std::vector<std::pair<GLsizei, std::uintptr_t>> submitted;
    static void APIENTRY submit(GLenum mode, GLsizei count, GLenum type, const void* offset) {
        EXPECT_EQ(mode, GL_TRIANGLES);
        EXPECT_EQ(type, GL_UNSIGNED_INT);
        submitted.emplace_back(count, reinterpret_cast<std::uintptr_t>(offset));
        draw(mode, count, type, offset);
    }
    RangeProbe() {
        submitted.clear();
        draw = std::exchange(glad_glDrawElements, submit);
    }
    ~RangeProbe() {
        glad_glDrawElements = draw;
    }
};
using Submitted = std::vector<std::pair<GLsizei, std::uintptr_t>>;

TEST(GBufferDraw, SubmitsSkinnedRangesAtTheirByteOffsets) {
    luminumbra_shieldrt::HiddenGlContext context("skinned-ranges");
    ASSERT_TRUE(context.ready()) << context.error();
    TestSupport::MigrationCapture output(luminumbra_shieldrt::GlString(GL_RENDERER),
                                         luminumbra_shieldrt::GlString(GL_VERSION));
    SkinScene scene(output);
    scene.resize(1);
    const auto mesh = scene.pass.cached_mesh(scene.key, true);
    if (!mesh.has_value())
        FAIL() << "Missing skinned mesh";
    const Rhi::GBufferBegin stage{scene.resources,
                                  scene.pass.gbuffer().target,
                                  {64, 32},
                                  false,
                                  scene.ctx.gbuffer_samples(scene.resources)};
    const Rhi::GBufferProgram program{
        stage, scene.pass.skinned_mesh_shader()->handle(), false, Rhi::GBufferProducer::Skinned};
    auto& encoder = Rhi::current_device().graphics();
    ASSERT_TRUE(encoder.begin_gbuffer(stage));
    ASSERT_TRUE(encoder.bind_gbuffer(program));
    Rhi::JointPalette storage;
    storage.create();
    const auto bones = SkinScene::pose(true);
    const glm::mat4 model(1);
    unsigned joins = 0;
    const auto join = [&](Rhi::ProgramHandle) {
        ++joins;
    };
    const auto draw = [&](std::span<const Rhi::IndexRange> ranges) {
        return Rhi::SkinnedDraw{program,
                                mesh->geometry,
                                storage.handle(),
                                6,
                                2,
                                bones,
                                model,
                                17,
                                glm::vec3(1),
                                false,
                                Rhi::ParameterWriter(join),
                                ranges};
    };
    const auto submitted = [&](std::span<const Rhi::IndexRange> ranges) {
        RangeProbe probe;
        EXPECT_TRUE(encoder.draw_skinned(draw(ranges)));
        return RangeProbe::submitted;
    };
    constexpr std::size_t kWord = sizeof(std::uint32_t);
    // Empty means the whole mesh. Empty runs are skipped and never submitted.
    EXPECT_EQ(submitted({}), (Submitted{{6, 0}}));
    const std::array split{Rhi::IndexRange{0, 3}, Rhi::IndexRange{3, 3}};
    EXPECT_EQ(submitted(split), (Submitted{{3, 0}, {3, 3 * kWord}}));
    const std::array gap{Rhi::IndexRange{1, 2}, Rhi::IndexRange{4, 0}, Rhi::IndexRange{4, 2}};
    EXPECT_EQ(submitted(gap), (Submitted{{2, 1 * kWord}, {2, 4 * kWord}}));
    const std::array none{Rhi::IndexRange{2, 0}};
    EXPECT_TRUE(submitted(none).empty());
    // The identity join happens once per draw, not once per range.
    EXPECT_EQ(joins, 4u);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);

    // A run past the element buffer refuses before any palette write or submission.
    joins = 0;
    const std::array past_end{Rhi::IndexRange{0, 3}, Rhi::IndexRange{4, 3}};
    const std::array overflow{Rhi::IndexRange{0xffff'fffeu, 4}};
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, 0);
    for (const auto ranges :
         {std::span<const Rhi::IndexRange>(past_end), std::span<const Rhi::IndexRange>(overflow)}) {
        RangeProbe probe;
        EXPECT_FALSE(encoder.draw_skinned(draw(ranges)));
        EXPECT_TRUE(RangeProbe::submitted.empty());
        EXPECT_EQ(joins, 0u);
        EXPECT_EQ(DeferredScene::state(GL_VERTEX_ARRAY_BINDING), 0);
        EXPECT_EQ(DeferredScene::state(GL_SHADER_STORAGE_BUFFER_BINDING), 0);
    }
    Rhi::finish_skinned();
    Rhi::finish_gbuffer();
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(GBufferDraw, SkinnedCasterSubmitsRangesAndNeverGrowsThePalette) {
    luminumbra_shieldrt::HiddenGlContext context("skinned-caster");
    ASSERT_TRUE(context.ready()) << context.error();
    TestSupport::MigrationCapture output(luminumbra_shieldrt::GlString(GL_RENDERER),
                                         luminumbra_shieldrt::GlString(GL_VERSION));
    SkinScene scene(output);
    const auto mesh = scene.pass.cached_mesh(scene.key, true);
    if (!mesh.has_value())
        FAIL() << "Missing skinned mesh";
    const auto root = scene.input.root_path;
    Shader caster((root / "res/shaders/shadow_map.vert").string().c_str(),
                  (root / "res/shaders/shadow_map.frag").string().c_str(),
                  std::vector<std::string>{},
                  std::vector<std::string>{"LUMIN_SHADOW_CASTER 1", "LUMIN_BODY_CASTER 1"});
    ASSERT_TRUE(caster.IsValid());
    Rhi::JointPalette storage;
    storage.create();
    ASSERT_EQ(storage.capacity_bytes(), 256u * 64u);
    EXPECT_EQ(Rhi::JointPalette().capacity_bytes(), 0u);
    auto& encoder = Rhi::current_device().graphics();
    const auto bones = SkinScene::pose(true);
    const glm::mat4 light = glm::translate(glm::mat4(1), glm::vec3(1, 2, 3));
    const glm::mat4 model = glm::scale(glm::mat4(1), glm::vec3(2));
    const std::array split{Rhi::IndexRange{0, 3}, Rhi::IndexRange{3, 3}};
    const auto draw =
        [&](std::span<const float> matrices, u32 joints, std::span<const Rhi::IndexRange> ranges) {
            return Rhi::SkinnedCasterDraw{caster.handle(),
                                          mesh->geometry,
                                          storage.handle(),
                                          6,
                                          joints,
                                          matrices,
                                          light,
                                          model,
                                          ranges};
        };
    const GLuint name = [&] {
        GLint program = 0;
        caster.use();
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        return static_cast<GLuint>(program);
    }();
    // Poison the uniforms so the adapter must write them.
    caster.setInt("u_alphaTest", 1);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, 0);
    {
        RangeProbe probe;
        ASSERT_TRUE(encoder.draw_skinned_caster(draw(bones, 2, split)));
        EXPECT_EQ(RangeProbe::submitted, (Submitted{{3, 0}, {3, 12}}));
    }
    GLint alpha = -1;
    glGetUniformiv(name, glGetUniformLocation(name, "u_alphaTest"), &alpha);
    EXPECT_EQ(alpha, 0);
    std::array<float, 16> matrix{};
    glGetUniformfv(name, glGetUniformLocation(name, "u_lightSpaceMatrix"), matrix.data());
    EXPECT_EQ(matrix[12], 1.f);
    EXPECT_EQ(matrix[14], 3.f);
    glGetUniformfv(name, glGetUniformLocation(name, "u_model"), matrix.data());
    EXPECT_EQ(matrix[0], 2.f);
    std::array<float, 32> stored{};
    glGetNamedBufferSubData(storage.inventory_name(), 0, sizeof(stored), stored.data());
    EXPECT_TRUE(std::ranges::equal(stored, bones));
    EXPECT_EQ(DeferredScene::state(GL_VERTEX_ARRAY_BINDING), 0);
    EXPECT_EQ(DeferredScene::state(GL_SHADER_STORAGE_BUFFER_BINDING), 0);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);

    // An empty list draws the whole mesh.
    {
        RangeProbe probe;
        ASSERT_TRUE(encoder.draw_skinned_caster(draw(bones, 2, {})));
        EXPECT_EQ(RangeProbe::submitted, (Submitted{{6, 0}}));
    }

    // Refusals leave storage, bindings and the submission count untouched.
    const std::vector<float> oversized(257u * 16u, 3.f);
    const std::array past_end{Rhi::IndexRange{4, 3}};
    const auto refused = [&](const Rhi::SkinnedCasterDraw& command) {
        RangeProbe probe;
        EXPECT_FALSE(encoder.draw_skinned_caster(command));
        EXPECT_TRUE(RangeProbe::submitted.empty());
        EXPECT_EQ(storage.capacity_bytes(), 256u * 64u);
        EXPECT_EQ(DeferredScene::state(GL_VERTEX_ARRAY_BINDING), 0);
        EXPECT_EQ(DeferredScene::state(GL_SHADER_STORAGE_BUFFER_BINDING), 0);
        std::array<float, 32> after{};
        glGetNamedBufferSubData(storage.inventory_name(), 0, sizeof(after), after.data());
        EXPECT_TRUE(std::ranges::equal(after, bones));
    };
    refused(draw(oversized, 257, split));
    refused(draw(std::span(bones).first(31), 2, split));
    refused(draw(bones, 2, past_end));
    auto missing = draw(bones, 2, split);
    missing.geometry = {};
    refused(missing);
    auto stale = draw(bones, 2, split);
    stale.palette = {};
    refused(stale);
    glUseProgram(0);
    refused(draw(bones, 2, split));
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}
} // namespace
