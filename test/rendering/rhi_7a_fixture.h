#pragma once

#include "rendering/DiagnosticDrawTable.h"
#include "rendering/GBufferTargets.h"
#include "rhi_migration_capture.h"

#include <algorithm>
#include <array>
#include <glad/glad.h>
#include <glm/ext/matrix_clip_space.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <luminumbra/rendering/RenderView.h>
#include <luminumbra/rendering/StaticScene.h>

namespace Luminumbra::TestSupport::Authored {
using namespace Rendering;

inline RenderView view(unsigned height) {
    RenderViewDescription d;
    d.width = height * 2;
    d.height = height;
    d.revision = 1;
    d.near_plane = 1;
    d.far_plane = 9;
    const auto projection = glm::orthoRH_ZO(-4., 4., -2., 2., d.far_plane, d.near_plane);
    std::copy_n(glm::value_ptr(projection), 16, d.projection.begin());
    return RenderView::Validate(d);
}

// Three adjacent panels. The fourth draw is hidden behind the mirrored opaque
// one. Neither sorting by material nor reusing the last diagnostic ID is safe.
inline std::shared_ptr<const StaticDrawSnapshot> panels() {
    auto front = std::make_shared<StaticMesh>();
    front->identity = "front";
    front->vertices = {{{-1, -1, -3}, {0, 0, 1}, {0, 0}},
                       {{1, -1, -3}, {0, 0, 1}, {1, 0}},
                       {{1, 1, -3}, {0, 0, 1}, {1, 1}},
                       {{-1, 1, -3}, {0, 0, 1}, {0, 1}}};
    front->indices = {0, 1, 2, 0, 2, 3};
    auto back = std::make_shared<StaticMesh>(*front);
    back->identity = "back";
    std::reverse(back->indices.begin(), back->indices.end());
    auto opaque = std::make_shared<StaticMaterial>();
    opaque->base_color = {1, 0, 0, 0};
    opaque->emissive = {.25, 0, 0};
    auto cutout = std::make_shared<StaticMaterial>();
    cutout->alpha_mode = StaticAlphaMode::Mask;
    auto alpha = std::make_shared<StaticTexture>();
    alpha->identity = "alpha";
    alpha->encoding = StaticEncoding::Srgb;
    alpha->mips = {{2, 1, {0, 255, 0, 0, 0, 255, 0, 255}}, {1, 1, {0, 255, 0, 128}}};
    cutout->textures[0].texture = alpha;
    cutout->textures[0].sampler.mag_filter = GL_NEAREST;
    auto normal = std::make_shared<StaticTexture>();
    normal->identity = "normal";
    normal->mips = {{1, 1, {255, 128, 255, 255}}};
    cutout->textures[2].texture = normal;
    auto two_sided = std::make_shared<StaticMaterial>();
    two_sided->base_color = {0, 0, 1, 1};
    two_sided->double_sided = true;

    auto result = std::make_shared<StaticDrawSnapshot>();
    result->revision = 11;
    StaticDraw draw;
    draw.key = {"instance", "panel", 0};
    draw.mesh = front;
    draw.material = opaque;
    draw.model[12] = -2;
    draw.model[0] = -1;
    draw.normal = {-1, 0, 0, 0, 1, 0, 0, 0, 1};
    draw.reverse_front_face = true;
    result->draws.push_back(draw);
    draw.model = kStaticIdentity;
    draw.normal[0] = 1;
    draw.reverse_front_face = false;
    draw.key.primitive_index = 1;
    draw.material = cutout;
    result->draws.push_back(draw);
    draw.model[12] = 2;
    draw.key.primitive_index = 2;
    draw.mesh = back;
    draw.material = two_sided;
    result->draws.push_back(draw);
    draw.key.primitive_index = 3;
    draw.model[12] = -2;
    draw.model[14] = -2;
    result->draws.push_back(draw);
    return result;
}

inline GLuint attachment(GLuint fbo, GLenum point) {
    GLint name = 0;
    glGetNamedFramebufferAttachmentParameteriv(
        fbo, point, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &name);
    return static_cast<GLuint>(name);
}

inline void read_panels(MigrationCapture& capture,
                        const std::string& label,
                        unsigned height,
                        GLuint fbo,
                        const DiagnosticTargets& targets,
                        const DiagnosticDrawTable& table,
                        bool isolated = false,
                        std::span<const float> frame_depth = {}) {
    SCOPED_TRACE(label);
    const unsigned width = height * 2;
    const auto read = [&](GLuint name,
                          GLenum format,
                          GLenum type,
                          const char* suffix,
                          const char* storage,
                          auto& pixels) {
        pixels.resize(width * height);
        const auto bytes = std::as_bytes(std::span(pixels));
        glGetTextureImage(name, 0, format, type, static_cast<GLsizei>(bytes.size()), pixels.data());
        capture.plane(label + suffix, width, height, storage, bytes.size() / height, bytes);
    };
    using Color = std::array<GLubyte, 4>;
    std::vector<std::array<float, 3>> positions;
    std::vector<Color> normals, albedo;
    std::vector<std::array<GLhalf, 2>> material, motion;
    std::vector<std::array<GLhalf, 4>> emission;
    std::vector<DiagnosticId> ids;
    std::vector<float> depth;
    read(attachment(fbo, GL_COLOR_ATTACHMENT0), GL_RGB, GL_FLOAT, "_position", "RGB32F", positions);
    read(attachment(fbo, GL_COLOR_ATTACHMENT1),
         GL_RGBA,
         GL_UNSIGNED_BYTE,
         "_normal",
         "RGBA8",
         normals);
    read(attachment(fbo, GL_COLOR_ATTACHMENT2),
         GL_RGBA,
         GL_UNSIGNED_BYTE,
         "_albedo",
         "RGBA8",
         albedo);
    read(attachment(fbo, GL_COLOR_ATTACHMENT3),
         GL_RG,
         GL_HALF_FLOAT,
         "_material",
         "RG16F",
         material);
    read(attachment(fbo, GL_COLOR_ATTACHMENT4), GL_RG, GL_HALF_FLOAT, "_motion", "RG16F", motion);
    read(attachment(fbo, GL_COLOR_ATTACHMENT5),
         GL_RGBA,
         GL_HALF_FLOAT,
         "_emission",
         "RGBA16F",
         emission);
    read(targets.texture(), GL_RGBA_INTEGER, GL_UNSIGNED_INT, "_ids", "RGBA32UI", ids);
    read(attachment(fbo, GL_DEPTH_ATTACHMENT),
         GL_DEPTH_COMPONENT,
         GL_FLOAT,
         "_depth",
         "D32F",
         depth);
    if (!frame_depth.empty()) {
        EXPECT_TRUE(std::ranges::equal(depth, frame_depth));
    }
    const auto covered = std::ranges::count(depth, .75f);
    EXPECT_EQ(covered, isolated ? 0u : 5 * height * height / 8) << "authored coverage";
    const unsigned unit = height / 4;
    for (unsigned y = 0; y < height; ++y) {
        for (unsigned x = 0; x < width; ++x) {
            const auto i = y * width + x;
            unsigned id = 0;
            if (!isolated && y >= unit && y < 3 * unit) {
                if (x >= unit && x < 3 * unit)
                    id = 1;
                if (x >= 4 * unit && x < 5 * unit)
                    id = 2;
                if (x >= 5 * unit && x < 7 * unit)
                    id = 3;
            }
            ASSERT_EQ(depth[i], id ? .75f : 0.f) << x << "," << y;
            ASSERT_EQ(emission[i][3], id ? 0x3c00 : 0); // binary16 authored flag
            ASSERT_EQ(ids[i][0], id);
            if (!id) {
                ASSERT_EQ(ids[i], DiagnosticId{});
                continue;
            }
            ASSERT_NE(table.resolve(id), nullptr);
            ASSERT_EQ(ids[i], *table.resolve(id));
            ASSERT_EQ(ids[i][1], id == 3 ? 2u : 1u);
            ASSERT_EQ(positions[i][2], -3.f);
            ASSERT_EQ(albedo[i][id - 1], 255);
            if (id == 2) {
                ASSERT_GT(normals[i][0], 175) << "normal map must tilt towards +X";
            } else if (id == 3) {
                ASSERT_EQ(normals[i][0], 255); // flipped back-face normal
            }
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}
} // namespace Luminumbra::TestSupport::Authored
