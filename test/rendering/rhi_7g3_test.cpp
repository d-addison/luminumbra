#include "../support/UniqueTempPath.h"
#include "canopy_fixture.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "pass_resource_probe.h"
#include "rendering/FarLodSystem.h"
#include "rendering/ImpostorBake.h"
#include "rendering/PassShaderLayouts.h"
#include "rendering/passes/ShadowPass.h"
#include "rendering/rhi/DebugGroups.h"
#include "rendering/rhi/gl/Resources.h"
#include "rhi_7g_fixture.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <nlohmann/json.hpp>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using TestSupport::DeferredScene;

// Record exactly the bytes addressed by each draw, including the base used
// by the diagnostic single-instance submissions. Do not hash CPU staging data.
struct BatchProbe {
    static inline BatchProbe* active = nullptr;
    PFNGLDRAWELEMENTSINSTANCEDPROC indexed = glDrawElementsInstanced;
    PFNGLDRAWELEMENTSINSTANCEDBASEINSTANCEPROC single = glDrawElementsInstancedBaseInstance;
    PFNGLDRAWARRAYSINSTANCEDPROC strip = glDrawArraysInstanced;
    TestSupport::MigrationCapture& capture;
    std::string prefix;
    unsigned draws = 0, instances = 0, quads = 0;
    float canopy_wind;
    bool shadow;
    GLsizei onlyIndices = 0;
    float untexturedWind = .85f;

    void
    stream(GLuint attribute, unsigned base, unsigned count, unsigned stride, const char* name) {
        GLint buffer = 0, step = 0, divisor = 0;
        glGetVertexAttribiv(attribute, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &buffer);
        glGetVertexAttribiv(attribute, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &step);
        glGetVertexAttribiv(attribute, GL_VERTEX_ATTRIB_ARRAY_DIVISOR, &divisor);
        ASSERT_GT(buffer, 0);
        ASSERT_EQ(static_cast<unsigned>(step), stride);
        ASSERT_EQ(divisor, 1);
        std::vector<std::byte> bytes(count * stride);
        glGetNamedBufferSubData(static_cast<GLuint>(buffer),
                                base * stride,
                                static_cast<GLsizeiptr>(bytes.size()),
                                bytes.data());
        capture.plane(
            prefix + "_" + std::to_string(draws) + "_" + name, 1, count, name, stride, bytes);
    }
    void mesh(GLsizei count, GLuint base) {
        EXPECT_EQ(DeferredScene::state(GL_DEPTH_FUNC), shadow ? GL_LESS : GL_GREATER);
        EXPECT_EQ(DeferredScene::state(GL_DEPTH_WRITEMASK), GL_TRUE);
        if (shadow) {
            EXPECT_EQ(DeferredScene::state(GL_CULL_FACE_MODE), GL_FRONT);
        }
        const auto program = static_cast<GLuint>(DeferredScene::state(GL_CURRENT_PROGRAM));
        int layer = -2;
        float wind = -1.f;
        const auto sampler = shadow ? "u_albedoLayer" : "u_skinnedAlbedoLayer";
        glGetUniformiv(program, glGetUniformLocation(program, sampler), &layer);
        glGetUniformfv(program, glGetUniformLocation(program, "u_windStrength"), &wind);
        EXPECT_EQ(wind, layer == -1 ? untexturedWind : canopy_wind);
        const auto n = static_cast<unsigned>(count);
        stream(3, base, n, sizeof(glm::mat4), "mat4");
        if (!shadow) {
            stream(7, base, n, sizeof(StaticInstanceSurface), "surface");
            GLint tint = 0, variation = 0, step = 0, divisor = 0;
            glGetVertexAttribiv(7, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &tint);
            glGetVertexAttribiv(9, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &variation);
            glGetVertexAttribiv(9, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &step);
            glGetVertexAttribiv(9, GL_VERTEX_ATTRIB_ARRAY_DIVISOR, &divisor);
            void* offset = nullptr;
            glGetVertexAttribPointerv(9, GL_VERTEX_ATTRIB_ARRAY_POINTER, &offset);
            EXPECT_EQ(variation, tint);
            EXPECT_EQ(static_cast<unsigned>(step), sizeof(StaticInstanceSurface));
            EXPECT_EQ(divisor, 1);
            EXPECT_EQ(reinterpret_cast<std::uintptr_t>(offset),
                      offsetof(StaticInstanceSurface, variation));
        }
        instances += n;
        ++draws;
    }
    static void APIENTRY batch(GLenum m, GLsizei n, GLenum t, const void* offset, GLsizei count) {
        active->mesh(count, 0);
        if (!active->onlyIndices || n == active->onlyIndices)
            active->indexed(m, n, t, offset, count);
    }
    static void APIENTRY
    item(GLenum m, GLsizei n, GLenum t, const void* offset, GLsizei count, GLuint base) {
        EXPECT_EQ(count, 1);
        EXPECT_EQ(base, active->draws % 2);
        active->mesh(count, base);
        active->single(m, n, t, offset, count, base);
    }
    static void APIENTRY billboard(GLenum m, GLint first, GLsizei n, GLsizei count) {
        EXPECT_EQ(m, GL_TRIANGLE_STRIP);
        EXPECT_EQ(first, 0);
        EXPECT_EQ(n, 4);
        EXPECT_FALSE(glIsEnabled(GL_CULL_FACE));
        active->quads += static_cast<unsigned>(count);
        active->stream(0, 0, static_cast<unsigned>(count), 80, "quad");
        ++active->draws;
        active->strip(m, first, n, count);
    }
    BatchProbe(TestSupport::MigrationCapture& out,
               const std::string& label,
               float wind,
               bool caster = false)
        : capture(out)
        , prefix(label)
        , canopy_wind(wind)
        , shadow(caster) {
        active = this;
        glDrawElementsInstanced = batch;
        glDrawElementsInstancedBaseInstance = item;
        glDrawArraysInstanced = billboard;
    }
    ~BatchProbe() {
        glDrawElementsInstanced = indexed;
        glDrawElementsInstancedBaseInstance = single;
        glDrawArraysInstanced = strip;
        active = nullptr;
    }
};

struct Forest : DeferredScene {
    std::shared_ptr<const Canopy> tree = std::make_shared<const Canopy>(CanopyTest::Load());
    TreeBakeMaterials materials;
    SubmittedLiveTerrain support;
    ImpostorAtlasTextures atlas;
    ShadowPass shadow;
    unsigned draws = 0;
    static constexpr unsigned side = 64;
    static constexpr Color crown{31, 203, 63, 255};

    explicit Forest(TestSupport::MigrationCapture& out)
        : DeferredScene(out) {
        // The diagnostic pass requests every producer variant, even with no animated entities.
        pass.init_skinned_mesh(input.root_path);
        const auto array = [](std::array<Color, 3> data) {
            GLuint image = 0;
            glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &image);
            glTextureStorage3D(image, 1, GL_RGBA8, 1, 1, 3);
            glTextureSubImage3D(image, 0, 0, 0, 0, 1, 1, 3, GL_RGBA, GL_UNSIGNED_BYTE, data.data());
            glTextureParameteri(image, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTextureParameteri(image, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            return image;
        };
        materials.albedo = array({Color{190, 50, 17, 255}, Color{130, 82, 51, 255}, crown});
        materials.normal = array(
            {Color{108, 121, 251, 255}, Color{128, 128, 255, 255}, Color{153, 129, 249, 255}});
        materials.surface =
            array({Color{71, 191, 24, 255}, Color{86, 179, 92, 255}, Color{99, 148, 122, 255}});
        input.static_model_texture_array =
            RenderProbe::Array(resources, "model_texture", materials.albedo);
        input.static_model_normal_array =
            RenderProbe::Array(resources, "model_normal", materials.normal);
        input.static_model_surface_array =
            RenderProbe::Array(resources, "model_surface", materials.surface);
        for (std::size_t i = 0; i < 3; ++i) {
            const auto layer = static_cast<int>(i);
            auto& part = materials.parts[i];
            part = {};
            part.albedoLayer = layer;
            part.normalLayer = 2 - layer;
            part.surfaceLayer = layer;
            part.alphaTest = i == 2;
            part.doubleSided = i != 0;
            part.metallicFactor = .5f;
        }
        input.static_model_tex = [this](const std::string& key) -> const StaticModelTex* {
            for (std::size_t i = 0; i < 3; ++i)
                if (key == Canopy::Key(i))
                    return &materials.parts[i];
            return nullptr;
        };
        atlas = BakeCanopyAtlas(*tree, materials);
        input.tree_impostor_enabled = atlas.drawable();
        input.tree_impostor_images = {
            Rhi::Gl::Resources::import_texture(resources, "tree_impostor_albedo", atlas.albedoTex),
            Rhi::Gl::Resources::import_texture(resources, "tree_impostor_normal", atlas.normalTex)};
        input.tree_impostor_grid = atlas.grid;
        input.tree_impostor_center = tree->center;
        input.tree_impostor_radius = atlas.radius;
        input.resident_live_terrain = &support;
        pass.bind_canopy(tree);
        const auto plant = [&](const std::string& key, float x, unsigned material) {
            const auto id = entities.create();
            entities.emplace<Components::TransformComponent>(id).position = {x, 0, 0};
            auto& mesh = entities.emplace<Components::StaticMeshComponent>(id);
            mesh.meshPath = key;
            mesh.materialId = material;
        };
        for (float x : {-1.8f, 1.8f}) {
            support.add_origin({x, 0, 0});
            for (unsigned role = 0; role < 3; ++role)
                plant(Canopy::Key(role), x, 17 + role);
        }
        // Separate untextured leaf cards have non-white, position-dependent tints.
        const std::string key = "procgen://tree_test_leaf";
        pass.register_cached_mesh(key,
                                  MeshLoader::CreateFromArrays({{{-1, 0, 0}, {0, 0, 1}, {0, 0}},
                                                                {{1, 0, 0}, {0, 0, 1}, {1, 0}},
                                                                {{1, 3, 0}, {0, 0, 1}, {1, 1}},
                                                                {{-1, 3, 0}, {0, 0, 1}, {0, 1}}},
                                                               {0, 1, 2, 0, 2, 3}));
        plant(key, -4.5f, 23);
        plant(key, 4.5f, 23);
        shadow.shadow_map().resolution = side;
        shadow.init_shader(input.root_path);
        shadow.set_tree_casters_enabled(true);
        EXPECT_TRUE(shadow.init_shadow_map(resources));
    }
    ~Forest() {
        shadow.destroy_shadow_map(resources);
        glDeleteTextures(1, &materials.albedo);
        glDeleteTextures(1, &materials.normal);
        glDeleteTextures(1, &materials.surface);
        input.tree_impostor_images.retire(resources);
        atlas.discard();
    }

    Pixels frame(const std::string& label, float z, bool diagnostic, bool replay = false) {
        SCOPED_TRACE(label);
        camera.Position = {0, 2, z};
        camera.Zoom = z > 40 ? 4.f : 45.f;
        select(input.far_selection.effective);
        ctx.frozen_replay = replay;
        const bool billboard = z >= 80 && input.tree_impostor_enabled;
        DiagnosticTargets target;
        DiagnosticDrawTable table;
        std::optional<GBufferDiagnosticCapture> ids;
        if (diagnostic)
            ids.emplace(target, table);
        glViewport(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
        BatchProbe probe(capture, label, tree->windStrength);
        const auto stats = replay ? pass.execute_external(ctx, entities, input)
                                  : pass.execute(ctx, entities, input, {.cull_enabled = GL_TRUE});
        EXPECT_EQ(stats.refusal, FarWorldRefusal::None);
        EXPECT_EQ(probe.instances, billboard ? 2u : 8u);
        EXPECT_EQ(probe.quads, billboard ? 2u : 0u);
        EXPECT_EQ(probe.draws, probe.instances / (diagnostic ? 1u : 2u) + (billboard ? 1u : 0u));
        draws += probe.draws;
        EXPECT_EQ(state(GL_DRAW_FRAMEBUFFER_BINDING), 0);
        EXPECT_EQ(state(GL_VERTEX_ARRAY_BINDING), 0);
        EXPECT_EQ(state(GL_ACTIVE_TEXTURE), billboard ? GL_TEXTURE1 : GL_TEXTURE3);
        EXPECT_TRUE(glIsEnabled(GL_CULL_FACE));
        EXPECT_EQ(Rhi::debug_group_depth(), 0);
        auto pixels = record(label, diagnostic ? target.texture() : 0);
        EXPECT_GT(std::ranges::max(pixels.depth), 0.f);
        if (ids.has_value()) {
            EXPECT_EQ(ids->complete(), !billboard);
            EXPECT_TRUE(ids->snapshot_ready());
            const auto joins = table.json();
            capture.plane(label + "_joins",
                          static_cast<unsigned>(joins.size()),
                          1,
                          "JSON",
                          joins.size(),
                          std::as_bytes(std::span(joins)));
            EXPECT_EQ(joins.find("tree_impostor_fragment_output_unavailable") != std::string::npos,
                      billboard);
            unsigned crowns = 0, leaves = 0;
            for (std::size_t i = 0; i < pixels.depth.size(); ++i) {
                const auto material = pixels.normal[i][3];
                crowns += material == 19;
                leaves += material == 23;
                if (pixels.depth[i] == 0.0f || (billboard && material == 19)) {
                    EXPECT_EQ(pixels.ids[i], Id{});
                } else {
                    const auto* id = table.resolve(pixels.ids[i][0]);
                    EXPECT_NE(id, nullptr);
                    if (id) {
                        EXPECT_EQ(*id, pixels.ids[i]);
                    }
                }
            }
            EXPECT_GT(crowns, 0u);
            EXPECT_GT(leaves, 0u);
        }
        return pixels;
    }

    std::vector<float> casters(const std::string& label, bool external) {
        ctx.frozen_replay = false;
        pass.prepare_shadow_casters(ctx, entities, true);
        ShadowPassInput in;
        in.submit_terrain = [](const glm::vec4(&)[6]) {
            return TerrainSubmitStats{};
        };
        for (int i = 0; i < ShadowMap::CASCADE_COUNT; ++i)
            in.light_space_matrices.push_back(glm::ortho(-6.f, 6.f, -1.f, 5.f, -8.f, 8.f) *
                                              glm::translate(glm::mat4(1), glm::vec3(0, 0, i)));
        unsigned callbacks = 0;
        shadow.set_tree_caster_draw([&](Shader& caster, int layer) {
            EXPECT_EQ(static_cast<unsigned>(layer), callbacks++);
            pass.draw_shadow_casters(caster,
                                     {camera.Position,
                                      ctx.time_seconds,
                                      layer,
                                      input.static_model_texture_array,
                                      input.static_model_tex});
            EXPECT_EQ(pass.shadow_caster_work().submitted_instances, 8u);
        });
        BatchProbe probe(capture, label, tree->windStrength, true);
        if (external)
            shadow.execute_external(ctx, in);
        else
            shadow.execute(ctx, in, ShadowPass::CallerState::QueryExternal());
        EXPECT_EQ(callbacks, 2u);
        EXPECT_EQ(probe.draws, 8u);
        EXPECT_EQ(probe.instances, 16u);
        draws += probe.draws;
        std::vector<float> values(side * side * ShadowMap::CASCADE_COUNT);
        glGetTextureImage(RenderProbe::Name(shadow.shadow_map(), shadow.shadow_map().targets.depth),
                          0,
                          GL_DEPTH_COMPONENT,
                          GL_FLOAT,
                          static_cast<GLsizei>(values.size() * sizeof(float)),
                          values.data());
        for (unsigned i = 0; i < ShadowMap::CASCADE_COUNT; ++i) {
            const auto layer = std::span(values).subspan(i * side * side, side * side);
            EXPECT_EQ(std::ranges::min(layer) < 1.f, i < 2);
            capture.plane(label + "_depth" + std::to_string(i),
                          side,
                          side,
                          "D32F",
                          side * sizeof(float),
                          std::as_bytes(layer),
                          i);
        }
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        return values;
    }
};

// A quad and an oversized triangle both cover the whole viewport. Isolate
// each real draw in turn so depth rejection cannot conceal overlapping masks.
void CheckPropFade(bool hero) {
    luminumbra_shieldrt::HiddenGlContext context("lod-fade");
    ASSERT_TRUE(context.ready()) << context.error();
    TestSupport::MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                                          luminumbra_shieldrt::GlString(GL_VERSION));
    TestSupport::ScopedTempFile file("lod-fade-", ".lmesh");
    DeferredScene scene(capture);
    scene.pass.init_skinned_mesh(scene.input.root_path);
    scene.resize(1);
    scene.input.root_path = file.Path().parent_path();
    scene.camera.Position = {0, 0, 2};
    scene.select(FarWorldMode::Legacy);
    const auto id = scene.entities.create();
    scene.entities.emplace<Components::TransformComponent>(id);
    auto& mesh = scene.entities.emplace<Components::StaticMeshComponent>(id);
    mesh.meshPath = "panel.lmesh";
    mesh.materialId = 17;
    nlohmann::json doc{{"schema", "luminumbra.kit_lods.v1"}};
    auto& rows = doc["parts"]["panel"];
    for (int level = 0; level < kStaticPropLodCount; ++level) {
        const auto name = LodMeshPath(mesh.meshPath, level);
        rows.push_back({{"level", level}, {"mesh", name}});
        if (level > 1)
            continue;
        const auto vertices = std::to_array<Vertex>({{{-16, -8, 0}, {0, 0, 1}, {0, 0}},
                                                     {{16, -8, 0}, {0, 0, 1}, {1, 0}},
                                                     {{0, 16, 0}, {0, 0, 1}, {.5f, 1}},
                                                     {{-16, 16, 0}, {0, 0, 1}, {0, 1}}});
        const auto indices = std::to_array<std::uint32_t>({0, 1, 2, 0, 2, 3});
        const auto header = std::to_array<std::uint32_t>({0x48534d4c, 4, level ? 3u : 6u});
        const auto sphere = std::to_array<float>({0, 0, 0, 24});
        std::ofstream output(scene.input.root_path / name, std::ios::binary);
        output.write(reinterpret_cast<const char*>(header.data()), sizeof(header));
        output.write(reinterpret_cast<const char*>(sphere.data()), sizeof(sphere));
        output.write(reinterpret_cast<const char*>(vertices.data()), sizeof(vertices));
        output.write(reinterpret_cast<const char*>(indices.data()),
                     static_cast<std::streamsize>(header.back() * sizeof(indices.front())));
        output.close();
        ASSERT_TRUE(output.good());
    }
    rows.front()["detail_tier"] = hero ? "hero" : "default";
    rows.at(1)["max_deviation_m"] = .25f;
    std::ofstream(scene.input.root_path / "kit.lods.json") << doc;
    for (int i = 0; i < kStaticPropLodCount; ++i) {
        if (!scene.pass
                 .prepare_meshes(scene.entities, scene.input.root_path, UploadPresentation::Settled)
                 .pending)
            break;
    }
    ASSERT_TRUE(scene.pass.cached_mesh(mesh.meshPath));
    ASSERT_TRUE(scene.pass.cached_mesh(LodMeshPath(mesh.meshPath, 1)));
    unsigned serial = 0;
    const auto render = [&](float focal, GLsizei indices, unsigned expected, bool frozen) {
        const auto label = "level_" + std::to_string(++serial);
        scene.ctx.lod_view.focalPixels = focal;
        scene.ctx.frozen_replay = frozen;
        BatchProbe probe(capture, label, 0.f);
        probe.untexturedWind = 0.f;
        probe.onlyIndices = indices;
        const auto stats = scene.pass.execute_external(scene.ctx, scene.entities, scene.input);
        EXPECT_EQ(stats.refusal, FarWorldRefusal::None);
        EXPECT_EQ(probe.instances, expected);
        EXPECT_EQ(probe.draws, expected);
        EXPECT_EQ(stats.static_prop_draws, expected);
        EXPECT_EQ(stats.static_prop_triangles, expected == 2 ? 3u : indices == 6 ? 2u : 1u);
        return scene.record(label).depth;
    };
    const auto covered = [](float z) {
        return z > 0;
    };
    scene.ctx.temporal_resolve = true;
    EXPECT_TRUE(std::ranges::all_of(render(32, 6, 1, false), covered));
    if (!hero) {
        EXPECT_TRUE(std::ranges::all_of(render(1, 3, 1, false), covered));
        EXPECT_TRUE(std::ranges::all_of(render(32, 6, 1, false), covered));
        scene.ctx.lod_crossfade_all = true;
    }
    for (int step = 1; step < LodFade::steps; ++step) {
        SCOPED_TRACE(step);
        const auto fine = render(1, 6, 2, false);
        const auto coarse = render(1, 3, 2, true);
        ASSERT_EQ(fine.size(), coarse.size());
        ASSERT_FALSE(fine.empty());
        std::size_t incoming = 0;
        for (std::size_t i = 0; i < fine.size(); ++i) {
            ASSERT_NE(covered(fine[i]), covered(coarse[i])) << i;
            incoming += covered(coarse[i]);
        }
        EXPECT_EQ(incoming * LodFade::steps, fine.size() * static_cast<std::size_t>(step));
    }
    EXPECT_TRUE(std::ranges::all_of(render(1, 3, 1, false), covered));
    scene.ctx.temporal_resolve = false;
    EXPECT_TRUE(std::ranges::all_of(render(32, 6, 1, false), covered));
    EXPECT_TRUE(std::ranges::all_of(render(1, 3, 1, false), covered));
}

TEST(LodCrossfade, HeroPartitionsEveryPixelOnlyWithTemporalResolve) {
    CheckPropFade(true);
}

TEST(LodCrossfade, OrdinaryPropRequiresOptInAndTemporalResolve) {
    CheckPropFade(false);
}

TEST(LodCrossfade, AtlasHandoverKeepsOneShadowLevelPerPart) {
    luminumbra_shieldrt::HiddenGlContext context("atlas-fade");
    ASSERT_TRUE(context.ready()) << context.error();
    TestSupport::MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                                          luminumbra_shieldrt::GlString(GL_VERSION));
    Forest scene(capture);
    ASSERT_TRUE(scene.atlas.drawable()) << scene.atlas.error;
    scene.resize(1);
    scene.ctx.temporal_resolve = true;
    scene.frame("near", 7, false);
    // Reduce projected error while keeping both trees inside the caster radius.
    scene.ctx.lod_view.focalPixels = 100;
    {
        BatchProbe probe(capture, "handover", scene.tree->windStrength);
        const auto stats = scene.pass.execute_external(scene.ctx, scene.entities, scene.input);
        EXPECT_EQ(stats.refusal, FarWorldRefusal::None);
        EXPECT_EQ(probe.instances, 8u);
        EXPECT_EQ(probe.quads, 2u);
        EXPECT_EQ(stats.static_prop_draws, probe.draws);
        // Each tree contributes its near mesh, the atlas and a separate leaf card.
        const auto& triangles = scene.tree->triangles;
        EXPECT_EQ(stats.static_prop_triangles, 2 * (triangles.front() + triangles.back() + 2));
    }
    // The real depth pass checks eight instances per cascade and nonempty depth.
    scene.casters("handover_shadow", false);
    scene.ctx.lod_view.focalPixels = 0;
    {
        BatchProbe probe(capture, "return", scene.tree->windStrength);
        const auto stats = scene.pass.execute_external(scene.ctx, scene.entities, scene.input);
        EXPECT_EQ(stats.refusal, FarWorldRefusal::None);
        EXPECT_EQ(probe.instances, 8u);
        EXPECT_EQ(probe.quads, 2u);
    }
    scene.frame("settled", 7, false);
    scene.ctx.temporal_resolve = false;
    scene.ctx.lod_view.focalPixels = 100;
    BatchProbe probe(capture, "hard_switch", scene.tree->windStrength);
    const auto stats = scene.pass.execute_external(scene.ctx, scene.entities, scene.input);
    EXPECT_EQ(stats.refusal, FarWorldRefusal::None);
    EXPECT_EQ(probe.instances, 2u);
    EXPECT_EQ(probe.quads, 2u);
    EXPECT_EQ(stats.static_prop_triangles, 8u);
}

TEST(RhiMigration, InstanceTintLodAndCaster) {
    luminumbra_shieldrt::HiddenGlContext context("static-casters");
    ASSERT_TRUE(context.ready()) << context.error();
    TestSupport::MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                                          luminumbra_shieldrt::GlString(GL_VERSION));
    Forest scene(capture);
    ASSERT_TRUE(scene.atlas.drawable()) << scene.atlas.error;
    for (unsigned scale : {2u, 1u}) {
        scene.resize(scale);
        for (auto mode : {FarWorldMode::Legacy, FarWorldMode::Ladder}) {
            scene.select(mode);
            const std::string name =
                std::string(scene.ctx.far_world_ladder ? "ladder_" : "legacy_") +
                (scale == 1 ? "full_" : "half_");
            scene.ctx.time_seconds = 0;
            const auto rest = scene.frame(name + "rest", 7, false);
            scene.ctx.time_seconds = 1;
            const auto wind = scene.frame(name + "wind", 7, false);
            EXPECT_NE(wind.depth, rest.depth);
            EXPECT_NE(wind.motion, rest.motion);
            EXPECT_EQ(wind.depth, scene.frame(name + "replay", 7, false, true).depth);
            EXPECT_EQ(wind.albedo, scene.frame(name + "ids", 7, true).albedo);
            const auto fallback = scene.frame(name + "mesh", 79, false);
            const auto atlas = scene.frame(name + "atlas", 81, true);
            EXPECT_NE(fallback.depth, atlas.depth);
            EXPECT_EQ(atlas.depth, scene.frame(name + "frozen", 81, false, true).depth);
            scene.input.tree_impostor_enabled = false;
            EXPECT_NE(atlas.depth, scene.frame(name + "off", 81, false).depth);
            scene.input.tree_impostor_enabled = true;
        }
    }
    scene.ctx.time_seconds = 0;
    scene.frame("still", 7, false);
    const auto still = scene.casters("shadow_still", false);
    scene.ctx.time_seconds = 1;
    const auto lit = scene.frame("opaque", 7, false);
    const auto wind = scene.casters("shadow_wind", true);
    EXPECT_NE(wind, still);
    glClearTexSubImage(
        scene.materials.albedo, 0, 0, 0, 2, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    const auto cut = scene.frame("cut", 7, false);
    EXPECT_NE(lit.depth, cut.depth);
    EXPECT_NE(wind, scene.casters("shadow_cut", false));
    capture.finish(
        scene.draws, 0, "batches/ids/quad/less-cascades/greater/cull/fbo0", glGetError());
}
TEST(GBufferDraw, RefusesRetiredAtlasBeforeWritingOrDrawing) {
    luminumbra_shieldrt::HiddenGlContext context("atlas-refusal");
    ASSERT_TRUE(context.ready()) << context.error();
    TestSupport::MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                                          luminumbra_shieldrt::GlString(GL_VERSION));
    Forest scene(capture);
    ASSERT_TRUE(scene.atlas.drawable()) << scene.atlas.error;
    scene.resize(1);
    const Rhi::GBufferBegin stage{scene.resources,
                                  scene.pass.gbuffer().target,
                                  {64, 32},
                                  false,
                                  scene.ctx.gbuffer_samples(scene.resources)};
    auto& encoder = Rhi::current_device().graphics();
    ASSERT_TRUE(encoder.begin_gbuffer(stage));
    const auto root = scene.input.root_path / "res/shaders";
    Shader shader((root / "tree_impostor.vert").string().c_str(),
                  (root / "tree_impostor.frag").string().c_str());
    ASSERT_TRUE(shader.IsValid());
    ASSERT_TRUE(shader.ValidateLayout(*FindPassExpectedLayout("gbuffer_impostor")));
    Rhi::InstanceStreams storage;
    storage.create();
    const auto old = storage.handle();
    storage.create();
    ASSERT_NE(storage.handle(), old);
    const std::array instances{ImpostorInstance{glm::mat4(1), glm::vec4(1)}};
    unsigned writes = 0;
    const auto parameters = [&](Rhi::ProgramHandle) {
        ++writes;
    };
    const auto images = scene.input.tree_impostor_images;
    ASSERT_TRUE(scene.resources.release(images.albedo));
    const Rhi::ImpostorImages live{Rhi::Gl::Resources::import_texture(scene.resources,
                                                                      "tree_impostor_albedo",
                                                                      scene.atlas.albedoTex),
                                   images.normal};
    scene.input.tree_impostor_images = live;
    ASSERT_NE(images.albedo, live.albedo);
    // The names are both still live. A name-only test cannot detect reuse.
    glUseProgram(0);
    glActiveTexture(GL_TEXTURE7);
    BatchProbe probe(capture, "refused", scene.tree->windStrength);
    const auto refused = [&](Rhi::BufferHandle stream, Rhi::ImpostorImages pair) {
        EXPECT_FALSE(encoder.draw_impostors({stage,
                                             shader.handle(),
                                             false,
                                             stream,
                                             pair,
                                             scene.atlas.grid,
                                             instances,
                                             Rhi::ParameterWriter(parameters)}));
        EXPECT_EQ(writes, 0u);
        EXPECT_EQ(probe.quads, 0u);
        EXPECT_EQ(DeferredScene::state(GL_CURRENT_PROGRAM), 0);
        EXPECT_EQ(DeferredScene::state(GL_ACTIVE_TEXTURE), GL_TEXTURE7);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    refused(old, live);
    refused(storage.handle(), {});
    refused(storage.handle(), {live.normal, live.normal});
    refused(storage.handle(), {scene.resources.texture("gbuffer_normal"), live.normal});
    refused(storage.handle(), images);
    Rhi::finish_gbuffer();
}
} // namespace
