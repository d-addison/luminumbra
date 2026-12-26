#pragma once

#include "../performance/shieldrt_gl_harness.h"
#include "core/IsolationConfig.h"
#include "pass_resource_probe.h"
#include "rendering/Camera.h"
#include "rendering/DiagnosticDrawTable.h"
#include "rendering/GBufferTargets.h"
#include "rendering/Shader.h"
#include "rendering/passes/GBufferPass.h"
#include "rhi_migration_capture.h"

#include <algorithm>
#include <array>
#include <glm/gtc/matrix_transform.hpp>

namespace Luminumbra::TestSupport {
struct DeferredScene {
    using Color = std::array<u8, 4>;
    using Pair = std::array<u16, 2>;
    using Id = Rendering::DiagnosticId;
    MigrationCapture& capture;
    Rendering::RenderResourceRegistry resources;
    Rendering::GBufferPass pass;
    Rendering::Camera camera;
    entt::registry entities;
    Client::ScenarioHarness::IsolationConfig isolation;
    glm::vec4 planes[6]{};
    Rendering::RenderContext ctx;
    Rendering::GBufferPassInput input;
    GLuint lut = 0, layers = 0;
    unsigned width = 0, height = 0;

    explicit DeferredScene(MigrationCapture& recorder)
        : capture(recorder) {
        camera.Zoom = 90;
        camera.Front = {0, 0, -1};
        ctx.camera = &camera;
        ctx.registry = &resources;
        ctx.frustum_planes = planes;
        ctx.isolation = &isolation;
        ctx.screen_width = 64;
        ctx.screen_height = 32;
        ctx.taau_jitter_ndc = {.01f, -.02f};
        input.root_path = LUMINUMBRA_SOURCE_ROOT;
        input.submit_terrain_chunks = [](const glm::vec4(&)[6]) {
            return Rendering::TerrainSubmitStats{};
        };
        input.submit_ladder = [](const Rendering::FarWorldPrepareDraw&) {
            return Rendering::FarWorldSubmitStats{};
        };
        pass.init_geometry_shader(input.root_path);
        pass.init_instanced_static_mesh(input.root_path);
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glDisable(GL_BLEND);
        glDisable(GL_DITHER);
        glClearColor(0, 0, 0, 0);

        constexpr std::array<Color, 4> rows{
            {{64, 128, 192, 0}, {}, {0, 255, 0, 0}, {255, 255, 255, 255}}};
        glCreateTextures(GL_TEXTURE_2D, 1, &lut);
        glTextureStorage2D(lut, 1, GL_RGBA8, 1, 4);
        glTextureSubImage2D(lut, 0, 0, 0, 1, 4, GL_RGBA, GL_UNSIGNED_BYTE, rows.data());
        glTextureParameteri(lut, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTextureParameteri(lut, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        constexpr std::array<Color, 2> maps{{{61, 177, 99, 255}, {128, 128, 255, 255}}};
        glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &layers);
        glTextureStorage3D(layers, 1, GL_RGBA8, 1, 1, 2);
        glTextureSubImage3D(layers, 0, 0, 0, 0, 1, 1, 2, GL_RGBA, GL_UNSIGNED_BYTE, maps.data());
        import_samples();
    }
    // A registry reset retires every borrowed handle, as a world swap does. The client imports
    // its textures again for each frame.
    void import_samples() {
        ctx.material_lut = RenderProbe::Texture(ctx, "material_lut", lut);
        ctx.terrain_textures = ctx.terrain_normals =
            RenderProbe::Array(resources, "terrain", layers);
    }
    ~DeferredScene() {
        glUseProgram(0);
        pass.reset_shaders();
        pass.destroy_skinned_mesh();
        pass.destroy_instanced_static_mesh();
        pass.destroy_gbuffer(resources);
        glDeleteTextures(1, &lut);
        glDeleteTextures(1, &layers);
    }
    void resize(unsigned scale) {
        if (RenderProbe::Framebuffer(pass.gbuffer()))
            pass.destroy_gbuffer(resources);
        width = ctx.internal_width = ctx.screen_width / scale;
        height = ctx.internal_height = ctx.screen_height / scale;
        pass.init_gbuffer(resources, width, height);
        ASSERT_NE(RenderProbe::Framebuffer(pass.gbuffer()), 0u);
        glViewport(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
    }
    void select(Rendering::FarWorldMode mode) {
        using namespace Rendering;
        input.far_selection = SelectFarWorld(mode, FarWorldPurpose::World, FarWorldRefusal::None);
        camera.SelectFarWorldPlane(mode);
        auto projection = camera.GetProjectionMatrix(64, 32);
        ctx.prev_view_proj = glm::translate(projection, {.25f, 0, 0});
        ctx.set_gbuffer_depth_contract(
            mode == FarWorldMode::Ladder, projection, ctx.taau_jitter_ndc);
    }
    static GLint state(GLenum key) {
        GLint result = -1;
        glGetIntegerv(key, &result);
        return result;
    }
    struct Pixels {
        std::vector<Color> normal, albedo;
        std::vector<Pair> motion, material;
        std::vector<std::array<float, 3>> authored_position;
        std::vector<std::array<u16, 4>> emission;
        std::vector<float> depth;
        std::vector<Id> ids;
    };
    Pixels record(const std::string& label, GLuint ids = 0) const {
        const auto& g = pass.gbuffer();
        const auto plane = [&]<class T>(const char* name,
                                        GLuint image,
                                        GLenum format,
                                        GLenum type,
                                        GLint storage,
                                        const char* description,
                                        T) {
            GLint actual = 0;
            glGetTextureLevelParameteriv(image, 0, GL_TEXTURE_INTERNAL_FORMAT, &actual);
            EXPECT_EQ(actual, storage);
            std::vector<T> data(width * height);
            glGetTextureImage(
                image, 0, format, type, static_cast<GLsizei>(data.size() * sizeof(T)), data.data());
            capture.plane(label + "_" + name,
                          width,
                          height,
                          description,
                          width * sizeof(T),
                          std::as_bytes(std::span(data)));
            return data;
        };
        Pixels pixels;
        if (RenderProbe::Name(g, g.authored())) {
            pixels.authored_position = plane("position",
                                             RenderProbe::Name(g, g.position()),
                                             GL_RGB,
                                             GL_FLOAT,
                                             GL_RGB32F,
                                             "RGB32F",
                                             std::array<float, 3>{});
            pixels.emission = plane("authored",
                                    RenderProbe::Name(g, g.authored()),
                                    GL_RGBA,
                                    GL_HALF_FLOAT,
                                    GL_RGBA16F,
                                    "RGBA16F",
                                    std::array<u16, 4>{});
            const bool lit =
                std::ranges::any_of(pixels.emission, [](const auto& p) { return p[3] != 0; });
            EXPECT_EQ(lit, isolation.layer_mask != 0);
        } else {
            plane("position",
                  RenderProbe::Name(g, g.position()),
                  GL_RGB,
                  GL_HALF_FLOAT,
                  GL_RGB16F,
                  "RGB16F",
                  std::array<u16, 3>{});
        }
        pixels.normal = plane("normal",
                              RenderProbe::Name(g, g.normal()),
                              GL_RGBA,
                              GL_UNSIGNED_BYTE,
                              GL_RGBA8,
                              "RGBA8",
                              Color{});
        pixels.albedo = plane("albedo",
                              RenderProbe::Name(g, g.albedo()),
                              GL_RGBA,
                              GL_UNSIGNED_BYTE,
                              GL_RGBA8,
                              "RGBA8",
                              Color{});
        pixels.material = plane("material",
                                RenderProbe::Name(g, g.material()),
                                GL_RG,
                                GL_HALF_FLOAT,
                                GL_RG16F,
                                "RG16F",
                                Pair{});
        pixels.motion = plane("motion",
                              RenderProbe::Name(g, g.motion()),
                              GL_RG,
                              GL_HALF_FLOAT,
                              GL_RG16F,
                              "RG16F",
                              Pair{});
        pixels.depth = plane("depth",
                             RenderProbe::DepthImage(g),
                             GL_DEPTH_COMPONENT,
                             GL_FLOAT,
                             GL_DEPTH_COMPONENT32F,
                             "D32F",
                             float{});
        if (ids)
            pixels.ids =
                plane("ids", ids, GL_RGBA_INTEGER, GL_UNSIGNED_INT, GL_RGBA32UI, "RGBA32UI", Id{});
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        return pixels;
    }
};
} // namespace Luminumbra::TestSupport
