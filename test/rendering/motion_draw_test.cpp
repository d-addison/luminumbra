#include "../support/UniqueTempPath.h"
#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "rendering/Mesh.h"
#include "rendering/PerfLeverProbe.h"
#include "rendering/passes/ShadowPass.h"
#include "rhi_7a_fixture.h"
#include "rhi_7g_fixture.h"
#include "synthetic_mesh_fixture.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <glm/packing.hpp>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using Transform = Components::TransformComponent;
using Player = luminumbra::animation::AnimationPlayerComponent;

struct MotionScene : TestSupport::DeferredScene {
    explicit MotionScene(TestSupport::MigrationCapture& output, unsigned scale)
        : DeferredScene(output) {
        resize(scale);
        camera.Position = {0, 0, 0};
        camera.Up = {0, 1, 0};
        select(FarWorldMode::Legacy);
        ctx.prev_view_proj = camera.GetProjectionMatrix(64, 32) * camera.GetViewMatrix();
    }

    Pixels draw(const std::string& label, glm::vec2 jitter, bool frozen = false) {
        ctx.taau_jitter_ndc = jitter;
        ctx.frozen_replay = frozen;
        const auto stats = pass.execute(ctx, entities, input, {});
        EXPECT_EQ(stats.refusal, FarWorldRefusal::None);
        return record(label);
    }

    void check(const Pixels& pixels, unsigned x, glm::vec2 expected) const {
        const auto index = width * (height / 2) + x;
        ASSERT_GT(pixels.depth[index], 0.f);
        ASSERT_LE(pixels.depth[index], 1.f);
        const auto halves = pixels.motion[index];
        const auto actual = glm::unpackHalf2x16(u32{halves[0]} | (u32{halves[1]} << 16));
        if (expected == glm::vec2(0)) {
            EXPECT_EQ(actual, expected);
        } else {
            EXPECT_NEAR(actual.x, expected.x, 1.f / 16.f);
            EXPECT_NEAR(actual.y, expected.y, 1.f / 16.f);
        }
    }
};

TEST(MotionHistoryGl, RigidUsesLastRenderedModelAtHalfScaleAndRejectsReusedEntity) {
    luminumbra_shieldrt::HiddenGlContext context("rigid-motion");
    ASSERT_TRUE(context.ready()) << context.error();
    TestSupport::MigrationCapture output(luminumbra_shieldrt::GlString(GL_RENDERER),
                                         luminumbra_shieldrt::GlString(GL_VERSION));
    MotionScene scene(output, 2);
    const std::string key = "procgen://motion_quad";
    scene.pass.register_cached_mesh(key,
                                    MeshLoader::CreateFromArrays({{{-2, -2, 0}, {0, 0, 1}, {0, 0}},
                                                                  {{2, -2, 0}, {0, 0, 1}, {1, 0}},
                                                                  {{2, 2, 0}, {0, 0, 1}, {1, 1}},
                                                                  {{-2, 2, 0}, {0, 0, 1}, {0, 1}}},
                                                                 {0, 1, 2, 0, 2, 3}));
    const auto spawn = [&] {
        const auto entity = scene.entities.create();
        scene.entities.emplace<Transform>(entity).position = {0, 0, -4};
        scene.entities.emplace<Components::StaticMeshComponent>(entity).meshPath = key;
        return entity;
    };
    const auto actor = spawn();
    scene.check(scene.draw("initial", {.012f, -.02f}), 16, glm::vec2(0));
    scene.check(scene.draw("stationary", {-.025f, .03f}), 16, glm::vec2(0));
    // A simulation update that never reaches the G-buffer cannot own the next vector.
    scene.entities.patch<Transform>(actor, [](auto& t) { t.position.x = -3.f; });
    ASSERT_EQ(scene.pass.prepare_static_props(scene.entities), 1u);
    scene.ctx.world_tick += 8;
    scene.entities.patch<Transform>(actor, [](auto& t) { t.position = {.75f, .375f, -4}; });
    // 90 degree vertical FOV, eight render pixels per half-height, four units away.
    scene.check(scene.draw("translated", {.02f, -.01f}), 16, {-1.5f, .75f});
    scene.check(scene.draw("translated_replay", {.02f, -.01f}, true), 16, {-1.5f, .75f});
    scene.check(scene.draw("duplicate", {-.01f, .02f}), 16, glm::vec2(0));
    scene.entities.destroy(actor);
    const auto replacement = spawn();
    ASSERT_EQ(entt::to_entity(actor), entt::to_entity(replacement));
    ASSERT_NE(actor, replacement);
    scene.check(scene.draw("reused", glm::vec2(0)), 16, glm::vec2(0));
    // A pool gives the same entity to another prop between two draws. The new
    // prop never moved, so it must not get the vector between the two places.
    scene.entities.remove<Components::StaticMeshComponent, Transform>(replacement);
    scene.entities.emplace<Transform>(replacement).position = {.75f, .375f, -4};
    scene.entities.emplace<Components::StaticMeshComponent>(replacement).meshPath = key;
    scene.check(scene.draw("pooled", glm::vec2(0)), 16, glm::vec2(0));
    scene.camera.Position.x = .5f;
    scene.check(scene.draw("camera", {-.02f, .01f}), 16, {1.f, 0});
}

std::vector<float> TwoTranslations(float root, float wing) {
    std::vector<float> palette(32);
    for (std::size_t i = 0; i < 16; i += 5)
        palette[i] = palette[i + 16] = 1.f;
    palette[12] = root;
    palette[28] = wing;
    return palette;
}

TEST(MotionHistoryGl, SkinnedPreviousBonesSurviveReorderedDrawsAndFrozenReplay) {
    luminumbra_shieldrt::HiddenGlContext context("skinned-motion");
    ASSERT_TRUE(context.ready()) << context.error();
    TestSupport::MigrationCapture output(luminumbra_shieldrt::GlString(GL_RENDERER),
                                         luminumbra_shieldrt::GlString(GL_VERSION));
    TestSupport::ScopedTempFile asset{"motion-skin-", ".lmesh"};
    luminumbra::test::WriteTwoBoneMesh(asset.Path());
    MotionScene scene(output, 1);
    scene.pass.init_skinned_mesh(scene.input.root_path);
    ASSERT_TRUE(scene.resources.reserve_palette_history(2));
    const auto baseline = scene.resources.history_storage();
    const auto left = scene.entities.create();
    const auto right = scene.entities.create();
    const auto attach = [&](entt::entity actor, float y, std::vector<float> palette) {
        scene.entities.emplace<Transform>(actor).position = {actor == left ? -6.f : -2.f, y, -4};
        auto& mesh = scene.entities.emplace<Components::SkinnedMeshComponent>(actor);
        mesh.meshPath = asset.Path().filename().string();
        scene.entities.emplace<Player>(actor).palette = std::move(palette);
    };
    attach(left, .25f, TwoTranslations(0, .5f));
    attach(right, 0, TwoTranslations(-.5f, -.5f));
    scene.pass.prepare_meshes(
        scene.entities, asset.Path().parent_path(), UploadPresentation::Settled);
    const auto first = scene.draw("posed", {.01f, -.02f});
    scene.check(first, 24, glm::vec2(0));
    scene.check(first, 40, glm::vec2(0));

    ASSERT_EQ(scene.resources.palette_slots().size(), 2u);
    const auto firstEntity = scene.resources.palette_slots().front().entity;
    // Reverse all component pools without changing either versioned entity.
    // The first current upload now occupies the other actor's old slot.
    for (const auto actor : {left, right})
        scene.entities.remove<Transform, Components::SkinnedMeshComponent, Player>(actor);
    const auto rest = TwoTranslations(0, 0);
    attach(right, 0, rest);
    attach(left, 0, rest);
    const auto frame = scene.draw("rest", glm::vec2(0));
    ASSERT_EQ(scene.resources.palette_slots().size(), 2u);
    EXPECT_NE(scene.resources.palette_slots().front().entity, firstEntity);
    // The local quad spans x=3..5. Pixel centre 24.5 is 9/16 across the
    // left quad. Its wing weight interpolates from 32/255 to 191/255.
    const float wing = (32.f + 159.f * (9.f / 16.f)) / 255.f;
    scene.check(frame, 24, {2.f * wing, -1.f});
    scene.check(frame, 40, {-2.f, 0});
    const auto replay = scene.draw("replay", glm::vec2(0), true);
    EXPECT_EQ(frame.motion, replay.motion);
    const auto held = scene.draw("held", {-.015f, .013f});
    scene.check(held, 24, glm::vec2(0));
    scene.check(held, 40, glm::vec2(0));
    EXPECT_EQ(scene.entities.get<Player>(left).palette, rest);
    EXPECT_EQ(scene.entities.get<Player>(right).palette, rest);
    scene.entities.destroy(right);
    const auto replacement = scene.entities.create();
    ASSERT_EQ(entt::to_entity(right), entt::to_entity(replacement));
    ASSERT_NE(right, replacement);
    attach(replacement, 0, TwoTranslations(.5f, .5f));
    scene.check(scene.draw("replacement", {.01f, .02f}), 40, glm::vec2(0));

    // Keep the palette fixed. Only the body moves, then only the camera moves.
    scene.entities.patch<Transform>(left, [](auto& t) { t.position.x += .5f; });
    const auto translated = scene.draw("body_translation", {});
    scene.check(translated, 24, {-2, 0});
    scene.check(translated, 40, {0, 0});
    scene.camera.Position.x = .5f;
    const auto camera = scene.draw("camera_translation", {});
    scene.check(camera, 24, {2, 0});
    scene.check(camera, 40, {2, 0});
    EXPECT_EQ(scene.resources.history_storage(), baseline);
}

// Count the driver's calls, including the matrix uploads. Keep the observer on
// the hidden context and put both its user pointer and the GL loader back.
struct SubmissionCounts {
    unsigned indexed = 0, instanced = 0, instances = 0;
    unsigned uploads = 0, textures = 0, samplers = 0, arrays = 0, matrices3 = 0;
    GLsizeiptr bytes = 0;
};

struct ObserveSubmissions {
    SubmissionCounts& calls;
    GLFWwindow* window = glfwGetCurrentContext();
    void* saved = glfwGetWindowUserPointer(window);
    PFNGLDRAWELEMENTSPROC indexed = glDrawElements;
    PFNGLDRAWELEMENTSINSTANCEDPROC draw = glDrawElementsInstanced;
    PFNGLBUFFERSUBDATAPROC update = glBufferSubData;
    PFNGLBINDTEXTUREPROC texture = glBindTexture;
    PFNGLBINDSAMPLERPROC sampler = glBindSampler;
    PFNGLBINDVERTEXARRAYPROC bind_array = glBindVertexArray;
    PFNGLUNIFORMMATRIX3FVPROC matrix3 = glUniformMatrix3fv;

    static ObserveSubmissions& current() {
        return *static_cast<ObserveSubmissions*>(glfwGetWindowUserPointer(glfwGetCurrentContext()));
    }
    static void GLAPIENTRY Indexed(GLenum mode, GLsizei count, GLenum type, const void* offset) {
        auto& observer = current();
        ++observer.calls.indexed;
        observer.indexed(mode, count, type, offset);
    }
    static void GLAPIENTRY
    Draw(GLenum mode, GLsizei count, GLenum type, const void* offset, GLsizei instances) {
        auto& observer = current();
        ++observer.calls.instanced;
        observer.calls.instances += static_cast<unsigned>(instances);
        observer.draw(mode, count, type, offset, instances);
    }
    static void GLAPIENTRY Update(GLenum target,
                                  GLintptr offset,
                                  GLsizeiptr bytes,
                                  const void* data) {
        auto& observer = current();
        if (target == GL_ARRAY_BUFFER) {
            ++observer.calls.uploads;
            observer.calls.bytes += bytes;
        }
        observer.update(target, offset, bytes, data);
    }
    static void GLAPIENTRY Texture(GLenum target, GLuint name) {
        auto& observer = current();
        ++observer.calls.textures;
        observer.texture(target, name);
    }
    static void GLAPIENTRY Sampler(GLuint unit, GLuint name) {
        auto& observer = current();
        ++observer.calls.samplers;
        observer.sampler(unit, name);
    }
    static void GLAPIENTRY BindArray(GLuint name) {
        auto& observer = current();
        ++observer.calls.arrays;
        observer.bind_array(name);
    }
    static void GLAPIENTRY Matrix3(GLint location,
                                   GLsizei count,
                                   GLboolean transpose,
                                   const GLfloat* values) {
        auto& observer = current();
        ++observer.calls.matrices3;
        observer.matrix3(location, count, transpose, values);
    }
    explicit ObserveSubmissions(SubmissionCounts& result)
        : calls(result) {
        glfwSetWindowUserPointer(window, this);
        glDrawElements = Indexed;
        glDrawElementsInstanced = Draw;
        glBufferSubData = Update;
        glBindTexture = Texture;
        glBindSampler = Sampler;
        glBindVertexArray = BindArray;
        glUniformMatrix3fv = Matrix3;
    }
    ObserveSubmissions(const ObserveSubmissions&) = delete;
    ObserveSubmissions& operator=(const ObserveSubmissions&) = delete;
    ~ObserveSubmissions() {
        glDrawElements = indexed;
        glDrawElementsInstanced = draw;
        glBufferSubData = update;
        glBindTexture = texture;
        glBindSampler = sampler;
        glBindVertexArray = bind_array;
        glUniformMatrix3fv = matrix3;
        glfwSetWindowUserPointer(window, saved);
    }
};

struct SubmissionScene : MotionScene {
    TestSupport::ScopedTempFile asset{"submission-", ".lmesh"};
    RenderView view = TestSupport::Authored::view(32);
    StaticModelTexLookup::Table materials;
    ShadowPass shadow;
    ShadowPassInput light;
    entt::entity card = entt::null, actor = entt::null;

    explicit SubmissionScene(TestSupport::MigrationCapture& output)
        : MotionScene(output, 1) {}
    ~SubmissionScene() {
        shadow.destroy_shadow_map(resources);
    }
    entt::entity add_card(float x) {
        const auto entity = entities.create();
        entities.emplace<Transform>(entity).position = {x, -2, -4};
        entities.emplace<Components::StaticMeshComponent>(entity).meshPath = "held.lmesh";
        return entity;
    }
    void add_actor(float wing) {
        actor = entities.create();
        entities.emplace<Transform>(actor).position = {-4, -2, -4};
        entities.emplace<Components::SkinnedMeshComponent>(actor).meshPath =
            asset.Path().filename().string();
        entities.emplace<Player>(actor).palette = TwoTranslations(0, wing);
    }
    void prepare() {
        // The top half has mirrored red, a green cutout and three blue draws.
        // The last ties red in depth and must lose. The bottom has wind and skin.
        auto panels = std::make_shared<StaticDrawSnapshot>(*TestSupport::Authored::panels());
        auto& last = panels->draws.back();
        last.model[12] = 3;
        last.model[14] = 0;
        last.variation.dirt = .7f;
        auto tied = last;
        tied.key.primitive_index = 4;
        tied.model[12] = -2;
        panels->draws.push_back(tied);
        for (auto& panel : panels->draws) {
            panel.model[13] = 1;
        }
        input.authored_draws = panels;
        input.authored_view = &view;
        input.gpu_instances = false;
        std::ranges::fill(planes, glm::vec4(0, 0, 0, 1));
        ctx.taau_jitter_ndc = glm::vec2(0);
        pass.init_skinned_mesh(input.root_path, true);
        ASSERT_TRUE(resources.reserve_palette_history(1));
        shadow.shadow_map().resolution = 32;
        shadow.init_shader(input.root_path);
        ASSERT_TRUE(shadow.init_shadow_map(resources));
        glClearColor(0, 0, 0, 0);
        auto& material = materials["held.lmesh"];
        material.albedoLayer = 0;
        material.doubleSided = true;
        input.static_model_texture_array = ctx.terrain_textures;
        input.static_model_tex = StaticModelTexLookup{materials};
        light.static_model_texture_array = input.static_model_texture_array;
        light.static_model_tex = input.static_model_tex;
        light.held_items = &pass;
        light.creature_casters = &pass;
        light.force_full_refresh = true;
        light.submit_terrain = input.submit_terrain_chunks;
        light.light_space_matrices.assign(ShadowMap::CASCADE_COUNT,
                                          glm::orthoRH_NO(-8.f, 8.f, -4.f, 4.f, 0.f, 8.f));
        const auto root = asset.Path().parent_path();
        luminumbra::test::WriteHeldCard(root);
        luminumbra::test::WriteTwoBoneMesh(asset.Path());
        card = add_card(-6);
        for (float x : {-3.f, 3.f, 6.f}) {
            add_card(x);
        }
        add_actor(0);
        for (int attempt = 0; attempt < 8; ++attempt) {
            if (!pass.prepare_meshes(entities, root, UploadPresentation::Settled).pending) {
                break;
            }
        }
        ASSERT_TRUE(pass.cached_mesh("held.lmesh").has_value());
        ASSERT_TRUE(pass.cached_mesh(asset.Path().filename().string(), true).has_value());
    }

    struct Frame {
        Pixels pixels;
        std::vector<float> shadows;
        SubmissionCounts depth, geometry;
    };
    void render(bool reuse, const std::string& label, Frame& result) {
        const auto switches = PerfLeverSwitches::Parse(reuse ? "" : "draw_submission_reuse");
        ASSERT_TRUE(switches.Error().empty());
        const PerfLeverProbe::Queries ids{};
        PerfLeverProbe arm(switches, ids, [](std::uint32_t) {});
        const auto cards = card == entt::null ? 3u : 4u;
        ctx.prev_time = ctx.time_seconds;
        ctx.time_seconds += .5f;
        light.frame_index = ++ctx.frame_index;
        ASSERT_TRUE(pass.prepare_held_items(ctx, entities));
        pass.prepare_creature_casters(ctx, entities, true);
        ASSERT_EQ(pass.creature_caster_count(), 1u);
        ModelDetailFrame detail;
        light.cascade_detail = detail.shadow_cascades;
        glDisable(GL_CULL_FACE);
        {
            ObserveSubmissions observer(result.depth);
            const auto stats = shadow.execute_external(ctx, light);
            EXPECT_EQ(stats.front().draws, 1u);
        }
        light.cascade_detail = {};
        for (const auto& layer : detail.shadow_cascades) {
            EXPECT_EQ(layer.visible_instances(), cards);
            EXPECT_EQ(layer.submitted_triangles, 2u * cards);
        }
        const auto& map = shadow.shadow_map();
        ASSERT_EQ(map.resolution, 32u);
        const auto area = map.resolution * map.resolution;
        result.shadows.resize(area * ShadowMap::CASCADE_COUNT, 1.f);
        glGetTextureImage(RenderProbe::Name(map, map.targets.depth),
                          0,
                          GL_DEPTH_COMPONENT,
                          GL_FLOAT,
                          static_cast<GLsizei>(result.shadows.size() * sizeof(float)),
                          result.shadows.data());
        for (std::size_t i = 0; i < detail.shadow_cascades.size(); ++i) {
            // Sample each caster separately. Only the nearer layers include the actor.
            const auto row = i * area + 8 * map.resolution;
            EXPECT_EQ(result.shadows.at(row + 4) < 1, card != entt::null);
            EXPECT_EQ(result.shadows.at(row + 16) < 1,
                      i < static_cast<std::size_t>(kTreeCasterCascades));
            for (unsigned x : {10u, 22u, 28u}) {
                EXPECT_LT(result.shadows.at(row + x), 1.f) << i << ", " << x;
            }
        }
        glViewport(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
        {
            ObserveSubmissions observer(result.geometry);
            const auto stats = pass.execute(ctx, entities, input, {});
            ASSERT_EQ(stats.refusal, FarWorldRefusal::None);
            EXPECT_EQ(stats.skinned_draws, 1u);
            EXPECT_EQ(stats.authored_draws, 5u);
            EXPECT_EQ(stats.static_prop_triangles, 2u * cards);
            EXPECT_EQ(stats.held_items.shadow_triangles, 2u * cards * ShadowMap::CASCADE_COUNT);
        }
        result.pixels = record(label);
        const auto& pixels = result.pixels;
        EXPECT_EQ(pixels.albedo.at(24 * width + 16).front(), 255u);
        EXPECT_EQ(pixels.depth.at(24 * width + 28), 0.f);
        EXPECT_GT(pixels.depth.at(24 * width + 36), 0.f);
        EXPECT_GT(pixels.depth.at(24 * width + 60), 0.f);
        EXPECT_GT(pixels.depth.at(8 * width + 32), 0.f);
        EXPECT_EQ(pixels.depth.at(8 * width + 8) > 0, card != entt::null);
    }
};

TEST(DrawSubmissionGl, MixedFramesMatchEveryAttachmentAndCascade) {
    luminumbra_shieldrt::HiddenGlContext context("submission-pixels");
    ASSERT_TRUE(context.ready()) << context.error();
    TestSupport::MigrationCapture output(luminumbra_shieldrt::GlString(GL_RENDERER),
                                         luminumbra_shieldrt::GlString(GL_VERSION));
    using Sequence = std::array<SubmissionScene::Frame, 4>;
    const auto run = [&](bool reuse, Sequence& frames) {
        SubmissionScene scene(output);
        ASSERT_NO_FATAL_FAILURE(scene.prepare());
        const std::string prefix = reuse ? "grouped_" : "original_";
        ASSERT_NO_FATAL_FAILURE(scene.render(reuse, prefix + "first", frames[0]));
        scene.entities.patch<Transform>(scene.card, [](auto& t) { t.position.x += .5f; });
        scene.entities.get<Player>(scene.actor).palette = TwoTranslations(0, .75f);
        ASSERT_NO_FATAL_FAILURE(scene.render(reuse, prefix + "moving", frames[1]));
        const auto& motion = frames[1].pixels.motion;
        // Ignore the sign bit of half-float zero. The middle card moves only in wind.
        for (unsigned x : {8u, 20u, 32u}) {
            EXPECT_NE(motion.at(8 * scene.width + x).front() & 0x7fffu, 0u) << x;
        }
        scene.entities.destroy(scene.card);
        scene.card = entt::null;
        ASSERT_NO_FATAL_FAILURE(scene.render(reuse, prefix + "removed", frames[2]));
        scene.card = scene.add_card(-6);
        scene.entities.destroy(scene.actor);
        scene.add_actor(-.5f);
        ASSERT_NO_FATAL_FAILURE(scene.render(reuse, prefix + "replaced", frames[3]));
        for (const auto component : frames[3].pixels.motion.at(8 * scene.width + 32)) {
            EXPECT_EQ(component & 0x7fffu, 0u);
        }
        EXPECT_NE(frames[2].shadows, frames[3].shadows);
    };
    Sequence original, grouped;
    ASSERT_NO_FATAL_FAILURE(run(false, original));
    ASSERT_NO_FATAL_FAILURE(run(true, grouped));
    const auto equal_bits = [](const auto& left, const auto& right) {
        const auto bytes = std::as_bytes(std::span(left));
        return std::ranges::equal(bytes, std::as_bytes(std::span(right)));
    };
    for (std::size_t i = 0; i < original.size(); ++i) {
        SCOPED_TRACE(i);
        const auto& a = original[i].pixels;
        const auto& b = grouped[i].pixels;
        EXPECT_TRUE(equal_bits(a.authored_position, b.authored_position));
        EXPECT_EQ(a.normal, b.normal);
        EXPECT_EQ(a.albedo, b.albedo);
        EXPECT_EQ(a.material, b.material);
        EXPECT_EQ(a.motion, b.motion);
        EXPECT_TRUE(equal_bits(a.depth, b.depth));
        EXPECT_EQ(a.emission, b.emission);
        EXPECT_TRUE(equal_bits(original[i].shadows, grouped[i].shadows));
    }
}

TEST(DrawSubmissionGl, FewerShadowDrawsUploadsAndMaterialBinds) {
    luminumbra_shieldrt::HiddenGlContext context("submission-counts");
    ASSERT_TRUE(context.ready()) << context.error();
    TestSupport::MigrationCapture output(luminumbra_shieldrt::GlString(GL_RENDERER),
                                         luminumbra_shieldrt::GlString(GL_VERSION));
    SubmissionScene scene(output);
    ASSERT_NO_FATAL_FAILURE(scene.prepare());
    SubmissionScene::Frame warm, original, grouped;
    ASSERT_NO_FATAL_FAILURE(scene.render(true, "warm", warm));
    ASSERT_NO_FATAL_FAILURE(scene.render(false, "original", original));
    ASSERT_NO_FATAL_FAILURE(scene.render(true, "grouped", grouped));
    const auto& before = original.depth;
    const auto& after = grouped.depth;
    EXPECT_EQ(before.instanced, 16u);
    EXPECT_EQ(after.instanced, 4u);
    EXPECT_EQ(before.indexed, 2u);
    EXPECT_EQ(after.indexed, before.indexed);
    EXPECT_EQ(before.instances, 16u);
    EXPECT_EQ(after.instances, before.instances);
    EXPECT_EQ(before.uploads, 16u);
    EXPECT_EQ(after.uploads, 4u);
    EXPECT_EQ(before.textures, after.textures + 12u);
    EXPECT_EQ(before.arrays, after.arrays + 12u);
    EXPECT_EQ(before.bytes, static_cast<GLsizeiptr>(16 * sizeof(glm::mat4)));
    EXPECT_EQ(after.bytes, before.bytes);
    EXPECT_EQ(original.geometry.instanced, 1u);
    EXPECT_EQ(grouped.geometry.instanced, 1u);
    EXPECT_EQ(original.geometry.indexed, 6u);
    EXPECT_EQ(grouped.geometry.indexed, 6u);
    EXPECT_EQ(original.geometry.instances, 4u);
    EXPECT_EQ(grouped.geometry.instances, 4u);
    // The cutout replaces two of five maps and one sampler, then switches back.
    EXPECT_EQ(original.geometry.textures, grouped.geometry.textures + 16u);
    EXPECT_EQ(original.geometry.samplers, grouped.geometry.samplers + 18u);
    EXPECT_EQ(original.geometry.arrays, grouped.geometry.arrays + 3u);
    // Each repeat saves five UV transforms. The normal matrix still goes out per draw.
    EXPECT_EQ(original.geometry.matrices3, grouped.geometry.matrices3 + 10u);
}
} // namespace
